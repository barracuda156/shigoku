// manga_hentainexus_live_smoke.cpp — SHIGOKU_LIVE=1 hits the real site:
// search → the first hit again by its number → the oneshot chapter → pages
// (the reader blob deciphered) → the first page's bytes and the row's cover
// → the Newest feed. Skips (exit 0) without the env var.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "../src/http.hpp"
#include "../src/manga/hentainexus.hpp"

namespace {

int fail(const char* stage, const shigoku::ProviderError& e) {
  std::fprintf(stderr, "hn_live_smoke: FAIL %s kind=%d status=%u detail=%s\n", stage,
               static_cast<int>(e.kind), e.status, e.detail.c_str());
  return 1;
}

int fail(const char* what) {
  std::fprintf(stderr, "hn_live_smoke: FAIL %s\n", what);
  return 1;
}

shigoku::Result<std::vector<std::uint8_t>, shigoku::ProviderError> fetch(
    const shigoku::http::Client& client, const std::string& url, const std::string& referer) {
  shigoku::http::Request req;
  req.method = shigoku::http::Method::Get;
  req.url = url;
  req.user_agent = shigoku::manga::kUserAgent;
  req.accept = shigoku::http::Accept::Any2xx;
  if (!referer.empty()) req.extra_headers.push_back({"Referer", referer});
  return client.fetch(req);
}

}  // namespace

int main() {
  if (std::getenv("SHIGOKU_LIVE") == nullptr) {
    std::printf("hn_live_smoke: SKIP (SHIGOKU_LIVE not set)\n");
    return 0;
  }
  using namespace shigoku::manga;

  auto hx = HentaiNexus::create();
  if (!hx.has_value()) return fail("create", hx.error());

  auto results = hx->search("sister");
  if (!results.has_value()) return fail("search", results.error());
  if (results->empty()) return fail("zero search results");
  const MdManga& first = results->front();
  std::printf("search: %zu results; \"%s\" id=%s\n", results->size(), first.title.c_str(),
              first.id.c_str());

  auto by_id = hx->search(first.id);
  if (!by_id.has_value()) return fail("search-by-id", by_id.error());
  if (by_id->size() != 1 || by_id->front().id != first.id) {
    return fail("search by number did not answer that one gallery");
  }
  std::printf("search-by-id: %s -> \"%s\"\n", first.id.c_str(), by_id->front().title.c_str());

  auto chapters = hx->chapters(first.id, "en");
  if (!chapters.has_value()) return fail("chapters", chapters.error());
  if (chapters->size() != 1) return fail("expected one oneshot chapter");
  std::printf("chapters: oneshot pages=%u\n", chapters->front().pages);

  auto pages = hx->pages(chapters->front().id, false);
  if (!pages.has_value()) return fail("pages", pages.error());
  if (pages->units.empty() || pages->units.size() != chapters->front().pages) {
    std::fprintf(stderr, "hn_live_smoke: FAIL %zu pages vs %u advertised\n",
                 pages->units.size(), chapters->front().pages);
    return 1;
  }
  std::printf("pages: %zu units, first hint=%s\n", pages->units.size(),
              pages->units.front().name_hint.c_str());

  auto client = shigoku::http::Client::create();
  if (!client.has_value()) return fail("client", client.error());
  auto page = fetch(*client, pages->units.front().url, pages->units.front().referer);
  if (!page.has_value()) return fail("page-get", page.error());
  const bool webp = page->size() >= 12 && (*page)[0] == 'R' && (*page)[1] == 'I' &&
                    (*page)[2] == 'F' && (*page)[3] == 'F' && (*page)[8] == 'W' &&
                    (*page)[9] == 'E' && (*page)[10] == 'B' && (*page)[11] == 'P';
  std::printf("page-get: %zu bytes, webp=%s\n", page->size(), webp ? "yes" : "no");
  if (page->size() < 1024) return fail("page body too small to be an image");

  const std::string cover = hx->cover_thumb_url(first);
  if (cover.empty()) return fail("first row has no cover");
  auto thumb = fetch(*client, cover, "");
  if (!thumb.has_value()) return fail("cover-get", thumb.error());
  std::printf("cover-get: %zu bytes\n", thumb->size());

  auto newest = hx->feed(FeedKind::Newest, 1, "en");
  if (!newest.has_value()) return fail("feed", newest.error());
  if (newest->rows.empty()) return fail("empty Newest feed");
  std::printf("feed: Newest page 1 has %zu rows, next=%s\n", newest->rows.size(),
              newest->has_next ? "yes" : "no");

  std::printf("hn_live_smoke: PASS\n");
  return 0;
}
