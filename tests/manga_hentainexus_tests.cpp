// manga_hentainexus_tests.cpp — golden tests for src/manga/hentainexus.hpp.
// Offline: the vets and URL builders, the decipher against fixed vectors,
// the three HTML parsers over tests/fixtures/hentainexus/ (captured live)
// plus synthetic cases, the nsfw gate, and the transport over a loopback
// server.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <sys/socket.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../src/crypto.hpp"
#include "../src/manga/hentainexus.hpp"

using namespace shigoku;
using namespace shigoku::manga;
using namespace shigoku::manga::hn;

namespace {

std::string read_fixture(const char* name) {
  const std::string path = std::string(SHIGOKU_TEST_FIXTURES_DIR) + "/" + name;
  std::ifstream f(path, std::ios::binary);
  REQUIRE_MESSAGE(f.good(), "missing fixture: " << path);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::string to_hex(std::string_view s) {
  std::string out;
  char buf[3];
  for (const char c : s) {
    std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned>(static_cast<unsigned char>(c)));
    out += buf;
  }
  return out;
}

// The cipher's keystream depends only on the key block, so a blob for any
// plaintext is key ‖ (plaintext XOR the keystream deciphered from zeros).
std::string reader_page(const std::string& plaintext) {
  std::vector<std::uint8_t> blob(64, 0x5a);
  blob.resize(64 + plaintext.size(), 0);
  const auto zeros = crypto::base64_encode(blob.data(), blob.size());
  const auto ks = decipher_reader(zeros);
  REQUIRE(ks.has_value());
  for (std::size_t i = 0; i < plaintext.size(); ++i) {
    blob[64 + i] = static_cast<std::uint8_t>(plaintext[i] ^ (*ks)[i]);
  }
  return "<script>initReader(\"" + crypto::base64_encode(blob.data(), blob.size()) +
         "\", \"t\", 1, {});</script>";
}

const std::string kImg = std::string(kHnImageHost) + "/v2/abc123/";

}  // namespace

TEST_CASE("id_shaped_accepts_digit_runs_only") {
  CHECK(id_shaped("22563"));
  CHECK(id_shaped("1"));
  CHECK(id_shaped(std::string(kHnIdMax, '9')));
  CHECK_FALSE(id_shaped(""));
  CHECK_FALSE(id_shaped(std::string(kHnIdMax + 1, '9')));
  CHECK_FALSE(id_shaped("random"));
  CHECK_FALSE(id_shaped("12a"));
  CHECK_FALSE(id_shaped("../7"));
  CHECK_FALSE(id_shaped(" 1"));
}

TEST_CASE("path_shaped_and_image_path") {
  CHECK(path_shaped("v2/78da1d8e/001.webp"));
  CHECK(path_shaped("v2/78da1d8e/001.png.thumb.jpg"));
  CHECK(path_shaped("v2/78da/%5BMetronauts+%28Tsumetoro%29%5D+Title+-+p001+%5Bx3200%5D.webp"));
  CHECK(path_shaped("v2/x/Wait....webp"));  // dots inside a segment are a name.
  CHECK(path_shaped(std::string(kHnPathMax, 'a')));
  CHECK_FALSE(path_shaped(""));
  CHECK_FALSE(path_shaped("/v2/x/001.webp"));
  CHECK_FALSE(path_shaped("v2/x/"));
  CHECK_FALSE(path_shaped("v2//001.webp"));
  CHECK_FALSE(path_shaped("v2/../001.webp"));
  CHECK_FALSE(path_shaped("v2/./001.webp"));
  CHECK_FALSE(path_shaped(".."));
  CHECK_FALSE(path_shaped("v2/x/001.webp?t=1"));
  CHECK_FALSE(path_shaped("v2/x/a b.webp"));
  CHECK_FALSE(path_shaped("v2/x/(raw).webp"));
  CHECK_FALSE(path_shaped("v2/x/%5G.webp"));
  CHECK_FALSE(path_shaped("v2/x/a%5"));
  CHECK_FALSE(path_shaped("v2/x/a%"));
  CHECK_FALSE(path_shaped(std::string(kHnPathMax + 1, 'a')));

  CHECK(image_path(kImg + "001.webp") == "v2/abc123/001.webp");
  CHECK(image_path("https://evil.example/v2/abc123/001.webp").empty());
  CHECK(image_path("http://images.hentainexus.com/v2/abc123/001.webp").empty());
  CHECK(image_path("https://images.hentainexus.com.evil/v2/001.webp").empty());
  CHECK(image_path(kImg + "001.webp\"onerror=x").empty());
  CHECK(image_path("").empty());
}

