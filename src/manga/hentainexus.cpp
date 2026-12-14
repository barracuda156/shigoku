// hentainexus.cpp — implements hentainexus.hpp: three string-scan HTML
// parsers, the reader-blob decipher, and a small blocking transport.

#include "hentainexus.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <numeric>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "../crypto.hpp"
#include "json_util.hpp"
#include "util.hpp"

namespace shigoku::manga {

namespace hn {

namespace {

using json = nlohmann::json;

bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string_view as_text(const std::vector<std::uint8_t>& body) {
  return {reinterpret_cast<const char*>(body.data()), body.size()};
}

// The text between `open` (searched from `from`) and the next `close`;
// npos-safe: "" when either is missing.
std::string_view between(std::string_view raw, std::string_view open,
                         std::string_view close, std::size_t from = 0) {
  const auto at = raw.find(open, from);
  if (at == std::string_view::npos) return {};
  const auto start = at + open.size();
  const auto end = raw.find(close, start);
  if (end == std::string_view::npos) return {};
  return raw.substr(start, end - start);
}

// Markup dropped, whitespace runs folded to one space, entities decoded.
std::string plain_text(std::string_view html) {
  std::string folded;
  bool in_tag = false;
  bool space = false;
  for (const char c : html) {
    if (c == '<') {
      in_tag = true;
      space = true;
      continue;
    }
    if (in_tag) {
      if (c == '>') in_tag = false;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      space = true;
      continue;
    }
    if (space && !folded.empty()) folded += ' ';
    space = false;
    folded += c;
  }
  return detail::html_unescape(folded);
}

// The <td> after the details row labelled `label`.
std::string_view detail_cell(std::string_view raw, std::string_view label) {
  std::string marker = "viewcolumn\">";
  marker += label;
  marker += "</td>";
  const auto at = raw.find(marker);
  if (at == std::string_view::npos) return {};
  return between(raw, "<td>", "</td>", at + marker.size());
}

}  // namespace

bool id_shaped(std::string_view s) {
  if (s.empty() || s.size() > kHnIdMax) return false;
  return std::all_of(s.begin(), s.end(), is_digit);
}

bool path_shaped(std::string_view s) {
  if (s.empty() || s.size() > kHnPathMax) return false;
  const auto hex = [](char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  };
  std::size_t seg = 0;
  for (std::size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == '/') {
      const std::string_view part = s.substr(seg, i - seg);
      if (part.empty() || part == "." || part == "..") return false;
      seg = i + 1;
      continue;
    }
    const char c = s[i];
    if (c == '%') {
      if (i + 2 >= s.size() || !hex(s[i + 1]) || !hex(s[i + 2])) return false;
      i += 2;
      continue;
    }
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) ||
                    c == '.' || c == '_' || c == '-' || c == '+';
    if (!ok) return false;
  }
  return true;
}

std::string image_path(std::string_view url) {
  const std::string prefix = std::string(kHnImageHost) + "/";
  if (url.substr(0, prefix.size()) != prefix) return {};
  const std::string_view path = url.substr(prefix.size());
  return path_shaped(path) ? std::string(path) : std::string();
}

std::string search_url(std::string_view host, std::string_view query) {
  std::string url(host);
  url += "/?q=";
  url += detail::url_encode(query);
  return url;
}

std::string index_url(std::string_view host, std::uint32_t page) {
  std::string url(host);
  if (page <= 1) return url + "/";
  url += "/page/";
  url += std::to_string(page);
  return url;
}

std::string view_url(std::string_view host, std::string_view id) {
  std::string url(host);
  url += "/view/";
  url += id;
  return url;
}

std::string read_url(std::string_view host, std::string_view id) {
  std::string url(host);
  url += "/read/";
  url += id;
  return url;
}

