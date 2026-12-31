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


#include "zstd-batch.h"
#include "load-spz.h"

#include <zstd.h>

#include <algorithm>
#include <atomic>
#include <future>
#include <memory>
#include <thread>

namespace spz {
namespace {
// One worker's zstd context and output buffer, reused from frame to frame.
class Compressor {
public:
  bool compress(ByteSpan src, const ZstdTuning& tuning, std::vector<uint8_t>* out) {
    if (!cctx_) return false;
    const size_t bound = ZSTD_compressBound(src.size);
    if (bound > capacity_) {
      buffer_.reset();  // before the new one is allocated
      buffer_.reset(new uint8_t[bound]);
      capacity_ = bound;
    }
    ZSTD_CCtx_reset(cctx_.get(), ZSTD_reset_session_and_parameters);
    if (!set(ZSTD_c_compressionLevel, tuning.level) || !set(ZSTD_c_strategy, tuning.strategy) ||
        !set(ZSTD_c_minMatch, tuning.minMatch) || !set(ZSTD_c_searchLog, tuning.searchLog)) {
      return false;
    }
    const size_t size = ZSTD_compress2(cctx_.get(), buffer_.get(), capacity_, src.data, src.size);
    if (ZSTD_isError(size)) return false;
    out->assign(buffer_.get(), buffer_.get() + size);
    return true;
  }

private:
  bool set(ZSTD_cParameter parameter, int value) {
    return !ZSTD_isError(ZSTD_CCtx_setParameter(cctx_.get(), parameter, value));
  }

  struct Free {
    void operator()(ZSTD_CCtx* cctx) const { ZSTD_freeCCtx(cctx); }
  };
  std::unique_ptr<ZSTD_CCtx, Free> cctx_{ZSTD_createCCtx()};
  std::unique_ptr<uint8_t[]> buffer_;
  size_t capacity_ = 0;
};

class Decompressor {
public:
  bool decompress(const DecompressTask& t) {
    if (!dctx_) return false;
    const size_t size = ZSTD_decompressDCtx(dctx_.get(), t.dst, t.dstSize, t.src, t.srcSize);
    return !ZSTD_isError(size) && size == t.dstSize;
  }

private:
  struct Free {
    void operator()(ZSTD_DCtx* dctx) const { ZSTD_freeDCtx(dctx); }
  };
  std::unique_ptr<ZSTD_DCtx, Free> dctx_{ZSTD_createDCtx()};
};

// Runs task(state, 0) ... task(state, count - 1), spread over at most one thread per core, each
// with its own State.
template <typename State, typename Task>
void runParallel(size_t count, const Task& task) {
#if defined(__EMSCRIPTEN__)
  // TODO: Add support for parallel execution on WASM.
  State state;
  for (size_t i = 0; i < count; i++) {
    task(state, i);
  }
#else
  const size_t workers =
    std::min<size_t>(count, std::max(1u, std::thread::hardware_concurrency()));
  std::atomic<size_t> next{0};
  std::vector<std::future<void>> futures;
  futures.reserve(workers);
  for (size_t w = 0; w < workers; w++) {
    futures.push_back(std::async(std::launch::async, [&next, count, &task]() {
      State state;
      for (size_t i = next++; i < count; i = next++) {
        task(state, i);
      }
    }));
  }
  for (auto& f : futures) {
    f.get();
  }
#endif
}
}  // namespace

bool compressAll(const std::vector<ByteSpan>& srcs, const std::vector<ZstdTuning>& tunings,
                 std::vector<std::vector<uint8_t>>* compressed) {
  compressed->assign(srcs.size(), {});
  std::vector<uint8_t> succeeded(srcs.size(), 0);
  runParallel<Compressor>(srcs.size(), [&](Compressor& compressor, size_t i) {
    const ZstdTuning tuning = i < tunings.size() ? tunings[i] : ZstdTuning{};
    succeeded[i] = compressor.compress(srcs[i], tuning, &(*compressed)[i]);
  });
  if (std::find(succeeded.begin(), succeeded.end(), 0) != succeeded.end()) {
    SpzLog("[SPZ ERROR] compressAll: ZSTD compression failed");
    return false;
  }
  return true;
}

std::vector<uint8_t> decompressAll(const std::vector<DecompressTask>& tasks) {
  std::vector<uint8_t> succeeded(tasks.size(), 0);
  runParallel<Decompressor>(tasks.size(), [&tasks, &succeeded](Decompressor& decompressor, size_t i) {
    succeeded[i] = decompressor.decompress(tasks[i]);
  });
  return succeeded;
}

}  // namespace spz