TEST_CASE("url_builders_exact_string") {
  CHECK(search_url("https://h", "sister") == "https://h/?q=sister");
  CHECK(search_url("https://h", "artist:a b") == "https://h/?q=artist%3Aa%20b");
  CHECK(index_url("https://h", 0) == "https://h/");
  CHECK(index_url("https://h", 1) == "https://h/");
  CHECK(index_url("https://h", 2) == "https://h/page/2");
  CHECK(view_url("https://h", "22563") == "https://h/view/22563");
  CHECK(read_url("https://h", "22563") == "https://h/read/22563");
}

TEST_CASE("decipher_reader_known_answers") {
  // Key block, then 16 zero bytes: the output is the raw keystream. The
  // three blocks take different cipher steps (13, 19, 2).
  const auto ramp = decipher_reader(
      "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8gISIjJCUmJygpKissLS4vMDEyMzQ1Njc4OTo7PD0+"
      "PwAAAAAAAAAAAAAAAAAAAAA=");
  REQUIRE(ramp.has_value());
  CHECK(to_hex(*ramp) == "302609e7c92fe5eeaff792cfc84c68de");

  const auto sevens = decipher_reader(
      "BwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBwcHBw"
      "AAAAAAAAAAAAAAAAAAAAA=");
  REQUIRE(sevens.has_value());
  CHECK(to_hex(*sevens) == "aed4faa3bfb517c26eca2a9dcacac57b");

  const auto salt = decipher_reader(
      "aGVudGFpbmV4dXMuY29tAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
      "AAAAAAAAAAAAAAAAAAAAA=");
  REQUIRE(salt.has_value());
  CHECK(to_hex(*salt) == "b993aad7010b844d8aaca9cd7809cf23");
}

TEST_CASE("decipher_reader_refusals") {
  CHECK_FALSE(decipher_reader("").has_value());
  CHECK_FALSE(decipher_reader("not base64!").has_value());
  const std::vector<std::uint8_t> key_only(64, 1);
  CHECK_FALSE(decipher_reader(crypto::base64_encode(key_only.data(), key_only.size()))
                  .has_value());
}

TEST_CASE("parse_listing_fixture_rows") {
  const auto p = parse_listing(read_fixture("hentainexus/search_sister.html"));
  REQUIRE(p.has_value());
  REQUIRE(p->rows.size() == 30);
  CHECK(p->has_next);
  CHECK(p->rows[0].id == "21939");
  CHECK(p->rows[0].title == "Sex Friend Sisters Are a Package Deal: All the Way to the End");
  CHECK(p->rows[0].cover_filename.rfind("v2/78da1d8ecb6a", 0) == 0);
  CHECK(p->rows[0].cover_filename.size() > 300);
  CHECK(p->rows[0].cover_filename.find("/001.png.thumb.jpg") ==
        p->rows[0].cover_filename.size() - std::string("/001.png.thumb.jpg").size());
  CHECK(p->rows[1].id == "21847");
  CHECK(p->rows[1].title == "My Girlfriend\xE2\x80\x99s Loser Sister Is Irresistible");
  CHECK(p->rows[29].id == "20350");
  for (const MdManga& m : p->rows) {
    CAPTURE(m.id);
    CHECK(id_shaped(m.id));
    CHECK_FALSE(m.title.empty());
    CHECK_FALSE(m.cover_filename.empty());
    CHECK_FALSE(m.al_id.has_value());
  }

  const auto last = parse_listing(read_fixture("hentainexus/search_sister_last.html"));
  REQUIRE(last.has_value());
  REQUIRE(last->rows.size() == 4);
  CHECK_FALSE(last->has_next);
  CHECK(last->rows[0].id == "453");
  CHECK(last->rows[1].title == "Big Sister \xC3\x97 Lover \xC3\x97 Little Sister");

  const auto none = parse_listing(read_fixture("hentainexus/search_none.html"));
  REQUIRE(none.has_value());
  CHECK(none->rows.empty());
  CHECK_FALSE(none->has_next);
}

