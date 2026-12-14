// hentainexus.hpp — the HentaiNexus source. nsfw() is true, so it stays
// invisible unless `nsfw_sources` is on. English-only, plain HTTPS, no
// challenge page:
//
//   GET /?q={q}     result cards: /view/{id}, title, thumb (30 per page)
//   GET /page/{n}   the newest-first index; page 1 is "/"
//   GET /view/{id}  title, page count, description, og:image
//   GET /read/{id}  initReader("<base64>"): the page list, enciphered
//
// A gallery is one oneshot chapter, as on nhentai. The reader blob is
// a 64-byte key block followed by a stream-ciphered JSON array of
// {image_avif, image_fallback, label, url_label, type}; pages use the WebP
// fallback (there is no AVIF decoder here). Image and thumb URLs live on
// kHnImageHost and are stable across fetches.
//
// Ids are digit-vetted at parse time and again before they shape a path;
// one unusable page URL fails the whole chapter.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../error.hpp"
#include "../http.hpp"
#include "../result.hpp"
#include "model.hpp"
#include "source.hpp"

namespace shigoku::manga {

inline constexpr const char* kHnHost = "https://hentainexus.com";
inline constexpr const char* kHnImageHost = "https://images.hentainexus.com";
inline constexpr std::size_t kHnIdMax = 10;
// Longest image path we accept (live paths run to ~600 bytes).
inline constexpr std::size_t kHnPathMax = 2048;

namespace hn {

// 1..kHnIdMax ASCII digits.
[[nodiscard]] bool id_shaped(std::string_view s);

// A path on kHnImageHost ("v2/<hex>/001.webp"): non-empty, ≤ kHnPathMax,
// in the site's encoding — [A-Za-z0-9._-], '+' and %XX escapes — between
// '/'s, with no empty, "." or ".." segment. Filenames are often the
// uploader's, encoded ("%5BCircle%5D+Title+-+p001.webp"), so they never
// name a file on disk.
[[nodiscard]] bool path_shaped(std::string_view s);

// The path of an absolute kHnImageHost URL; "" for any other URL or a path
// that fails path_shaped.
[[nodiscard]] std::string image_path(std::string_view url);

//   search_url: {host}/?q={enc}
//   index_url:  {host}/ for page ≤ 1, else {host}/page/{n}
//   view_url:   {host}/view/{id}
//   read_url:   {host}/read/{id}
[[nodiscard]] std::string search_url(std::string_view host, std::string_view query);
[[nodiscard]] std::string index_url(std::string_view host, std::uint32_t page);
[[nodiscard]] std::string view_url(std::string_view host, std::string_view id);
[[nodiscard]] std::string read_url(std::string_view host, std::string_view id);

// The reader blob deciphered. nullopt when it is not base64 or carries
// nothing past the key block.
[[nodiscard]] std::optional<std::string> decipher_reader(std::string_view b64);

// What a gallery page says about itself.
struct HnView {
  std::string title;
  std::uint32_t pages = 0;
  std::string description;
  std::string thumb;  // image_path of og:image; "" = none.
  friend bool operator==(const HnView&, const HnView&) = default;
};

// A results or index page: one row per /view/{digits} card (the nav's
// /view/random is no card), title from the card header, cover_filename =
// image_path of the card's thumb ("" keeps the row). Rows without a title
// are dropped, duplicate ids collapse to the first. has_next = the page
// links a next page. No cards is Ok(empty).
[[nodiscard]] Result<FeedPage, ProviderError> parse_listing(std::string_view raw);

// The gallery page. No <h1 class="title"> → Decode; a missing page count
// parses as 0.
[[nodiscard]] Result<HnView, ProviderError> parse_view(std::string_view raw);

// The reader page → pages in document order, name_hint "{NNN}.{ext}" from
// the page's position and its URL's extension (1-5 letters/digits). Rows
// whose type is not "image" are skipped; an image row whose image_fallback
// fails image_path or has no such extension fails the whole parse, as do
// a missing/undecipherable blob and an empty result.
[[nodiscard]] Result<PageSet, ProviderError> parse_reader(std::string_view raw,
                                                          std::string_view referer);

// Chapter "" (oneshot), title "Oneshot", lang "en".
[[nodiscard]] MdChapter gallery_chapter(std::string_view id, const HnView& v);
[[nodiscard]] MdManga gallery_manga(std::string_view id, const HnView& v);

// A query naming one gallery → its id, else "". Accepted: "22563", "#22563",
// and /view/ or /read/ links on hentainexus.com (scheme and www optional,
// anything after the id ignored). Whitespace-trimmed.
[[nodiscard]] std::string gallery_id_query(std::string_view q);

}  // namespace hn

// Blocking transport (worker threads). 429 → sleep 1s, retry once.
class HentaiNexus final : public MangaSource {
 public:
  [[nodiscard]] static Result<HentaiNexus, ProviderError> create();
  // Test seam: a loopback fixture server. Page and thumb URLs still name
  // kHnImageHost; only the site requests move.
  [[nodiscard]] static Result<HentaiNexus, ProviderError> with_host(std::string host);

  [[nodiscard]] std::string_view key() const override { return "hn"; }
  [[nodiscard]] std::string_view name() const override { return "HentaiNexus"; }
  [[nodiscard]] bool nsfw() const override { return true; }

  // A query gallery_id_query accepts fetches that gallery's page instead.
  // On a 404 a bare number is searched as a word; a link or #id answers
  // empty.
  [[nodiscard]] Result<std::vector<MdManga>, ProviderError> search(
      std::string_view query) const override;

  // The one oneshot chapter; `lang` is ignored (English-only site).
  [[nodiscard]] Result<std::vector<MdChapter>, ProviderError> chapters(
      std::string_view manga_id, std::string_view lang) const override;

  // data_saver is ignored: one quality.
  [[nodiscard]] Result<PageSet, ProviderError> pages(
      std::string_view chapter_id, bool data_saver) const override;

  // {kHnImageHost}/{cover_filename}; never fetches.
  [[nodiscard]] std::string cover_thumb_url(const MdManga& m) const override;

  // The index is the only ranking the site has: Newest.
  [[nodiscard]] std::vector<FeedKind> feeds() const override;
  [[nodiscard]] Result<FeedPage, ProviderError> feed(FeedKind kind, std::uint32_t page,
                                                     std::string_view lang) const override;

 private:
  HentaiNexus(http::Client client, std::string host)
      : http_(std::move(client)), host_(std::move(host)) {}

  [[nodiscard]] Result<std::vector<std::uint8_t>, ProviderError> get(
      const std::string& url) const;
  [[nodiscard]] Result<hn::HnView, ProviderError> view(std::string_view id) const;

  http::Client http_;
  std::string host_;
};

}  // namespace shigoku::manga
