#include "avif_decode.hpp"

#include <cstring>

#ifdef HAVE_AVIF
#include <avif/avif.h>
#if AVIF_VERSION_MAJOR < 1
#error "WITH_AVIF needs libavif >= 1.0"
#endif
#endif

namespace shigoku {

namespace {

std::uint32_t be32(const std::uint8_t* p) {
  return (static_cast<std::uint32_t>(p[0]) << 24) |
         (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

bool avif_brand(const std::uint8_t* p) {
  return std::memcmp(p, "avif", 4) == 0 || std::memcmp(p, "avis", 4) == 0;
}

#ifdef HAVE_AVIF
constexpr std::uint64_t kMaxPixels = std::uint64_t{1} << 26;
#endif

}  // namespace

bool looks_like_avif(const std::uint8_t* data, std::size_t len) {
  if (data == nullptr || len < 16) return false;
  if (std::memcmp(data + 4, "ftyp", 4) != 0) return false;
  const std::uint32_t box = be32(data);
  if (box < 16 || box > len) return false;
  if (avif_brand(data + 8)) return true;
  for (std::size_t off = 16; off + 4 <= box; off += 4) {
    if (avif_brand(data + off)) return true;
  }
  return false;
}

#ifdef HAVE_AVIF

bool decode_avif(const std::uint8_t* data, std::size_t len, std::uint32_t max_dim,
                 std::vector<std::uint8_t>& rgba, int* out_w, int* out_h) {
  rgba.clear();
  if (data == nullptr || len == 0) return false;
  avifDecoder* dec = avifDecoderCreate();
  if (dec == nullptr) return false;
  dec->strictFlags = AVIF_STRICT_DISABLED;
  dec->ignoreExif = AVIF_TRUE;
  dec->ignoreXMP = AVIF_TRUE;

  bool ok = false;
  if (avifDecoderSetIOMemory(dec, data, len) == AVIF_RESULT_OK &&
      avifDecoderParse(dec) == AVIF_RESULT_OK) {
    const std::uint32_t w = dec->image->width;
    const std::uint32_t h = dec->image->height;
    const bool fits = w > 0 && h > 0 && (max_dim == 0 || (w <= max_dim && h <= max_dim)) &&
                      std::uint64_t{w} * h <= kMaxPixels;
    if (fits && avifDecoderNextImage(dec) == AVIF_RESULT_OK) {
      avifRGBImage rgb;
      avifRGBImageSetDefaults(&rgb, dec->image);
      rgb.format = AVIF_RGB_FORMAT_RGBA;
      rgb.depth = 8;
      rgb.rowBytes = w * 4u;
      rgba.assign(static_cast<std::size_t>(w) * h * 4u, 0);
      rgb.pixels = rgba.data();
      if (avifImageYUVToRGB(dec->image, &rgb) == AVIF_RESULT_OK) {
        *out_w = static_cast<int>(w);
        *out_h = static_cast<int>(h);
        ok = true;
      }
    }
  }
  avifDecoderDestroy(dec);
  if (!ok) rgba.clear();
  return ok;
}

#endif  // HAVE_AVIF

}  // namespace shigoku