TEST_CASE("parse_listing_synthetic_rules") {
  const std::string html =
      "<a href=\"/view/random\">Random</a>"
      "<a href=\"/view/7\"><header class=\"card-header\" title=\"Tom &amp; Jerry&#039;s\">"
      "<img src=\"" + kImg + "001.png.thumb.jpg\"></a>"
      "<a href=\"/view/7\"><header title=\"Again\"></a>"
      "<a href=\"/view/8\"><header class=\"card-header\" title=\"Foreign thumb\">"
      "<img src=\"https://cdn.example/x.jpg\"></a>"
      "<a href=\"/view/9\"><header class=\"card-header\" title=\"  \"></a>"
      "<a href=\"/view/1x\"><header title=\"Bad id\"></a>"
      "<a class=\"pagination-next\" style=\"visibility: hidden\">Next</a>";
  const auto p = parse_listing(html);
  REQUIRE(p.has_value());
  REQUIRE(p->rows.size() == 2);
  CHECK(p->rows[0].id == "7");
  CHECK(p->rows[0].title == "Tom & Jerry's");
  CHECK(p->rows[0].cover_filename == "v2/abc123/001.png.thumb.jpg");
  CHECK(p->rows[1].id == "8");
  CHECK(p->rows[1].cover_filename.empty());
  CHECK_FALSE(p->has_next);
}

TEST_CASE("parse_view_fixture") {
  const auto v = parse_view(read_fixture("hentainexus/view_22563.html"));
  REQUIRE(v.has_value());
  CHECK(v->title == "Urei's Moment in the Sun");
  CHECK(v->pages == 59);
  CHECK(v->description.rfind("Urei is a gloomy femboy", 0) == 0);
  CHECK(v->description.find('<') == std::string::npos);
  CHECK(v->description.find('\t') == std::string::npos);
  CHECK(v->thumb.rfind("v2/78da1d8e4d6e", 0) == 0);
  CHECK(v->thumb.size() == 419);
}

TEST_CASE("parse_view_synthetic_rules") {
  CHECK_FALSE(parse_view("<html>no title here</html>").has_value());
  const auto bare = parse_view("<h1 class=\"title\">A &amp; B</h1>");
  REQUIRE(bare.has_value());
  CHECK(bare->title == "A & B");
  CHECK(bare->pages == 0);
  CHECK(bare->description.empty());
  CHECK(bare->thumb.empty());

  const auto rich = parse_view(
      "<h1 class=\"title\">T</h1><td class=\"viewcolumn\">Pages</td>\n<td>\n 12 </td>"
      "<td class=\"viewcolumn\">Description</td><td>line one<br />\n\tline &quot;two&quot;</td>");
  REQUIRE(rich.has_value());
  CHECK(rich->pages == 12);
  CHECK(rich->description == "line one line \"two\"");
}

TEST_CASE("parse_reader_fixture") {
  const auto set =
      parse_reader(read_fixture("hentainexus/read_22563.html"), "https://hentainexus.com/");
  REQUIRE(set.has_value());
  REQUIRE(set->units.size() == 59);
  for (std::size_t i = 0; i < set->units.size(); ++i) {
    CAPTURE(i);
    const PageUnit& u = set->units[i];
    char hint[16];
    std::snprintf(hint, sizeof(hint), "%03zu.webp", i + 1);
    CHECK(u.name_hint == hint);
    CHECK(u.url.rfind(std::string(kHnImageHost) + "/v2/", 0) == 0);
    CHECK(u.referer == "https://hentainexus.com/");
  }
  CHECK(set->units[0].url.rfind("https://images.hentainexus.com/v2/78da1d8e396e", 0) == 0);
}

