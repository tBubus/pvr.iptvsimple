/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace iptvsimple
{
namespace utilities
{
// Explicit, versioned serialization, independent of object layout and pointer size.
class EpgCacheArchive
{
public:
  static constexpr size_t MAX_BYTES = 256 * 1024 * 1024;
  static constexpr size_t MAX_STRING = 16 * 1024 * 1024;

  EpgCacheArchive(std::string& bytes, bool reading) : m_bytes(bytes), m_reading(reading) {}

  size_t Remaining() const { return m_bytes.size() - m_pos; }

  template<typename T>
  bool Field(T& value)
  {
    uint64_t encoded = 0;
    if (m_reading)
    {
      if (Remaining() < 8)
        return false;
      for (unsigned int shift = 0; shift < 64; shift += 8)
        encoded |= static_cast<uint64_t>(static_cast<unsigned char>(m_bytes[m_pos++])) << shift;
      value = static_cast<T>(encoded);
    }
    else
    {
      if (m_bytes.size() > MAX_BYTES - 8)
        return false;
      encoded = static_cast<uint64_t>(value);
      for (unsigned int shift = 0; shift < 64; shift += 8)
        m_bytes.push_back(static_cast<char>((encoded >> shift) & 0xff));
    }
    return true;
  }

  bool Field(std::string& value)
  {
    uint64_t length = m_reading ? 0 : value.size();
    if (!Field(length) || length > MAX_STRING)
      return false;
    if (m_reading)
    {
      if (length > Remaining())
        return false;
      value.assign(m_bytes.data() + m_pos, static_cast<size_t>(length));
      m_pos += static_cast<size_t>(length);
    }
    else
    {
      if (length > MAX_BYTES - m_bytes.size())
        return false;
      m_bytes.append(value);
    }
    return true;
  }

private:
  std::string& m_bytes;
  bool m_reading;
  size_t m_pos = 0;
};
} // namespace utilities
} // namespace iptvsimple