std::optional<std::string> decipher_reader(std::string_view b64) {
  constexpr std::size_t kKeyBlock = 64;
  constexpr std::string_view kSalt = "hentainexus.com";
  constexpr std::array<unsigned, 8> kSteps = {2, 3, 5, 7, 11, 13, 17, 19};

  auto blob = crypto::base64_decode(b64);
  if (!blob.has_value() || blob->size() <= kKeyBlock) return std::nullopt;
  std::vector<std::uint8_t>& d = *blob;
  for (std::size_t i = 0; i < kSalt.size(); ++i) {
    d[i] = static_cast<std::uint8_t>(d[i] ^ static_cast<std::uint8_t>(kSalt[i]));
  }

  unsigned h = 0;
  for (std::size_t i = 0; i < kKeyBlock; ++i) {
    h ^= d[i];
    for (int b = 0; b < 8; ++b) h = (h & 1U) != 0 ? (h >> 1) ^ 12U : h >> 1;
  }
  const unsigned step = kSteps[h & 7U];

  std::array<std::uint8_t, 256> s{};
  std::iota(s.begin(), s.end(), 0);
  unsigned j = 0;
  for (unsigned i = 0; i < 256; ++i) {
    j = (j + s[i] + d[i % kKeyBlock]) & 0xFFU;
    std::swap(s[i], s[j]);
  }

  std::string out;
  out.reserve(d.size() - kKeyBlock);
  unsigned i = 0;
  unsigned jv = 0;
  unsigned l = 0;
  unsigned k = 0;
  for (std::size_t n = kKeyBlock; n < d.size(); ++n) {
    i = (i + step) & 0xFFU;
    jv = (l + s[(jv + s[i]) & 0xFFU]) & 0xFFU;
    l = (l + i + s[i]) & 0xFFU;
    std::swap(s[i], s[jv]);
    k = s[(jv + s[(i + s[(k + l) & 0xFFU]) & 0xFFU]) & 0xFFU];
    out.push_back(static_cast<char>(d[n] ^ k));
  }
  return out;
}

Result<FeedPage, ProviderError> parse_listing(std::string_view raw) {
  static constexpr std::string_view kCard = "<a href=\"/view/";
  FeedPage page;
  std::size_t pos = raw.find(kCard);
  while (pos != std::string_view::npos) {
    const std::size_t id_at = pos + kCard.size();
    pos = raw.find(kCard, id_at);
    const std::string_view card =
        raw.substr(id_at, pos == std::string_view::npos ? std::string_view::npos : pos - id_at);

    const std::string_view id = card.substr(0, card.find('"'));
    if (!id_shaped(id)) continue;
    if (std::any_of(page.rows.begin(), page.rows.end(),
                    [&](const MdManga& m) { return m.id == id; })) {
      continue;
    }
    std::string title = detail::html_unescape(detail::trim(between(card, "title=\"", "\"")));
    if (title.empty()) continue;

    MdManga m;
    m.id = std::string(id);
    m.title = std::move(title);
    m.cover_filename = image_path(between(card, "<img src=\"", "\""));
    page.rows.push_back(std::move(m));
  }
  page.has_next = raw.find("class=\"pagination-next\" href=\"") != std::string_view::npos;
  return page;
}

Result<HnView, ProviderError> parse_view(std::string_view raw) {
  HnView v;
  v.title = plain_text(between(raw, "<h1 class=\"title\">", "</h1>"));
  if (v.title.empty()) return err(ProviderError::decode("view: no title"));

  const std::string_view count = detail::trim(detail_cell(raw, "Pages"));
  if (!count.empty() && count.size() <= 6 &&
      std::all_of(count.begin(), count.end(), is_digit)) {
    v.pages = static_cast<std::uint32_t>(std::stoul(std::string(count)));
  }
  v.description = plain_text(detail_cell(raw, "Description"));
  v.thumb = image_path(between(raw, "<meta property=\"og:image\" content=\"", "\""));
  return v;
}

Result<PageSet, ProviderError> parse_reader(std::string_view raw, std::string_view referer) {
  const std::string_view b64 = between(raw, "initReader(\"", "\"");
  if (b64.empty()) return err(ProviderError::decode("reader: no page list"));
  const auto plain = decipher_reader(b64);
  if (!plain.has_value()) return err(ProviderError::decode("reader: undecipherable page list"));

  const json j = json::parse(*plain, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_array()) {
    return err(ProviderError::decode("reader: page list is not a json array"));
  }
  PageSet set;
  for (const json& row : j) {
    if (!row.is_object() || detail::str_or_empty(row, "type") != "image") continue;
    const std::string path = image_path(detail::str_or_empty(row, "image_fallback"));
    if (path.empty()) return err(ProviderError::decode("reader: unusable page url"));
    const std::string_view name = std::string_view(path).substr(path.rfind('/') + 1);
    const auto dot = name.rfind('.');
    const std::string_view ext =
        dot == std::string_view::npos ? std::string_view() : name.substr(dot + 1);
    if (ext.empty() || ext.size() > 5 ||
        !std::all_of(ext.begin(), ext.end(), [](char c) {
          return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        })) {
      return err(ProviderError::decode("reader: page url has no image extension"));
    }
    char num[16];
    std::snprintf(num, sizeof(num), "%03zu.", set.units.size() + 1);
    set.units.push_back(PageUnit{std::string(kHnImageHost) + "/" + path, std::string(referer),
                                 std::string(num) + std::string(ext)});
  }
  if (set.units.empty()) return err(ProviderError::decode("reader: no pages"));
  return set;
}

MdChapter gallery_chapter(std::string_view id, const HnView& v) {
  MdChapter c;
  c.id = std::string(id);
  c.title = "Oneshot";
  c.pages = v.pages;
  c.lang = "en";
  return c;
}