TEST_CASE("parse_reader_synthetic_rules") {
  const auto mixed = parse_reader(
      reader_page(R"([{"type":"image","image_fallback":")" + kImg +
                  R"(001.webp"},{"type":"ad","image_fallback":"https://ads.example/x.jpg"},)"
                  R"({"type":"image","image_avif":"x","image_fallback":")" + kImg +
                  R"(002.webp"}])"),
      "r");
  REQUIRE(mixed.has_value());
  REQUIRE(mixed->units.size() == 2);
  CHECK(mixed->units[0].url == kImg + "001.webp");
  CHECK(mixed->units[1].name_hint == "002.webp");
  CHECK(mixed->units[1].referer == "r");

  // Uploader filenames, encoded: the URL keeps them, the hint is positional.
  const std::string named = kImg + "%5BCircle%5D+Title+-+p001+%5Bx3200%5D.webp";
  const auto encoded = parse_reader(
      reader_page(R"([{"type":"image","image_fallback":")" + named +
                  R"("},{"type":"image","image_fallback":")" + kImg + R"(p002.JPG"}])"),
      "r");
  REQUIRE(encoded.has_value());
  REQUIRE(encoded->units.size() == 2);
  CHECK(encoded->units[0].url == named);
  CHECK(encoded->units[0].name_hint == "001.webp");
  CHECK(encoded->units[1].name_hint == "002.JPG");

  for (const char* tail : {"noext", "x.", "x.webp%2F", "x.toolongext"}) {
    CAPTURE(tail);
    CHECK_FALSE(parse_reader(reader_page(R"([{"type":"image","image_fallback":")" + kImg +
                                         tail + R"("}])"),
                             "r")
                    .has_value());
  }

  // One bad image row fails the whole chapter.
  CHECK_FALSE(parse_reader(reader_page(R"([{"type":"image","image_fallback":")" + kImg +
                                       R"(001.webp"},{"type":"image","image_fallback":)"
                                       R"("https://evil.example/002.webp"}])"),
                           "r")
                  .has_value());
  CHECK_FALSE(parse_reader(reader_page(R"([{"type":"image"}])"), "r").has_value());
  CHECK_FALSE(parse_reader(reader_page(R"([])"), "r").has_value());
  CHECK_FALSE(parse_reader(reader_page(R"([{"type":"ad"}])"), "r").has_value());
  CHECK_FALSE(parse_reader(reader_page(R"({"pages":[]})"), "r").has_value());
  CHECK_FALSE(parse_reader(reader_page("not json"), "r").has_value());
  CHECK_FALSE(parse_reader("<html>no reader</html>", "r").has_value());
  CHECK_FALSE(parse_reader("initReader(\"!!!\")", "r").has_value());
}

TEST_CASE("gallery_id_query_forms") {
  CHECK(gallery_id_query("22563") == "22563");
  CHECK(gallery_id_query("  #22563 ") == "22563");
  CHECK(gallery_id_query("https://hentainexus.com/view/22563") == "22563");
  CHECK(gallery_id_query("http://www.hentainexus.com/read/22563/001") == "22563");
  CHECK(gallery_id_query("hentainexus.com/view/22563?x=1") == "22563");
  CHECK(gallery_id_query("sister").empty());
  CHECK(gallery_id_query("#").empty());
  CHECK(gallery_id_query("https://nhentai.net/g/177013/").empty());
  CHECK(gallery_id_query("https://hentainexus.com/view/random").empty());
}

TEST_CASE("gallery_chapter_and_gallery_manga") {
  HnView v;
  v.title = "T";
  v.pages = 59;
  v.description = "D";
  v.thumb = "v2/x/001.png.thumb.jpg";
  const MdChapter c = gallery_chapter("22563", v);
  CHECK(c.id == "22563");
  CHECK(c.chapter.empty());
  CHECK(c.title == "Oneshot");
  CHECK(c.pages == 59);
  CHECK(c.lang == "en");
  const MdManga m = gallery_manga("22563", v);
  CHECK(m.id == "22563");
  CHECK(m.title == "T");
  CHECK(m.description == "D");
  CHECK(m.cover_filename == "v2/x/001.png.thumb.jpg");
}

