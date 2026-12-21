#pragma once

#include <cstddef>
#include <memory>
#include <zstd.h>

namespace waydisplay {

/* One context per receiver. Each tile is an independent frame and must
 * produce the complete expected output, including after a decoding error. */
class TileDecompressor {
  public:
    bool decompress(const void* src, size_t size, void* dst, size_t expected) {
        if (!src || !size || !dst || !expected)
        {
            return false;
        }
        if (!context_)
        {
            context_.reset(ZSTD_createDCtx());
            if (!context_)
            {
                return false;
            }
        }
        const size_t result = ZSTD_decompressDCtx(context_.get(), dst, expected, src, size);
        return !ZSTD_isError(result) && result == expected;
    }

  private:
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context_{nullptr, ZSTD_freeDCtx};
};

} // namespace waydisplay