MdManga gallery_manga(std::string_view id, const HnView& v) {
  MdManga m;
  m.id = std::string(id);
  m.title = v.title;
  m.description = v.description;
  m.cover_filename = v.thumb;
  return m;
}

std::string gallery_id_query(std::string_view q) {
  q = detail::trim(q);
  if (!q.empty() && q.front() == '#') {
    q.remove_prefix(1);
  } else {
    std::string_view rest = q;
    for (const std::string_view scheme : {"https://", "http://"}) {
      if (rest.substr(0, scheme.size()) == scheme) {
        rest.remove_prefix(scheme.size());
        break;
      }
    }
    if (rest.substr(0, 4) == "www.") rest.remove_prefix(4);
    for (const std::string_view path : {"hentainexus.com/view/", "hentainexus.com/read/"}) {
      if (rest.substr(0, path.size()) == path) {
        rest.remove_prefix(path.size());
        q = rest.substr(0, rest.find_first_of("/?#"));
        break;
      }
    }
  }
  return id_shaped(q) ? std::string(q) : std::string();
}

}  // namespace hn

Result<HentaiNexus, ProviderError> HentaiNexus::create() { return with_host(kHnHost); }

Result<HentaiNexus, ProviderError> HentaiNexus::with_host(std::string host) {
  while (!host.empty() && host.back() == '/') host.pop_back();
  auto client = http::Client::create();
  if (!client.has_value()) return err(ProviderError::network());
  return HentaiNexus(std::move(*client), std::move(host));
}

Result<std::vector<std::uint8_t>, ProviderError> HentaiNexus::get(const std::string& url) const {
  http::Request req;
  req.method = http::Method::Get;
  req.url = url;
  req.user_agent = kUserAgent;
  req.accept = http::Accept::Any2xx;
  auto resp = http_.fetch(req);
  if (!resp.has_value() && resp.error().kind == ProviderError::Kind::RateLimited) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    resp = http_.fetch(req);
  }
  return resp;
}

Result<hn::HnView, ProviderError> HentaiNexus::view(std::string_view id) const {
  auto body = get(hn::view_url(host_, id));
  if (!body.has_value()) return err(body.error());
  return hn::parse_view(hn::as_text(*body));
}

Result<std::vector<MdManga>, ProviderError> HentaiNexus::search(std::string_view query) const {
  if (const std::string id = hn::gallery_id_query(query); !id.empty()) {
    auto v = view(id);
    if (v.has_value()) return std::vector<MdManga>{hn::gallery_manga(id, *v)};
    const bool missing =
        v.error().kind == ProviderError::Kind::Http && v.error().status == 404;
    if (!missing) return err(v.error());
    if (query.find_first_of("#/") != std::string_view::npos) return std::vector<MdManga>{};
  }
  auto body = get(hn::search_url(host_, query));
  if (!body.has_value()) return err(body.error());
  auto page = hn::parse_listing(hn::as_text(*body));
  if (!page.has_value()) return err(page.error());
  return std::move(page->rows);
}

Result<std::vector<MdChapter>, ProviderError> HentaiNexus::chapters(
    std::string_view manga_id, std::string_view /*lang*/) const {
  if (!hn::id_shaped(manga_id)) return err(ProviderError::decode("bad gallery id"));
  auto v = view(manga_id);
  if (!v.has_value()) return err(v.error());
  return std::vector<MdChapter>{hn::gallery_chapter(manga_id, *v)};
}

Result<PageSet, ProviderError> HentaiNexus::pages(std::string_view chapter_id,
                                                  bool /*data_saver*/) const {
  if (!hn::id_shaped(chapter_id)) return err(ProviderError::decode("bad gallery id"));
  auto body = get(hn::read_url(host_, chapter_id));
  if (!body.has_value()) return err(body.error());
  return hn::parse_reader(hn::as_text(*body), host_ + "/");
}

std::string HentaiNexus::cover_thumb_url(const MdManga& m) const {
  if (!hn::path_shaped(m.cover_filename)) return {};
  return std::string(kHnImageHost) + "/" + m.cover_filename;
}

std::vector<FeedKind> HentaiNexus::feeds() const { return {FeedKind::Newest}; }

Result<FeedPage, ProviderError> HentaiNexus::feed(FeedKind kind, std::uint32_t page,
                                                  std::string_view /*lang*/) const {
  if (kind != FeedKind::Newest) return err(ProviderError::unsupported());
  auto body = get(hn::index_url(host_, page));
  if (!body.has_value()) return err(body.error());
  return hn::parse_listing(hn::as_text(*body));
}

}  // namespace shigoku::manga
