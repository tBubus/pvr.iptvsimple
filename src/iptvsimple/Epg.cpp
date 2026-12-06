/*
 *  Copyright (C) 2005-2021 Team Kodi (https://kodi.tv)
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "Epg.h"

#include "utilities/FileUtils.h"
#include "utilities/EpgCacheArchive.h"
#include "utilities/Logger.h"
#include "utilities/XMLUtils.h"

#include <chrono>
#include <cstring>
#include <utility>
#include <zlib.h>
#include <regex>
#include <thread>

#include <kodi/tools/StringUtils.h>
#include <pugixml.hpp>

using namespace kodi::tools;
using namespace iptvsimple;
using namespace iptvsimple::data;
using namespace iptvsimple::utilities;
using namespace pugi;

Epg::Epg(kodi::addon::CInstancePVRClient* client, Channels& channels, Media& media, std::shared_ptr<InstanceSettings>& settings)
  : m_lastStart(0), m_lastEnd(0), m_channels(channels), m_media(media), m_client(client), m_settings(settings)
{
  FileUtils::CopyDirectory(FileUtils::GetResourceDataPath() + GENRE_DIR, GENRE_ADDON_DATA_BASE_DIR, true);

  if (!FileUtils::FileExists(DEFAULT_GENRE_TEXT_MAP_FILE))
  {
    MoveOldGenresXMLFileToNewLocation();
  }

  m_media.SetGenreMappings(m_genreMappings);
}

bool Epg::Init(int epgMaxPastDays, int epgMaxFutureDays)
{
  m_xmltvLocation = m_settings->GetEpgLocation();
  m_epgTimeShift = m_settings->GetEpgTimeshiftSecs();
  m_tsOverride = m_settings->GetTsOverride();

  SetEPGMaxPastDays(epgMaxPastDays);
  SetEPGMaxFutureDays(epgMaxFutureDays);

  if (m_settings->IsCatchupEnabled() || m_settings->IsMediaEnabled())
  {
    // Kodi may not load the data on each startup so we need to make sure it's loaded whether
    // or not kodi considers it necessary when either 1) we need the EPG logos or 2) for
    // catchup we need a local store of the EPG data
    time_t now = std::time(nullptr);
    LoadEPG(now - m_epgMaxPastDaysSeconds, now + m_epgMaxFutureDaysSeconds);
    MergeEpgDataIntoMedia();
  }

  return true;
}

void Epg::Clear()
{
  m_channelEpgs.clear();
  m_genreMappings.clear();
  m_snapshotLoaded = false;
  m_snapshotUsable = false;
  m_snapshotCurrent = false;
  m_snapshotKey.clear();
  m_snapshotState = {};
  m_nextFileCheck = {};
}

void Epg::SetEPGMaxPastDays(int epgMaxPastDays)
{
  m_epgMaxPastDays = epgMaxPastDays;

  if (m_epgMaxPastDays > EPG_TIMEFRAME_UNLIMITED)
    m_epgMaxPastDaysSeconds = m_epgMaxPastDays * 24 * 60 * 60;
  else
    m_epgMaxPastDaysSeconds = DEFAULT_EPG_MAX_DAYS * 24 * 60 * 60;
}

void Epg::SetEPGMaxFutureDays(int epgMaxFutureDays)
{
  m_epgMaxFutureDays = epgMaxFutureDays;

  if (m_epgMaxFutureDays > EPG_TIMEFRAME_UNLIMITED)
    m_epgMaxFutureDaysSeconds = m_epgMaxFutureDays * 24 * 60 * 60;
  else
    m_epgMaxFutureDaysSeconds = DEFAULT_EPG_MAX_DAYS * 24 * 60 * 60;
}

namespace
{
constexpr uint64_t PARSED_EPG_VERSION = 1;
constexpr uint64_t MAX_CHANNELS = 100000;
constexpr uint64_t MAX_PROGRAMMES = 3000000;
constexpr auto FILE_CHECK_INTERVAL = std::chrono::seconds(30);

void AppendKey(std::string& key, const std::string& value)
{
  key += std::to_string(value.size()) + ":" + value;
}
}

bool Epg::IsFileSource(const std::string& location, bool configuredLocal)
{
  if (location.empty())
    return false;
  return configuredLocal || StringUtils::StartsWithNoCase(location, "nfs://") ||
         StringUtils::StartsWithNoCase(location, "smb://") ||
         StringUtils::StartsWithNoCase(location, "file://") ||
         StringUtils::StartsWithNoCase(location, "special://");
}

bool Epg::UsesFileSnapshot() const
{
  return IsFileSource(m_xmltvLocation, m_settings->GetEpgPathType() == PathType::LOCAL_PATH &&
                                     !m_settings->GetEpgPath().empty());
}

Epg::SourceState Epg::GetSourceState() const
{
  SourceState state;
  kodi::vfs::FileStatus status;
  if (kodi::vfs::StatFile(m_xmltvLocation, status))
  {
    state.modified = status.GetModificationTime();
    state.size = static_cast<int64_t>(status.GetSize());
  }
  return state;
}

std::string Epg::SnapshotKey() const
{
  // ChannelEpg::UpdateFrom filters by the current playlist, so include all
  // inputs used for channel/media matching. Time shifts are applied on query.
  std::string key;
  AppendKey(key, m_xmltvLocation);
  AppendKey(key, m_settings->IgnoreCaseForEpgChannelIds() ? "1" : "0");
  AppendKey(key, std::to_string(m_channels.GetChannelsList().size()));
  for (const auto& channel : m_channels.GetChannelsList())
  {
    AppendKey(key, channel.GetTvgId());
    AppendKey(key, channel.GetTvgName());
    AppendKey(key, channel.GetChannelName());
  }
  AppendKey(key, std::to_string(m_media.GetMediaEntryList().size()));
  for (const auto& entry : m_media.GetMediaEntryList())
  {
    AppendKey(key, entry.GetTvgId());
    AppendKey(key, entry.GetTvgName());
    AppendKey(key, entry.GetM3UName());
  }
  return key;
}

std::string Epg::SnapshotPath() const
{
  return FileUtils::GetUserDataAddonFilePath(m_settings->GetUserPath(),
                                           m_settings->GetXMLTVCacheFilename() + ".parsed");
}

bool Epg::ReadSnapshot(const std::string& key, const SourceState& expected, bool allowStale)
{
  const auto started = std::chrono::steady_clock::now();
  std::string path = SnapshotPath();
  // Windows may need a backup rename when replacing an existing file.
  if (!FileUtils::FileExists(path))
    path += ".bak";
  kodi::vfs::FileStatus status;
  if (!kodi::vfs::StatFile(path, status) || status.GetSize() < 8 ||
      status.GetSize() > EpgCacheArchive::MAX_BYTES + 8)
    return false;

  std::string bytes;
  if (FileUtils::GetFileContents(path, bytes) <= 8 ||
      bytes.size() > EpgCacheArchive::MAX_BYTES + 8)
    return false;

  // Verify the whole cache before allocating or decoding records.
  uint64_t storedCrc = 0;
  for (unsigned int shift = 0; shift < 64; shift += 8)
    storedCrc |= static_cast<uint64_t>(static_cast<unsigned char>(
        bytes[bytes.size() - 8 + shift / 8])) << shift;
  bytes.resize(bytes.size() - 8);
  if (storedCrc != crc32(0, reinterpret_cast<const Bytef*>(bytes.data()),
                         static_cast<uInt>(bytes.size())))
    return false;

  EpgCacheArchive ar(bytes, true);
  uint64_t version = 0;
  std::string storedKey;
  SourceState state;
  uint64_t channelCount = 0;
  if (!ar.Field(version) || version != PARSED_EPG_VERSION || !ar.Field(storedKey) ||
      storedKey != key || !ar.Field(state.modified) || !ar.Field(state.size) ||
      !state.Valid() || (!allowStale && !(state == expected)) ||
      !ar.Field(channelCount) || channelCount == 0 || channelCount > MAX_CHANNELS ||
      channelCount > ar.Remaining() / 32)
    return false;

  std::vector<ChannelEpg> channels;
  channels.reserve(static_cast<size_t>(channelCount));
  uint64_t total = 0;
  for (uint64_t c = 0; c < channelCount; ++c)
  {
    ChannelEpg channel;
    std::string id, icon;
    uint64_t nameCount = 0;
    if (!ar.Field(id) || id.empty() || !ar.Field(icon) || !ar.Field(nameCount) ||
        nameCount > ar.Remaining() / 8)
      return false;
    channel.SetId(id);
    channel.SetIconPath(icon);
    for (uint64_t n = 0; n < nameCount; ++n)
    {
      std::string name;
      if (!ar.Field(name))
        return false;
      channel.AddDisplayName(name);
    }

    uint64_t count = 0;
    if (!ar.Field(count) || count > MAX_PROGRAMMES - total ||
        count > ar.Remaining() / (27 * 8))
      return false;
    total += count;
    for (uint64_t n = 0; n < count; ++n)
    {
      EpgEntry entry{m_settings};
      if (!entry.Serialize(ar))
        return false;
      channel.AddEpgEntry(entry);
    }
    channels.emplace_back(std::move(channel));
  }
  if (ar.Remaining() != 0)
    return false;

  m_channelEpgs.swap(channels);
  m_snapshotKey = key;
  m_snapshotState = state;
  m_snapshotLoaded = true;
  m_snapshotUsable = true;
  m_snapshotCurrent = state == expected;
  ApplyEpgMetadata();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started).count();
  Logger::Log(LEVEL_INFO, "%s - Parsed EPG cache restored: %lld ms%s", __FUNCTION__,
              static_cast<long long>(elapsed), state == expected ? "" : " (last valid snapshot)");
  return true;
}

void Epg::WriteSnapshot()
{
  if (!m_snapshotState.Valid() || m_channelEpgs.empty())
    return;

  const auto started = std::chrono::steady_clock::now();
  std::string bytes;
  EpgCacheArchive ar(bytes, false);
  uint64_t version = PARSED_EPG_VERSION;
  uint64_t channelCount = m_channelEpgs.size();
  if (channelCount > MAX_CHANNELS || !ar.Field(version) || !ar.Field(m_snapshotKey) ||
      !ar.Field(m_snapshotState.modified) || !ar.Field(m_snapshotState.size) ||
      !ar.Field(channelCount))
    return;

  uint64_t total = 0;
  for (auto& channel : m_channelEpgs)
  {
    std::string id = channel.GetId(), icon = channel.GetIconPath();
    uint64_t nameCount = channel.GetDisplayNames().size();
    if (!ar.Field(id) || !ar.Field(icon) || !ar.Field(nameCount))
      return;
    for (const auto& pair : channel.GetDisplayNames())
    {
      std::string name = pair.m_displayName;
      if (!ar.Field(name))
        return;
    }
    uint64_t count = channel.GetEpgEntries().size();
    if (count > MAX_PROGRAMMES - total || !ar.Field(count))
      return;
    total += count;
    for (auto& item : channel.GetEpgEntries())
    {
      if (!item.second.Serialize(ar))
        return;
    }
  }

  const uint64_t crc = crc32(0, reinterpret_cast<const Bytef*>(bytes.data()),
                             static_cast<uInt>(bytes.size()));
  for (unsigned int shift = 0; shift < 64; shift += 8)
    bytes.push_back(static_cast<char>((crc >> shift) & 0xff));

  const std::string path = SnapshotPath();
  const std::string tempPath = path + ".tmp";
  kodi::vfs::CFile file;
  if (!file.OpenFileForWrite(tempPath, true))
    return;
  size_t offset = 0;
  while (offset < bytes.size())
  {
    const auto written = file.Write(bytes.data() + offset, bytes.size() - offset);
    if (written <= 0)
      break;
    offset += static_cast<size_t>(written);
  }
  file.Close();
  bool replaced = offset == bytes.size() && kodi::vfs::RenameFile(tempPath, path);
  if (!replaced && offset == bytes.size() && FileUtils::FileExists(path))
  {
    // Win32 VFS rename does not replace an existing target. Retain the old
    // cache as a backup until the new, fully written cache is published.
    const std::string backupPath = path + ".bak";
    FileUtils::DeleteFile(backupPath);
    if (kodi::vfs::RenameFile(path, backupPath))
    {
      replaced = kodi::vfs::RenameFile(tempPath, path);
      if (replaced)
        FileUtils::DeleteFile(backupPath);
      else
        kodi::vfs::RenameFile(backupPath, path);
    }
  }
  if (!replaced)
  {
    FileUtils::DeleteFile(tempPath);
    Logger::Log(LEVEL_ERROR, "%s - Could not replace parsed EPG cache", __FUNCTION__);
    return;
  }
  FileUtils::DeleteFile(path + ".bak");
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started).count();
  Logger::Log(LEVEL_INFO, "%s - Parsed EPG cache saved: %lld ms", __FUNCTION__,
              static_cast<long long>(elapsed));
}

bool Epg::LoadEPG(time_t epgWindowStart, time_t epgWindowEnd)
{
  if (!UsesFileSnapshot())
  {
    m_snapshotLoaded = false;
    m_snapshotUsable = false;
    return ImportEPG(epgWindowStart, epgWindowEnd, false, {});
  }

  m_nextFileCheck = std::chrono::steady_clock::now() + FILE_CHECK_INTERVAL;
  const std::string key = SnapshotKey();
  const SourceState state = GetSourceState();
  const bool sameSnapshot = m_snapshotLoaded && key == m_snapshotKey;
  m_snapshotUsable = sameSnapshot;
  m_snapshotCurrent = false;
  if (sameSnapshot && state.Valid() && state == m_snapshotState)
  {
    m_snapshotCurrent = true;
    Logger::Log(LEVEL_DEBUG, "%s - EPG source unchanged, using parsed RAM cache", __FUNCTION__);
    return true;
  }

  if (!sameSnapshot && ReadSnapshot(key, state, !state.Valid()))
    return true;

  // Keep the entire file generation, not a moving Kodi time window. A
  // previously stat-able source that is temporarily offline keeps its data.
  if ((state.Valid() || !sameSnapshot || !m_snapshotState.Valid()) &&
      ImportEPG(0, 0, true, state))
  {
    m_snapshotKey = key;
    m_snapshotState = state;
    m_snapshotLoaded = true;
    m_snapshotUsable = true;
    m_snapshotCurrent = true;
    WriteSnapshot();
    return true;
  }

  if (sameSnapshot)
  {
    Logger::Log(LEVEL_WARNING, "%s - EPG refresh failed, retaining last valid data", __FUNCTION__);
    return true;
  }

  return ReadSnapshot(key, state, true);
}

void Epg::ApplyEpgMetadata()
{
  LoadGenres();
  if (m_settings->GetEpgLogosMode() != EpgLogosMode::IGNORE_XMLTV)
    ApplyChannelsLogosFromEPG();
}

bool Epg::ImportEPG(time_t epgWindowStart, time_t epgWindowEnd, bool direct,
                    const SourceState& expected)
{
  auto started = std::chrono::high_resolution_clock::now();
  Logger::Log(LEVEL_DEBUG, "%s - EPG Load Start", __FUNCTION__);

  if (m_xmltvLocation.empty())
  {
    Logger::Log(LEVEL_INFO, "%s - EPG file path is not configured. EPG not loaded.", __FUNCTION__);
    return false;
  }

  std::string data;

  if (GetXMLTVFileWithRetries(data, direct))
  {
    if (expected.Valid() && !(GetSourceState() == expected))
    {
      Logger::Log(LEVEL_WARNING, "%s - EPG source changed during read", __FUNCTION__);
      return false;
    }
    std::string decompressedData;
    char* buffer = FillBufferFromXMLTVData(data, decompressedData);

    if (!buffer)
      return false;

    xml_document xmlDoc;
    xml_parse_result result = xmlDoc.load_string(buffer);

    if (!result)
    {
      std::string errorString;
      int offset = GetParseErrorString(buffer, result.offset, errorString);
      Logger::Log(LEVEL_ERROR, "%s - Unable parse EPG XML: %s, offset: %d: \n[ %s \n]", __FUNCTION__, result.description(), offset, errorString.c_str());
      return false;
    }

    const auto& rootElement = xmlDoc.child("tv");
    if (!rootElement)
    {
      Logger::Log(LEVEL_ERROR, "%s - Invalid EPG XML: no <tv> tag found", __FUNCTION__);
      return false;
    }

    auto previous = std::move(m_channelEpgs);
    if (!LoadChannelEpgs(rootElement))
    {
      m_channelEpgs = std::move(previous);
      return false;
    }

    LoadEpgEntries(rootElement, epgWindowStart, epgWindowEnd);

    xmlDoc.reset();
  }
  else
  {
    return false;
  }

  ApplyEpgMetadata();

  int milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::high_resolution_clock::now() - started).count();

  Logger::Log(LEVEL_INFO, "%s - EPG Loaded - %d (ms)", __FUNCTION__, milliseconds);

  return true;
}

bool Epg::GetXMLTVFileWithRetries(std::string& data, bool direct)
{
  int bytesRead = 0;
  int count = 0;

  // Cache is only allowed if refresh mode is disabled
  bool useEPGCache = !direct && m_settings->GetM3URefreshMode() == RefreshMode::DISABLED && m_settings->UseEPGCache();

  while (count < 3) // max 3 tries
  {
    if ((bytesRead = FileUtils::GetCachedFileContents(m_settings, m_settings->GetXMLTVCacheFilename(), m_xmltvLocation, data, useEPGCache)) != 0)
      break;

    Logger::Log(LEVEL_ERROR, "%s - Unable to load EPG file '%s':  file is missing or empty. :%dth try.", __FUNCTION__, m_xmltvLocation.c_str(), ++count);

    if (count < 3)
      std::this_thread::sleep_for(std::chrono::microseconds(2 * 1000 * 1000)); // sleep 2 sec before next try.
  }

  if (bytesRead == 0)
  {
    Logger::Log(LEVEL_ERROR, "%s - Unable to load EPG file '%s':  file is missing or empty. After %d tries.", __FUNCTION__, m_xmltvLocation.c_str(), count);
    return false;
  }

  return true;
}

char* Epg::FillBufferFromXMLTVData(std::string& data, std::string& decompressedData)
{
  char* buffer = nullptr;
  size_t size = data.size();

  // gzip packed
  if (data.size() >= 3 && data[0] == '\x1F' && data[1] == '\x8B' && data[2] == '\x08')
  {
    if (!FileUtils::GzipInflate(data, decompressedData))
    {
      Logger::Log(LEVEL_ERROR, "%s - Invalid EPG file '%s': unable to decompress gzip file.", __FUNCTION__, m_xmltvLocation.c_str());
      return nullptr;
    }
    buffer = decompressedData.data();
    size = decompressedData.size();
  }
  // xz packed
  else if (data.size() >= 6 && data[0] == '\xFD' && data[1] == '7' && data[2] == 'z' &&
           data[3] == 'X' && data[4] == 'Z' && data[5] == '\x00')
  {
    if (!FileUtils::XzDecompress(data, decompressedData))
    {
      Logger::Log(LEVEL_ERROR, "%s - Invalid EPG file '%s': unable to decompress xz/7z file.", __FUNCTION__, m_xmltvLocation.c_str());
      return nullptr;
    }
    buffer = decompressedData.data();
    size = decompressedData.size();
  }
  else
  {
    buffer = &(data[0]);
  }

  XmltvFileFormat fileFormat = GetXMLTVFileFormat(buffer, size);

  if (fileFormat == XmltvFileFormat::INVALID)
  {
    Logger::Log(LEVEL_ERROR, "%s - Invalid EPG file '%s': unable to parse file.", __FUNCTION__, m_xmltvLocation.c_str());
    return nullptr;
  }

  if (fileFormat == XmltvFileFormat::TAR_ARCHIVE)
    buffer += 0x200; // RECORDSIZE = 512

  return buffer;
}

const XmltvFileFormat Epg::GetXMLTVFileFormat(const char* buffer, size_t size)
{
  if (!buffer || size == 0)
    return XmltvFileFormat::INVALID;

  if (size >= 3 && std::memcmp(buffer, "\xEF\xBB\xBF", 3) == 0)
    return XmltvFileFormat::NORMAL;

  size_t start = 0;
  while (start < size && std::strchr(" \t\r\n\f\v", buffer[start]) && buffer[start] != '\0')
    ++start;
  if (start < size && buffer[start] == '<')
    return XmltvFileFormat::NORMAL;

  // tar signatures reside in the header; never inspect outside the buffer.
  if (size > 512 && (std::memcmp(buffer + 257, "ustar", 5) == 0 ||
                     std::memcmp(buffer + 257, "GNUtar", 6) == 0))
    return XmltvFileFormat::TAR_ARCHIVE;

  return XmltvFileFormat::INVALID;
}

bool Epg::LoadChannelEpgs(const xml_node& rootElement)
{
  if (!rootElement)
    return false;

  m_channelEpgs.clear();

  for (const auto& channelNode : rootElement.children("channel"))
  {
    ChannelEpg channelEpg;

    if (channelEpg.UpdateFrom(channelNode, m_channels, m_media))
    {
      ChannelEpg* existingChannelEpg = FindEpgForChannel(channelEpg.GetId());
      if (existingChannelEpg)
      {
        if (existingChannelEpg->CombineNamesAndIconPathFrom(channelEpg))
          Logger::Log(LEVEL_DEBUG, "%s - Combined channel EPG with id '%s' now has display names: '%s'", __FUNCTION__, channelEpg.GetId().c_str(), channelEpg.GetJoinedDisplayNames().c_str());

        continue;
      }

      Logger::Log(LEVEL_DEBUG, "%s - Loaded channel EPG with id '%s' with display names: '%s'", __FUNCTION__, channelEpg.GetId().c_str(), channelEpg.GetJoinedDisplayNames().c_str());

      m_channelEpgs.emplace_back(channelEpg);
    }
  }

  if (m_channelEpgs.size() == 0)
  {
    Logger::Log(LEVEL_ERROR, "%s - EPG channels not found.", __FUNCTION__);
    return false;
  }
  else
  {
    Logger::Log(LEVEL_INFO, "%s - Loaded '%d' EPG channels.", __FUNCTION__, m_channelEpgs.size());
  }

  return true;
}

void Epg::LoadEpgEntries(const xml_node& rootElement, int epgWindowStart, int epgWindowEnd)
{
  int minShiftTime = m_epgTimeShift;
  int maxShiftTime = m_epgTimeShift;
  if (!m_tsOverride)
  {
    minShiftTime = SECONDS_IN_DAY;
    maxShiftTime = -SECONDS_IN_DAY;

    for (const auto& channel : m_channels.GetChannelsList())
    {
      if (channel.GetTvgShift() + m_epgTimeShift < minShiftTime)
        minShiftTime = channel.GetTvgShift() + m_epgTimeShift;
      if (channel.GetTvgShift() + m_epgTimeShift > maxShiftTime)
        maxShiftTime = channel.GetTvgShift() + m_epgTimeShift;
    }

    for (const auto& mediaEntry : m_media.GetMediaEntryList())
    {
      if (mediaEntry.GetTvgShift() + m_epgTimeShift < minShiftTime)
        minShiftTime = mediaEntry.GetTvgShift() + m_epgTimeShift;
      if (mediaEntry.GetTvgShift() + m_epgTimeShift > maxShiftTime)
        maxShiftTime = mediaEntry.GetTvgShift() + m_epgTimeShift;
    }
  }

  ChannelEpg* channelEpg = nullptr;
  int count = 0;

  for (const auto& programmeNode : rootElement.children("programme"))
  {
    std::string id;
    if (!GetAttributeValue(programmeNode, "channel", id))
      continue;

    if (!channelEpg || !StringUtils::EqualsNoCase(channelEpg->GetId(), id))
    {
      if (!(channelEpg = FindEpgForChannel(id)))
        continue;
    }

    EpgEntry entry{m_settings};
    if (entry.UpdateFrom(programmeNode, id, epgWindowStart, epgWindowEnd, minShiftTime, maxShiftTime))
    {
      count++;

      channelEpg->AddEpgEntry(entry);
    }
  }

  Logger::Log(LEVEL_INFO, "%s - Loaded '%d' EPG entries.", __FUNCTION__, count);
}


bool Epg::ReloadEPG()
{
  m_xmltvLocation = m_settings->GetEpgLocation();
  m_epgTimeShift = m_settings->GetEpgTimeshiftSecs();
  m_tsOverride = m_settings->GetTsOverride();
  m_lastStart = 0;
  m_lastEnd = 0;

  if (!LoadEPG(m_lastStart, m_lastEnd))
    return false;

  // Playlist reloads recreate channel/media objects even if XML is unchanged.
  ApplyEpgMetadata();
  MergeEpgDataIntoMedia();

  // Do not announce a new file generation when the source is unavailable.
  if (UsesFileSnapshot() && !m_snapshotCurrent)
    return false;

  for (const auto& myChannel : m_channels.GetChannelsList())
    m_client->TriggerEpgUpdate(myChannel.GetUniqueId());

  m_client->TriggerRecordingUpdate();
  return true;
}

PVR_ERROR Epg::GetEPGForChannel(int channelUid, time_t epgWindowStart, time_t epgWindowEnd, kodi::addon::PVREPGTagsResultSet& results)
{
  for (const auto& myChannel : m_channels.GetChannelsList())
  {
    if (myChannel.GetUniqueId() != channelUid)
      continue;

    if (UsesFileSnapshot())
    {
      if (std::chrono::steady_clock::now() >= m_nextFileCheck)
      {
        if (LoadEPG(epgWindowStart, epgWindowEnd))
          MergeEpgDataIntoMedia();
      }
      if (!m_snapshotUsable)
        return PVR_ERROR_SERVER_ERROR;
    }
    else if (epgWindowStart > m_lastStart || epgWindowEnd > m_lastEnd)
    {
      if (m_xmltvLocation.empty())
        return PVR_ERROR_NO_ERROR;
      if (!LoadEPG(epgWindowStart, epgWindowEnd))
        return PVR_ERROR_SERVER_ERROR;
      MergeEpgDataIntoMedia();
      m_lastStart = epgWindowStart;
      m_lastEnd = epgWindowEnd;
    }

    ChannelEpg* channelEpg = FindEpgForChannel(myChannel);
    if (!channelEpg || channelEpg->GetEpgEntries().size() == 0)
      return PVR_ERROR_NO_ERROR;

    int shift = GetEPGTimezoneShiftSecs(myChannel);

    for (auto& epgEntryPair : channelEpg->GetEpgEntries())
    {
      auto& epgEntry = epgEntryPair.second;
      if ((epgEntry.GetEndTime() + shift) < epgWindowStart)
        continue;

      kodi::addon::PVREPGTag tag;

      epgEntry.UpdateTo(tag, channelUid, shift, m_genreMappings);

      results.Add(tag);

      if ((epgEntry.GetStartTime() + shift) > epgWindowEnd)
        break;
    }

    return PVR_ERROR_NO_ERROR;
  }

  return PVR_ERROR_NO_ERROR;
}

namespace
{
  bool TvgIdMatchesCaseOrNoCase(const std::string& idOne, const std::string& idTwo, bool ignoreCaseForEpgChannelIds)
  {
    if (ignoreCaseForEpgChannelIds)
      return StringUtils::EqualsNoCase(idOne, idTwo);
    else
      return idOne == idTwo;
  }
}

ChannelEpg* Epg::FindEpgForChannel(const std::string& id) const
{
  for (auto& myChannelEpg : m_channelEpgs)
  {
    if (TvgIdMatchesCaseOrNoCase(myChannelEpg.GetId(), id, m_settings->IgnoreCaseForEpgChannelIds()))
      return const_cast<ChannelEpg*>(&myChannelEpg);
  }

  return nullptr;
}

ChannelEpg* Epg::FindEpgForChannel(const Channel& channel) const
{
  for (auto& myChannelEpg : m_channelEpgs)
  {
    if (TvgIdMatchesCaseOrNoCase(myChannelEpg.GetId(), channel.GetTvgId(), m_settings->IgnoreCaseForEpgChannelIds()))
      return const_cast<ChannelEpg*>(&myChannelEpg);
  }

  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayNameWithUnderscores, channel.GetTvgName()) ||
          StringUtils::EqualsNoCase(displayNamePair.m_displayName, channel.GetTvgName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayName, channel.GetChannelName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  return nullptr;
}

ChannelEpg* Epg::FindEpgForMediaEntry(const MediaEntry& mediaEntry) const
{
  for (auto& myChannelEpg : m_channelEpgs)
  {
    if (TvgIdMatchesCaseOrNoCase(myChannelEpg.GetId(), mediaEntry.GetTvgId(), m_settings->IgnoreCaseForEpgChannelIds()))
      return const_cast<ChannelEpg*>(&myChannelEpg);
  }

  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayNameWithUnderscores, mediaEntry.GetTvgName()) ||
          StringUtils::EqualsNoCase(displayNamePair.m_displayName, mediaEntry.GetTvgName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  // Note that prior to merging EPG data a media entries title will be the same a a channels name.
  for (auto& myChannelEpg : m_channelEpgs)
  {
    for (const DisplayNamePair& displayNamePair : myChannelEpg.GetDisplayNames())
    {
      if (StringUtils::EqualsNoCase(displayNamePair.m_displayName, mediaEntry.GetM3UName()))
        return const_cast<ChannelEpg*>(&myChannelEpg);
    }
  }

  return nullptr;
}

void Epg::ApplyChannelsLogosFromEPG()
{
  bool updated = false;

  for (const auto& channel : m_channels.GetChannelsList())
  {
    const ChannelEpg* channelEpg = FindEpgForChannel(channel);
    if (!channelEpg || channelEpg->GetIconPath().empty())
      continue;

    // 1 - prefer icon from playlist
    if (!channel.GetIconPath().empty() && m_settings->GetEpgLogosMode() == EpgLogosMode::PREFER_M3U)
      continue;

    // 2 - prefer icon from epg
    if (!channelEpg->GetIconPath().empty() && channel.GetIconPath() != channelEpg->GetIconPath() &&
        m_settings->GetEpgLogosMode() == EpgLogosMode::PREFER_XMLTV)
    {
      m_channels.GetChannel(channel.GetUniqueId())->SetIconPath(channelEpg->GetIconPath());
      updated = true;
    }
  }

  if (updated)
    m_client->TriggerChannelUpdate();
}

bool Epg::LoadGenres()
{
  if (!FileUtils::FileExists(m_settings->GetGenresLocation()))
    return false;

  std::string data;
  FileUtils::GetFileContents(m_settings->GetGenresLocation(), data);

  if (data.empty())
    return false;

  m_genreMappings.clear();

  char* buffer = &(data[0]);
  xml_document xmlDoc;
  xml_parse_result result = xmlDoc.load_string(buffer);

  if (!result)
  {
    std::string errorString;
    int offset = GetParseErrorString(buffer, result.offset, errorString);
    Logger::Log(LEVEL_ERROR, "%s - Unable parse EPG XML: %s, offset: %d: \n[ %s \n]", __FUNCTION__, result.description(), offset, errorString.c_str());
    return false;
  }

  const auto& rootElement = xmlDoc.child("genres");
  if (!rootElement)
    return false;

  for (const auto& genreNode : rootElement.children("genre"))
  {
    EpgGenre genreMapping;

    if (genreMapping.UpdateFrom(genreNode))
      m_genreMappings.emplace_back(genreMapping);
  }

  xmlDoc.reset();

  if (!m_genreMappings.empty())
    Logger::Log(LEVEL_INFO, "%s - Loaded %d genres", __FUNCTION__, m_genreMappings.size());

  return true;
}

void Epg::MoveOldGenresXMLFileToNewLocation()
{
  //If we don't have a genres.xml file yet copy it if it exists in any of the other old locations.
  //If not copy a placeholder file that allows the settings dialog to function.
  if (FileUtils::FileExists(ADDON_DATA_BASE_DIR + "/" + GENRES_MAP_FILENAME))
    FileUtils::CopyFile(ADDON_DATA_BASE_DIR + "/" + GENRES_MAP_FILENAME, DEFAULT_GENRE_TEXT_MAP_FILE);
  else if (FileUtils::FileExists(FileUtils::GetSystemAddonPath() + "/" + GENRES_MAP_FILENAME))
    FileUtils::CopyFile(FileUtils::GetSystemAddonPath() + "/" + GENRES_MAP_FILENAME, DEFAULT_GENRE_TEXT_MAP_FILE);
  else
    FileUtils::CopyFile(FileUtils::GetResourceDataPath() + "/" + GENRES_MAP_FILENAME, DEFAULT_GENRE_TEXT_MAP_FILE);

  FileUtils::DeleteFile(ADDON_DATA_BASE_DIR + "/" + GENRES_MAP_FILENAME.c_str());
  FileUtils::DeleteFile(FileUtils::GetSystemAddonPath() + "/" + GENRES_MAP_FILENAME.c_str());
}

EpgEntry* Epg::GetLiveEPGEntry(const Channel& myChannel) const
{
  return GetEPGEntry(myChannel, time(nullptr));
}

EpgEntry* Epg::GetEPGEntry(const Channel& myChannel, time_t lookupTime) const
{
  ChannelEpg* channelEpg = FindEpgForChannel(myChannel);
  if (!channelEpg || channelEpg->GetEpgEntries().size() == 0)
    return nullptr;

  int shift = GetEPGTimezoneShiftSecs(myChannel);

  for (auto& epgEntryPair : channelEpg->GetEpgEntries())
  {
    auto& epgEntry = epgEntryPair.second;
    time_t startTime = epgEntry.GetStartTime() + shift;
    time_t endTime = epgEntry.GetEndTime() + shift;
    if (startTime <= lookupTime && endTime > lookupTime)
      return &epgEntry;
    else if (startTime > lookupTime)
      break;
  }

  return nullptr;
}

int Epg::GetEPGTimezoneShiftSecs(const Channel& myChannel) const
{
  return m_tsOverride ? m_epgTimeShift : myChannel.GetTvgShift() + m_epgTimeShift;
}

void Epg::MergeEpgDataIntoMedia()
{
  for (auto& mediaEntry : m_media.GetMediaEntryList())
  {
    ChannelEpg* channelEpg = FindEpgForMediaEntry(mediaEntry);

    // If we have a channel EPG with entries for this media entry
    // then return the first entry as matching. This is a common pattern
    // for channel that only contain a single media item.
    if (channelEpg && !channelEpg->GetEpgEntries().empty())
      mediaEntry.UpdateFrom(channelEpg->GetEpgEntries().begin()->second, m_genreMappings);
  }
}