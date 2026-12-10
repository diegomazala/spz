/*
MIT License

Copyright (c) 2026 Niantic Spatial

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/

#include "chunk-index-niantic.h"

#include "extension-frames.h"
#include "load-spz.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <sstream>

namespace spz {
namespace {
// Payload: a head, then chunkCount entries of entryBytes each. All little-endian.
//   head:  u8 version, u8 numStreams, u16 entryBytes, u32 chunkCount, u32 rootCount, u32 reserved,
//          u64 extraOffset
//   entry: u32 count, i24 min[3], i24 max[3], u8 flags, u8 reserved, f32 error, u32 firstChild,
//          u32 childCount, u32 size[numStreams]
constexpr size_t kHeadBytes = 24;
constexpr size_t kEntryFixedBytes = 36;

void writeInt24(std::ostream& os, int32_t v) {
  const char bytes[3] = {static_cast<char>(v), static_cast<char>(v >> 8), static_cast<char>(v >> 16)};
  os.write(bytes, sizeof(bytes));
}

template <class T>
T readAt(const uint8_t* p) {
  T v;
  std::memcpy(&v, p, sizeof(T));
  return v;
}

std::optional<SpzChunkIndex> parseChunkIndex(const uint8_t* payload, size_t size) {
  if (size < kHeadBytes || payload[0] != SpzChunkIndex::kVersion) {
    SpzLog("[SPZ ERROR] chunk index: unsupported version or truncated head");
    return std::nullopt;
  }
  SpzChunkIndex index;
  index.numStreams = payload[1];
  const size_t entryBytes = readAt<uint16_t>(payload + 2);
  const size_t chunkCount = readAt<uint32_t>(payload + 4);
  index.rootCount = readAt<uint32_t>(payload + 8);
  index.extraOffset = readAt<uint64_t>(payload + 16);
  const size_t knownBytes = kEntryFixedBytes + size_t{index.numStreams} * sizeof(uint32_t);
  // Later versions may grow the entries (entryBytes) or append fields after them.
  if (index.numStreams == 0 || entryBytes < knownBytes || index.rootCount > chunkCount ||
      chunkCount > (size - kHeadBytes) / entryBytes) {
    SpzLog("[SPZ ERROR] chunk index: head doesn't match the record's %zu bytes", size);
    return std::nullopt;
  }
  index.chunks.resize(chunkCount);
  for (size_t i = 0; i < chunkCount; i++) {
    const uint8_t* e = payload + kHeadBytes + i * entryBytes;
    SpzChunk& chunk = index.chunks[i];
    chunk.count = readAt<uint32_t>(e);
    for (int axis = 0; axis < 3; axis++) {
      // A box is two points in the positions stream's layout.
      chunk.min[axis] = packedCoordinate(e + 4, 0, axis);
      chunk.max[axis] = packedCoordinate(e + 4, 1, axis);
    }
    chunk.flags = e[22];
    chunk.error = readAt<float>(e + 24);
    chunk.firstChild = readAt<uint32_t>(e + 28);
    chunk.childCount = readAt<uint32_t>(e + 32);
    if (chunk.childCount > 0 &&
        (chunk.firstChild <= i || chunk.firstChild >= chunkCount ||
         chunk.childCount > chunkCount - chunk.firstChild)) {
      SpzLog("[SPZ ERROR] chunk index: chunk %zu's children don't follow it", i);
      return std::nullopt;
    }
    chunk.sizes.resize(index.numStreams);
    std::memcpy(chunk.sizes.data(), e + kEntryFixedBytes, chunk.sizes.size() * sizeof(uint32_t));
  }
  return index;
}
}  // namespace

std::optional<SpzChunkIndex> flatChunkIndex(const uint8_t* positions,
                                            const std::vector<int32_t>& counts,
                                            const std::vector<uint8_t>& flags,
                                            const std::vector<std::vector<uint8_t>>& frames) {
  SpzChunkIndex index;
  index.numStreams = static_cast<uint8_t>(frames.size() / counts.size());
  index.rootCount = static_cast<uint32_t>(counts.size());
  index.chunks.resize(counts.size());
  size_t first = 0;
  for (size_t c = 0; c < counts.size(); c++) {
    SpzChunk& chunk = index.chunks[c];
    chunk.count = static_cast<uint32_t>(counts[c]);
    chunk.flags = flags.empty() ? 0 : flags[c];
    for (int axis = 0; axis < 3; axis++) {
      chunk.min[axis] = chunk.max[axis] = packedCoordinate(positions, first, axis);
      for (size_t i = first + 1; i < first + chunk.count; i++) {
        const int32_t v = packedCoordinate(positions, i, axis);
        chunk.min[axis] = std::min(chunk.min[axis], v);
        chunk.max[axis] = std::max(chunk.max[axis], v);
      }
    }
    first += chunk.count;
    for (size_t s = 0; s < index.numStreams; s++) {
      const size_t bytes = frames[s * counts.size() + c].size();
      if (bytes > std::numeric_limits<uint32_t>::max()) {
        SpzLog("[SPZ ERROR] chunk index: chunk %zu's frame exceeds 4 GiB; use smaller chunks", c);
        return std::nullopt;
      }
      chunk.sizes.push_back(static_cast<uint32_t>(bytes));
    }
  }
  return index;
}

std::string chunkIndexRecord(const SpzChunkIndex& index) {
  std::ostringstream os;
  writeValue(os, SpzChunkIndex::kVersion);
  writeValue(os, index.numStreams);
  writeValue(os, static_cast<uint16_t>(kEntryFixedBytes + index.numStreams * sizeof(uint32_t)));
  writeValue(os, static_cast<uint32_t>(index.chunks.size()));
  writeValue(os, index.rootCount);
  writeValue(os, uint32_t{0});
  writeValue(os, index.extraOffset);
  for (const SpzChunk& chunk : index.chunks) {
    writeValue(os, chunk.count);
    for (int32_t v : chunk.min) writeInt24(os, v);
    for (int32_t v : chunk.max) writeInt24(os, v);
    writeValue(os, chunk.flags);
    writeValue(os, uint8_t{0});
    writeValue(os, chunk.error);
    writeValue(os, chunk.firstChild);
    writeValue(os, chunk.childCount);
    for (uint32_t size : chunk.sizes) writeValue(os, size);
  }
  std::ostringstream record;
  writeExtensionRecord(record, SpzExtensionType::SPZ_NIANTIC_chunk_index, os.str());
  return record.str();
}

std::optional<SpzChunkIndex> findChunkIndex(const uint8_t* zone, size_t zoneSize) {
  // Records are [u32 type][u32 byteLength][payload], back to back.
  constexpr size_t kRecordHeadBytes = 2 * sizeof(uint32_t);
  for (size_t at = 0; zoneSize - at >= kRecordHeadBytes;) {
    const uint32_t type = readAt<uint32_t>(zone + at);
    const size_t byteLength = readAt<uint32_t>(zone + at + sizeof(uint32_t));
    at += kRecordHeadBytes;
    if (byteLength > zoneSize - at) break;
    if (type == static_cast<uint32_t>(SpzExtensionType::SPZ_NIANTIC_chunk_index)) {
      return parseChunkIndex(zone + at, byteLength);
    }
    at += byteLength;
  }
  return std::nullopt;
}

}  // namespace spz