TEST_CASE("hentainexus_attrs_and_the_nsfw_gate") {
  auto hx = HentaiNexus::create();
  REQUIRE(hx.has_value());
  CHECK(hx->key() == "hn");
  CHECK(hx->name() == "HentaiNexus");
  CHECK(hx->nsfw());
  CHECK(scoped_id(*hx, "22563") == "hn:22563");
  REQUIRE(hx->feeds().size() == 1);
  CHECK(hx->feeds().front() == FeedKind::Newest);

  const std::vector<const MangaSource*> reg = {&hx.value()};
  CHECK(pick_source(reg, "hn", /*allow_nsfw=*/false) == nullptr);
  CHECK(eligible_sources(reg, false).empty());
  CHECK(pick_source(reg, "hn", /*allow_nsfw=*/true) == &hx.value());
  CHECK(eligible_sources(reg, true).size() == 1);
}

TEST_CASE("hentainexus_cover_and_id_revets_stay_offline") {
  auto hx = HentaiNexus::create();
  REQUIRE(hx.has_value());
  MdManga m;
  m.cover_filename = "v2/x/001.png.thumb.jpg";
  CHECK(hx->cover_thumb_url(m) == "https://images.hentainexus.com/v2/x/001.png.thumb.jpg");
  m.cover_filename = "../x.jpg";
  CHECK(hx->cover_thumb_url(m).empty());
  m.cover_filename.clear();
  CHECK(hx->cover_thumb_url(m).empty());

  const auto ch = hx->chapters("../secrets", "en");
  REQUIRE_FALSE(ch.has_value());
  CHECK(ch.error().kind == ProviderError::Kind::Decode);
  const auto pg = hx->pages("22563x", false);
  REQUIRE_FALSE(pg.has_value());
  CHECK(pg.error().kind == ProviderError::Kind::Decode);
}

