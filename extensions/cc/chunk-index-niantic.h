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

// SPZ_NIANTIC_chunk_index: the index of a chunked NGSP (v4) file. In a chunked file every core
// stream is one zstd frame per chunk of consecutive points, so a chunk can be read on its own with
// one byte range per stream, while readers that decompress each stream whole see an ordinary file.
// The index describes the file's layout, so it is not a record a cloud carries: saveSpzChunked
// writes it and loadSpzChunkIndex reads it. See "SPZ_NIANTIC_chunk_index" in extensions/README.md.

#ifndef SPZ_CHUNK_INDEX_NIANTIC_H_
#define SPZ_CHUNK_INDEX_NIANTIC_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace spz {

struct SpzChunk {
  uint32_t count = 0;  // points in the chunk
  // Box of the chunk's centers, in the file's fixed-point position units (the values the positions
  // stream stores). A parent's box encloses its children's.
  std::array<int32_t, 3> min = {0, 0, 0};
  std::array<int32_t, 3> max = {0, 0, 0};
  uint8_t flags = 0;
  // Scene units of detail the chunk leaves out; 0 at full detail.
  float error = 0.0f;
  // Children are consecutive entries that come after their parent.
  uint32_t firstChild = 0;
  uint32_t childCount = 0;
  // Compressed bytes of the chunk's zstd frame in each core stream, in stream order.
  std::vector<uint32_t> sizes;
};

struct SpzChunkIndex {
  static constexpr uint8_t kVersion = 1;
  // The chunk's points stand in for its children's: it is stored outside the core streams, from
  // extraOffset on, where readers that don't know the index never see it.
  static constexpr uint8_t kFlagReplace = 1 << 0;
  // The chunk gathers points that lie apart from the rest of the scene, moved out of the other
  // chunks so that their boxes stay tight. A reader can frame the scene without it and read it last.
  static constexpr uint8_t kFlagStragglers = 1 << 1;

  uint8_t numStreams = 0;
  // The first rootCount chunks are roots. In a flat file every chunk is one.
  uint32_t rootCount = 0;
  // Where replace chunks start, from the start of the last core stream's data; 0 if there are none.
  uint64_t extraOffset = 0;
  std::vector<SpzChunk> chunks;
};

// One coordinate (axis 0-2) of point i in a version 2+ positions buffer: 24-bit signed fixed point.
inline int32_t packedCoordinate(const uint8_t* positions, size_t i, int axis) {
  const uint8_t* p = positions + i * 9 + static_cast<size_t>(axis) * 3;
  const uint32_t bits = uint32_t{p[0]} | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16);
  return static_cast<int32_t>(bits << 8) >> 8;
}

// Returns the index of a flat file (no hierarchy): chunk c holds the next counts[c] points of
// positions and carries flags[c] (no flags if empty). frames holds every core stream's compressed
// frames, stream after stream, one per chunk. Returns std::nullopt (after logging) if a frame's
// size doesn't fit the index's 32 bits. Precondition: frames.size() is a non-zero multiple of
// counts.size(), and flags is empty or as long as counts.
std::optional<SpzChunkIndex> flatChunkIndex(const uint8_t* positions,
                                            const std::vector<int32_t>& counts,
                                            const std::vector<uint8_t>& flags,
                                            const std::vector<std::vector<uint8_t>>& frames);

// Returns the whole extension record (type, byteLength, payload) for index.
std::string chunkIndexRecord(const SpzChunkIndex& index);

// Finds and parses the chunk index among the records of an extension zone. Returns std::nullopt if
// there is none, or (after logging) if it is malformed.
std::optional<SpzChunkIndex> findChunkIndex(const uint8_t* zone, size_t zoneSize);

}  // namespace spz

#endif  // SPZ_CHUNK_INDEX_NIANTIC_H_
