// avif_decode.hpp — ISO-BMFF AVIF sniff + a thin libavif wrapper, the AVIF
// counterpart of webp_decode.hpp. HAVE_AVIF is a PUBLIC compile definition of
// the shigoku_avif_decode target, set only when built WITH_AVIF.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace shigoku {

// An ftyp box whose major or compatible brands include avif/avis.
[[nodiscard]] bool looks_like_avif(const std::uint8_t* data, std::size_t len);

#ifdef HAVE_AVIF

// First frame as RGBA8, row-major top-down. max_dim 0 leaves only libavif's
// own limits; otherwise a wider or taller image fails before pixel decode.
[[nodiscard]] bool decode_avif(const std::uint8_t* data, std::size_t len,
                               std::uint32_t max_dim,
                               std::vector<std::uint8_t>& rgba, int* out_w,
                               int* out_h);

#endif  // HAVE_AVIF

}  // namespace shigoku