namespace {

std::string http_reply(const char* status, const std::string& body) {
  return std::string("HTTP/1.1 ") + status + "\r\nContent-Length: " +
         std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

struct RouteServer {
  int listen_fd = -1;
  std::uint16_t port = 0;
  std::thread thread;
  std::shared_ptr<std::vector<std::string>> seen =
      std::make_shared<std::vector<std::string>>();
  std::shared_ptr<std::mutex> seen_mu = std::make_shared<std::mutex>();
  std::atomic<bool> stop{false};

  explicit RouteServer(std::vector<std::pair<std::string, std::string>> routes) {
    listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    int one = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    port = ntohs(addr.sin_port);
    REQUIRE(::listen(listen_fd, 16) == 0);

    thread = std::thread([this, routes = std::move(routes)]() {
      while (!stop.load()) {
        const int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) return;
        char buf[16384];
        const ssize_t n = ::read(cfd, buf, sizeof(buf));
        std::string path;
        if (n > 0) {
          const std::string head(buf, static_cast<std::size_t>(n));
          const auto s = head.find(' ');
          if (s != std::string::npos) {
            const auto e = head.find(' ', s + 1);
            if (e != std::string::npos) path = head.substr(s + 1, e - s - 1);
          }
        }
        std::string reply = http_reply("404 Not Found", "<html>404</html>");
        for (const auto& r : routes) {
          if (r.first == path) {
            reply = r.second;
            break;
          }
        }
        {
          std::lock_guard<std::mutex> lk(*seen_mu);
          seen->push_back(path);
        }
        ::write(cfd, reply.data(), reply.size());
        ::close(cfd);
      }
    });
  }

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
  bool saw(const std::string& path) const {
    std::lock_guard<std::mutex> lk(*seen_mu);
    return std::find(seen->begin(), seen->end(), path) != seen->end();
  }

  ~RouteServer() {
    stop.store(true);
    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (cfd >= 0) {
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      a.sin_port = htons(port);
      ::connect(cfd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
      ::close(cfd);
    }
    if (thread.joinable()) thread.join();
    if (listen_fd >= 0) ::close(listen_fd);
  }
};

std::vector<std::pair<std::string, std::string>> fixture_routes() {
  const std::string listing = read_fixture("hentainexus/search_sister.html");
  return {
      {"/view/22563", http_reply("200 OK", read_fixture("hentainexus/view_22563.html"))},
      {"/read/22563", http_reply("200 OK", read_fixture("hentainexus/read_22563.html"))},
      {"/?q=sister", http_reply("200 OK", listing)},
      {"/?q=1984", http_reply("200 OK", listing)},
      {"/", http_reply("200 OK", listing)},
      {"/page/11", http_reply("200 OK", read_fixture("hentainexus/search_sister_last.html"))},
      {"/view/5", http_reply("500 Internal Server Error", "")},
  };
}

}  // namespace

TEST_CASE("transport_search_chapters_pages_feed_over_loopback") {
  RouteServer srv(fixture_routes());
  auto hx = HentaiNexus::with_host(srv.url());
  REQUIRE(hx.has_value());

  const auto rows = hx->search("sister");
  REQUIRE(rows.has_value());
  CHECK(rows->size() == 30);

  const auto ch = hx->chapters("22563", "ja");
  REQUIRE(ch.has_value());
  REQUIRE(ch->size() == 1);
  CHECK(ch->front().pages == 59);
  CHECK(ch->front().lang == "en");

  const auto pg = hx->pages("22563", true);
  REQUIRE(pg.has_value());
  CHECK(pg->units.size() == 59);
  CHECK(pg->units.front().referer == srv.url() + "/");

  const auto first = hx->feed(FeedKind::Newest, 1, "en");
  REQUIRE(first.has_value());
  CHECK(first->rows.size() == 30);
  CHECK(first->has_next);
  const auto last = hx->feed(FeedKind::Newest, 11, "en");
  REQUIRE(last.has_value());
  CHECK(last->rows.size() == 4);
  CHECK_FALSE(last->has_next);
  CHECK(srv.saw("/"));
  CHECK(srv.saw("/page/11"));

  const auto popular = hx->feed(FeedKind::Popular, 1, "en");
  REQUIRE_FALSE(popular.has_value());
  CHECK(popular.error().kind == ProviderError::Kind::Unsupported);
}

TEST_CASE("search_by_number_fetches_the_gallery_page") {
  RouteServer srv(fixture_routes());
  auto hx = HentaiNexus::with_host(srv.url());
  REQUIRE(hx.has_value());

  for (const char* q : {"22563", "#22563", "https://hentainexus.com/view/22563"}) {
    CAPTURE(q);
    const auto r = hx->search(q);
    REQUIRE(r.has_value());
    REQUIRE(r->size() == 1);
    CHECK(r->front().id == "22563");
    CHECK(r->front().title == "Urei's Moment in the Sun");
    CHECK_FALSE(r->front().cover_filename.empty());
  }
  CHECK_FALSE(srv.saw("/?q=22563"));
}

TEST_CASE("search_by_number_that_is_no_gallery") {
  RouteServer srv(fixture_routes());
  auto hx = HentaiNexus::with_host(srv.url());
  REQUIRE(hx.has_value());

  const auto word = hx->search("1984");
  REQUIRE(word.has_value());
  CHECK(word->size() == 30);
  CHECK(srv.saw("/view/1984"));
  CHECK(srv.saw("/?q=1984"));

  for (const char* q : {"https://hentainexus.com/view/999", "#999"}) {
    CAPTURE(q);
    const auto r = hx->search(q);
    REQUIRE(r.has_value());
    CHECK(r->empty());
  }
  CHECK_FALSE(srv.saw("/?q=%23999"));

  const auto down = hx->search("5");
  REQUIRE_FALSE(down.has_value());
  CHECK(down.error().kind == ProviderError::Kind::Server);
  CHECK_FALSE(srv.saw("/?q=5"));
}
