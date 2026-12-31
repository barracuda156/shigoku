// app_tests.cpp — P7 pure-helper tests: pane_split, classify_tier, the
// PlayError/ProviderError -> toast mapping, and idle_help's new Detail arm.
// The end-to-end wiring (search worker -> episode grid -> play) is covered by
// pty_walk_tests.cpp; this file is the offline, no-worker unit layer (§8
// pure-function bias).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "../src/auth.hpp"
#include "../src/provider.hpp"
#include "../src/store.hpp"
#include "../src/tui/app.hpp"
#include "../src/tui/character_page.hpp"
#include "../src/tui/prewarm.hpp"
#include "../src/tui/resolve_transport.hpp"
#include "../src/tui/views.hpp"
#include "fixture_provider.hpp"

using namespace shigoku;
using namespace shigoku::tui;

namespace {
// app.cpp's now_epoch_secs() is anonymous-namespace, not test-visible; the
// schedule-notice tests below (P37 slice 3) need their own "now" stamp for
// next_airing_at fixtures.
std::int64_t test_now_secs() { return static_cast<std::int64_t>(::time(nullptr)); }
}  // namespace

// --- pane_split (DESIGN §3.2) -----------------------------------------------

TEST_CASE("pane_split: formula matches the DESIGN §3.2 table") {
  const auto s100 = pane_split(100);
  CHECK(s100.list_w == 38);           // max(30, 100*38/100)
  CHECK(s100.detail_x == 2 + 38 + 2);  // 42
  CHECK(s100.detail_w == 100 - 42 - 1);

  // list_w floors at 30 for narrow widths.
  const auto s60 = pane_split(60);
  CHECK(s60.list_w == 30);  // max(30, 60*38/100=22) -> 30
}

// --- classify_tier (A8 degenerate walk) -------------------------------------

namespace {
class TierProbeProvider final : public StreamProvider {
 public:
  bool key_present = true;
  std::string_view name() const override { return "probe"; }
  std::string_view display_name() const override { return "Probe"; }
  std::optional<std::string> canonical_key(const Enrichment&) const override {
    return key_present ? std::optional<std::string>("1") : std::nullopt;
  }
  Result<std::vector<SearchHit>, ProviderError> search(std::string_view,
                                                        const SearchOptions&) const override {
    return std::vector<SearchHit>{};
  }
  Result<std::vector<std::string>, ProviderError> episodes(
      std::string_view, Translation, std::optional<std::uint32_t>) const override {
    return std::vector<std::string>{};
  }
  Result<StreamLink, ProviderError> resolve(std::string_view, std::string_view, Translation,
                                            Quality) const override {
    return StreamLink{};
  }
  Result<CoverRequest, ProviderError> cover_request(std::string_view) const override {
    return err(ProviderError::unsupported());
  }
};
}  // namespace

TEST_CASE("classify_tier: mal_id-shaped canonical_key -> AKey, else CSearch") {
  TierProbeProvider p;
  Enrichment show;

  p.key_present = true;
  CHECK(detail::classify_tier(show, p) == Tier::AKey);

  p.key_present = false;
  CHECK(detail::classify_tier(show, p) == Tier::CSearch);
}

// --- provider_error_toast / play_error_toast (DESIGN §4.10) ----------------

TEST_CASE("provider_error_toast: splices display_name into the DESIGN copy") {
  {
    auto [kind, copy] = detail::provider_error_toast(ProviderError::forbidden(403), "Senshi");
    CHECK(kind == ToastKind::Error);
    CHECK(copy == "Senshi blocked us");
  }
  {
    auto [kind, copy] = detail::provider_error_toast(ProviderError::server(503), "Senshi");
    CHECK(copy == "Senshi is down");
  }
  {
    auto [kind, copy] = detail::provider_error_toast(ProviderError::network(), "Senshi");
    CHECK(copy == "network unreachable");  // no provider splice for Network.
  }
  {
    auto [kind, copy] = detail::provider_error_toast(ProviderError::decode("bad json"), "Senshi");
    CHECK(copy == "couldn't load episodes");
  }
}

TEST_CASE("play_error_toast: MpvNotFound is its own kind, not a Spawn sniff (P22, debt #5)") {
  {
    auto [kind, copy] =
        detail::play_error_toast(PlayError::mpv_not_found("mpv: No such file or directory"), "Senshi");
    CHECK(kind == ToastKind::Error);
    CHECK(copy == "mpv not found \xC2\xB7 install mpv");
  }
  {
    auto [kind, copy] = detail::play_error_toast(PlayError::spawn("mpv: permission denied"), "Senshi");
    CHECK(copy == "mpv exited with error");
  }
  {
    auto [kind, copy] = detail::play_error_toast(PlayError::open_failed(3), "Senshi");
    CHECK(copy == "stream didn't open \xC2\xB7 try again");
  }
}

// --- idle_help: the Detail zoom arm exists (A2 fence coverage) -------------

TEST_CASE("idle_help: Detail zoom copy matches DESIGN §7.5") {
  const std::string help = detail::idle_help(View::Detail, Pane::List);
  CHECK(help.starts_with("space/esc back"));  // the line outruns 80 columns.
  // The §9 zoom-only keys are advertised (an unnamed key may as well not
  // exist — the P36 `c` section went unnoticed on hardware).
  CHECK(help.find("c cast") != std::string::npos);
  CHECK(help.find("d download") != std::string::npos);
  // F7: hjkl navigates the grid since P33 — the copy must not say "scroll".
  CHECK(help.find("hjkl grid") != std::string::npos);
  CHECK(detail::idle_help(View::Browse, Pane::Detail).find("hjkl grid") !=
        std::string::npos);
  // F8: Discover's add-to-watchlist is advertised like Browse's.
  CHECK(detail::idle_help(View::Discover, Pane::List).find("P plan") !=
        std::string::npos);
}

// P33: the two-pane Detail-pane hint no longer claims h backs out (h now
// steps the grid cursor there) — esc carries "back" instead.
TEST_CASE("idle_help: Browse/History detail-pane hint says esc back, not h back") {
  const std::string browse = detail::idle_help(View::Browse, Pane::Detail);
  CHECK(browse.find("esc back") != std::string::npos);
  CHECK(browse.find("h back") == std::string::npos);
  const std::string history = detail::idle_help(View::History, Pane::Detail);
  CHECK(history.find("esc back") != std::string::npos);
  CHECK(history.find("h back") == std::string::npos);
}

// --- provider_caption (P15, 05 §15) ----------------------------------------

TEST_CASE("provider_caption: serving leads, markers + pin follow") {
  EpisodeState es;
  CHECK(detail::provider_caption(es).empty());  // nothing serving yet.

  es.serving = "alpha";
  es.pinned = "beta";
  es.avail = {{"alpha", AvailMark::Bound}, {"beta", AvailMark::Absent},
              {"gamma", AvailMark::Unchecked}};
  const std::string cap = detail::provider_caption(es);
  // Serving provider leads.
  CHECK(cap.rfind("\xE2\x96\xB8 alpha", 0) == 0);  // "▸ alpha" at the start.
  // Other providers appear with their markers; alpha (serving) is not repeated.
  CHECK(cap.find("beta[-]") != std::string::npos);   // absent → [-].
  CHECK(cap.find("gamma[?]") != std::string::npos);  // unchecked → [?].
  CHECK(cap.find("\xC2\xB7 alpha") == std::string::npos);  // serving not re-listed.
  // The pinned provider (beta) carries the pin glyph.
  CHECK(cap.find("beta[-]\xF0\x9F\x93\x8C") != std::string::npos);
}

// --- HistoryState (P16, 05 §2, ROD-439 chunk 5a) ----------------------------

namespace {

Show history_show(std::int64_t aid, std::string_view title, ListStatus status,
                  std::uint32_t progress) {
  Show s;
  s.enrichment.anilist_id = aid;
  s.enrichment.title_romaji = std::string(title);
  s.enrichment.title_english = std::string(title) + " EN";
  s.enrichment.total_episodes = 12;
  s.list_status = status;
  s.progress = progress;
  s.library_added_at = 100;
  return s;
}

HistoryState history_state(std::vector<Show> rows) {
  HistoryState s;
  s.resume.assign(rows.size(), std::nullopt);
  s.rows = std::move(rows);
  s.rebuild(std::nullopt);
  return s;
}

std::vector<std::int64_t> nav_ids(const HistoryState& s) {
  std::vector<std::int64_t> out;
  out.reserve(s.order.size());
  for (std::size_t ix : s.order) out.push_back(s.rows[ix].enrichment.anilist_id);
  return out;
}

}  // namespace

TEST_CASE("history: order walks groups, not store order") {
  // Store order interleaves statuses; nav order must group them
  // watching -> planning -> paused -> completed -> dropped (05 §2).
  HistoryState s = history_state({
      history_show(1, "A", ListStatus::Completed, 12),
      history_show(2, "B", ListStatus::Watching, 3),
      history_show(3, "C", ListStatus::Dropped, 1),
      history_show(4, "D", ListStatus::Watching, 5),
      history_show(5, "E", ListStatus::Planning, 0),
  });
  CHECK(nav_ids(s) == std::vector<std::int64_t>{2, 4, 5, 1, 3});
}

TEST_CASE("history: status filter narrows to one group and cycles back to all") {
  HistoryState s = history_state({
      history_show(1, "A", ListStatus::Completed, 12),
      history_show(2, "B", ListStatus::Watching, 3),
      history_show(3, "C", ListStatus::Dropped, 1),
      history_show(4, "D", ListStatus::Watching, 5),
      history_show(5, "E", ListStatus::Planning, 0),
  });
  s.cycle_status_filter(1);
  CHECK(s.status_filter == ListStatus::Watching);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{2, 4});
  s.cycle_status_filter(1);
  CHECK(s.status_filter == ListStatus::Planning);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{5});
  s.cycle_status_filter(-1);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{2, 4});
  s.cycle_status_filter(-1);
  CHECK(!s.status_filter.has_value());
  CHECK(nav_ids(s).size() == 5);
  // Five groups forward, then the behind stop, and the seventh step is
  // "all" again.
  for (int i = 0; i < 6; ++i) s.cycle_status_filter(1);
  CHECK(s.behind_filter);
  CHECK(!s.status_filter.has_value());
  CHECK(nav_ids(s).empty());  // no airing stamps: nobody is behind.
  s.cycle_status_filter(1);
  CHECK(!s.behind_filter);
  CHECK(!s.status_filter.has_value());
  // Backwards from "all" lands on behind, then the last group.
  s.cycle_status_filter(-1);
  CHECK(s.behind_filter);
  s.cycle_status_filter(-1);
  CHECK(!s.behind_filter);
  CHECK(s.status_filter == ListStatus::Dropped);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{3});
  // The text filter ANDs with the status one; clearing the status keeps it.
  s.cycle_status_filter(1);  // behind
  s.cycle_status_filter(1);  // all
  s.cycle_status_filter(1);  // Watching
  s.filter = "d";
  s.on_filter_edited();
  CHECK(nav_ids(s) == std::vector<std::int64_t>{4});
  s.clear_status_filter();
  CHECK(!s.status_filter.has_value());
  CHECK(nav_ids(s) == std::vector<std::int64_t>{4});
}

TEST_CASE("history: the behind stop keeps Watching rows with aired episodes unwatched") {
  const std::int64_t now = 1700000000;
  auto stamped = [&](std::int64_t aid, const char* title, ListStatus status,
                     std::uint32_t progress) {
    Show s = history_show(aid, title, status, progress);
    s.enrichment.status = "RELEASING";
    s.enrichment.next_airing_at = now + 3600;
    s.enrichment.next_airing_episode = 8;  // seven aired.
    return s;
  };
  Show unstamped = history_show(4, "D", ListStatus::Watching, 1);  // nothing to go on.
  unstamped.enrichment.status = "RELEASING";
  HistoryState s = history_state({
      stamped(1, "A", ListStatus::Watching, 5),  // two behind.
      stamped(2, "B", ListStatus::Watching, 7),  // caught up.
      stamped(3, "C", ListStatus::Planning, 0),  // aired, but not Watching.
      unstamped,
  });
  s.now_secs = now;
  for (int i = 0; i < 6; ++i) s.cycle_status_filter(1);
  REQUIRE(s.behind_filter);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1});
  // Once the stamped episode's time passes, B is one behind too.
  s.now_secs = now + 3600;
  s.cycle_status_filter(-1);
  s.cycle_status_filter(1);
  REQUIRE(s.behind_filter);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1, 2});
  // F clears both stops.
  s.clear_status_filter();
  CHECK(!s.behind_filter);
  CHECK(nav_ids(s).size() == 4);
  // The count the tag and the bar show.
  CHECK(episodes_behind(s.rows[0], now) == 2u);
  CHECK(episodes_behind(s.rows[1], now + 3600) == 1u);
}

TEST_CASE("tried_caption: every probed source with its mark, empty when nothing was tried") {
  EpisodeState es;
  CHECK(detail::tried_caption(es).empty());
  es.avail = {{"alpha", AvailMark::Bound}, {"beta", AvailMark::Absent},
              {"gamma", AvailMark::Unchecked}};
  const std::string cap = detail::tried_caption(es);
  CHECK(cap.rfind("tried: ", 0) == 0);
  CHECK(cap.find("alpha[+]") != std::string::npos);
  CHECK(cap.find("beta[-]") != std::string::npos);
  CHECK(cap.find("gamma[?]") != std::string::npos);
}

TEST_CASE("history: cursor follows identity across reorder and clamps") {
  HistoryState s = history_state({
      history_show(1, "A", ListStatus::Watching, 1),
      history_show(2, "B", ListStatus::Watching, 2),
      history_show(3, "C", ListStatus::Watching, 3),
  });
  s.cursor = 1;  // B
  // B completes: it moves to the completed group's slot; cursor follows.
  s.rows[1].list_status = ListStatus::Completed;
  s.rebuild(s.rows[1].enrichment.anilist_id);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1, 3, 2});
  CHECK(s.cursor == 2);

  // B vanishes entirely: clamp to the last valid ordinal.
  const std::int64_t gone = s.rows[1].enrichment.anilist_id;
  s.rows.erase(s.rows.begin() + 1);
  s.resume.erase(s.resume.begin() + 1);
  s.rebuild(gone);
  CHECK(s.cursor == 1);

  // Out-of-range cursor clamps too.
  s.cursor = 99;
  s.rebuild(std::nullopt);
  CHECK(s.cursor == 1);
}

TEST_CASE("history: filter matches any title form, esc resets") {
  HistoryState s = history_state({
      history_show(1, "Sousou no Frieren", ListStatus::Watching, 1),
      history_show(2, "Vinland Saga", ListStatus::Watching, 1),
  });
  s.filter = "frieren en";  // matches the " EN" english suffix.
  s.on_filter_edited();
  CHECK(s.count() == 1);
  s.filter = "VINLAND";
  s.on_filter_edited();
  CHECK(nav_ids(s) == std::vector<std::int64_t>{2});  // case-insensitive.
  s.on_filter_cleared();
  CHECK(s.filter.empty());
  CHECK(s.count() == 2);
  CHECK(s.cursor == 0);
}

TEST_CASE("history: filtered anchor falls to clamp when excluded") {
  HistoryState s = history_state({
      history_show(1, "Alpha", ListStatus::Watching, 1),
      history_show(2, "Beta", ListStatus::Watching, 1),
  });
  s.cursor = 1;  // Beta
  s.filter = "alpha";
  s.on_filter_edited();
  CHECK(s.count() == 1);
  CHECK(s.cursor == 0);
}

TEST_CASE("history: geometry counts headers, rules, and blanks") {
  HistoryState s = history_state({
      history_show(1, "A", ListStatus::Watching, 1),
      history_show(2, "B", ListStatus::Watching, 2),
      history_show(3, "C", ListStatus::Completed, 12),
  });
  const std::vector<HistoryLine> lines = s.layout();
  using K = HistoryLine::Kind;
  REQUIRE(lines.size() == 11);
  CHECK(lines[0].kind == K::Header);
  CHECK(lines[0].status == ListStatus::Watching);
  CHECK(lines[0].count == 2);
  CHECK(lines[1].kind == K::Rule);
  CHECK(lines[2] == HistoryLine{K::Title, {}, 0, 0});
  CHECK(lines[3] == HistoryLine{K::Bar, {}, 0, 0});
  CHECK(lines[4] == HistoryLine{K::Title, {}, 0, 1});
  CHECK(lines[5] == HistoryLine{K::Bar, {}, 0, 1});
  CHECK(lines[6].kind == K::Blank);
  CHECK(lines[7].kind == K::Header);
  CHECK(lines[7].status == ListStatus::Completed);
  CHECK(lines[7].count == 1);
  CHECK(lines[8].kind == K::Rule);
  CHECK(lines[9] == HistoryLine{K::Title, {}, 0, 2});
  CHECK(lines[10] == HistoryLine{K::Bar, {}, 0, 2});
}

TEST_CASE("history: scroll keeps the cursor and its header visible") {
  std::vector<Show> rows;
  for (std::int64_t i = 1; i <= 10; ++i) {
    rows.push_back(history_show(i, "S" + std::to_string(i), ListStatus::Watching, 1));
  }
  HistoryState s = history_state(std::move(rows));
  s.nav(9, 8);
  const std::vector<HistoryLine> lines = s.layout();
  auto it = std::find_if(lines.begin(), lines.end(), [&](const HistoryLine& li) {
    return li.kind == HistoryLine::Kind::Title && li.ord == s.cursor;
  });
  REQUIRE(it != lines.end());
  const std::size_t title_ix = static_cast<std::size_t>(it - lines.begin());
  CHECK(title_ix + 2 <= s.scroll + 8);
  s.jump(true, 8);
  CHECK(s.scroll == 0);
}

TEST_CASE("history: select_aid moves the cursor by identity") {
  HistoryState s = history_state({
      history_show(1, "A", ListStatus::Watching, 1),
      history_show(2, "B", ListStatus::Watching, 1),
  });
  CHECK(s.select_aid(2, 8));
  CHECK(s.cursor == 1);
  CHECK_FALSE(s.select_aid(999, 8));  // not in nav order: false, cursor untouched.
  CHECK(s.cursor == 1);
}

TEST_CASE("history: Recent puts the latest activity first, the rest by title then id") {
  Show played = history_show(1, "Charlie", ListStatus::Watching, 1);
  played.last_watched_at = 100;
  Show plain_a = history_show(2, "alpha", ListStatus::Watching, 1);
  Show edited = history_show(3, "Bravo", ListStatus::Watching, 1);
  edited.list_updated_at = 300;
  Show both = history_show(4, "Delta", ListStatus::Watching, 1);
  both.last_watched_at = 200;
  both.list_updated_at = 50;
  Show plain_b = history_show(5, "alpha", ListStatus::Watching, 1);
  Show tied = history_show(6, "Echo", ListStatus::Watching, 1);
  tied.last_watched_at = 300;
  Show plain_c = history_show(7, "Beta", ListStatus::Watching, 1);
  Show done = history_show(8, "Aardvark", ListStatus::Completed, 12);
  done.last_watched_at = 900;
  HistoryState s = history_state({plain_c, played, plain_b, edited, done, both, plain_a, tied});
  REQUIRE(s.sort == HistorySort::Recent);
  // Activity newest first (a tie by title), then the rows with none by
  // case-folded title, equal titles by id; the groups keep their order.
  CHECK(nav_ids(s) == std::vector<std::int64_t>{3, 6, 4, 1, 2, 5, 7, 8});
  // `rows` stays in store order: the resume target is still the first row.
  CHECK(s.rows.front().enrichment.anilist_id == 7);
  CHECK_FALSE(s.first_played().has_value());
  s.rows.front().last_watched_at = 50;
  CHECK(s.first_played() == std::optional<std::int64_t>(7));
}

TEST_CASE("history: Title order follows the displayed title in each title language") {
  Show zeta = history_show(1, "Zeta", ListStatus::Watching, 0);
  zeta.enrichment.title_english = "Apple";
  zeta.enrichment.title_native = "Kappa";
  zeta.last_watched_at = 10;
  Show mu = history_show(2, "Mu", ListStatus::Watching, 0);
  mu.enrichment.title_english = "banana";
  mu.enrichment.title_native = "Iota";
  Show mango = history_show(3, "Mango", ListStatus::Watching, 0);
  mango.enrichment.title_english = std::nullopt;  // falls back to romaji.
  mango.last_watched_at = 30;
  Show same_hi = history_show(9, "Mu", ListStatus::Watching, 0);
  same_hi.enrichment.title_english = "banana";
  same_hi.enrichment.title_native = "Iota";
  Show planned = history_show(4, "Aaa", ListStatus::Planning, 0);
  HistoryState s = history_state({zeta, same_hi, planned, mu, mango});

  s.set_sort(HistorySort::Title);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{3, 2, 9, 1, 4});
  s.title_language = TitleLanguage::English;
  s.rebuild(std::nullopt);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1, 2, 9, 3, 4});
  s.title_language = TitleLanguage::Native;
  s.rebuild(std::nullopt);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{2, 9, 1, 3, 4});
  // Back to Recent: activity first, no matter the language.
  s.set_sort(HistorySort::Recent);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{3, 1, 2, 9, 4});
}

TEST_CASE("history: set_sort keeps the cursor on its show and the filters in force") {
  Show a = history_show(1, "Delta", ListStatus::Watching, 1);
  a.last_watched_at = 400;
  Show b = history_show(2, "Charlie", ListStatus::Watching, 1);
  b.last_watched_at = 300;
  Show c = history_show(3, "Bravo", ListStatus::Watching, 1);
  c.last_watched_at = 200;
  Show d = history_show(4, "Alpha", ListStatus::Completed, 12);
  HistoryState s = history_state({a, b, c, d});
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1, 2, 3, 4});
  REQUIRE(s.select_aid(1, 24));
  REQUIRE(s.cursor == 0);
  s.set_sort(HistorySort::Title);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{3, 2, 1, 4});
  REQUIRE(s.selected() != nullptr);
  CHECK(s.selected()->enrichment.anilist_id == 1);
  CHECK(s.cursor == 2);

  // The text filter and the status filter narrow the sorted list as before.
  s.filter = "ta";  // "Delta" alone.
  s.on_filter_edited();
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1});
  s.on_filter_cleared();
  s.cycle_status_filter(1);  // Watching
  CHECK(nav_ids(s) == std::vector<std::int64_t>{3, 2, 1});
  s.set_sort(HistorySort::Recent);
  CHECK(nav_ids(s) == std::vector<std::int64_t>{1, 2, 3});
  CHECK(s.status_filter == ListStatus::Watching);
}

TEST_CASE("history: find by AniList id, else by MAL id, past the filters") {
  Show real = history_show(1, "Real", ListStatus::Watching, 1);
  real.enrichment.mal_id = 11;
  Show synthetic = history_show(-12, "Synthetic", ListStatus::Paused, 2);
  synthetic.enrichment.mal_id = 12;
  Show no_mal = history_show(3, "Bare", ListStatus::Planning, 0);
  Show same_mal = history_show(4, "Second", ListStatus::Completed, 12);
  same_mal.enrichment.mal_id = 11;
  HistoryState s = history_state({real, synthetic, no_mal, same_mal});

  Enrichment q;
  q.anilist_id = 3;
  REQUIRE(s.find(q) != nullptr);
  CHECK(s.find(q)->enrichment.anilist_id == 3);
  // Under another id, through the MAL id: the synthetic twin.
  q.anilist_id = 500;
  q.mal_id = 12;
  REQUIRE(s.find(q) != nullptr);
  CHECK(s.find(q)->enrichment.anilist_id == -12);
  // The AniList id wins over the MAL id.
  q.anilist_id = 4;
  CHECK(s.find(q)->enrichment.anilist_id == 4);
  // Two rows on one MAL id: the first row answers.
  q.anilist_id = 600;
  q.mal_id = 11;
  CHECK(s.find(q)->enrichment.anilist_id == 1);
  // Misses.
  q.mal_id = 99;
  CHECK(s.find(q) == nullptr);
  q.mal_id = std::nullopt;
  CHECK(s.find(q) == nullptr);
  // The filters narrow the list, never the lookup.
  s.filter = "zzz";
  s.on_filter_edited();
  REQUIRE(s.count() == 0);
  q.anilist_id = 1;
  CHECK(s.find(q) != nullptr);
  q.anilist_id = 500;
  q.mal_id = 12;
  CHECK(s.find(q) != nullptr);
}

TEST_CASE("history sort: config spellings") {
  CHECK(parse_history_sort("recent") == HistorySort::Recent);
  CHECK(parse_history_sort("title") == HistorySort::Title);
  CHECK(parse_history_sort("") == HistorySort::Recent);
  CHECK(parse_history_sort("Title") == HistorySort::Recent);
  CHECK(to_string(HistorySort::Recent) == "recent");
  CHECK(to_string(HistorySort::Title) == "title");
}

TEST_CASE("list_state_text: the full and the compact forms") {
  Show s = history_show(1, "A", ListStatus::Watching, 5);
  CHECK(list_state_text(s) == "watching 5/12");
  CHECK(list_state_text(s, true) == "5/12");
  s.enrichment.total_episodes = std::nullopt;
  CHECK(list_state_text(s) == "watching ep 5");
  CHECK(list_state_text(s, true) == "ep 5");
  s.enrichment.total_episodes = 0;  // a zero total is no total.
  CHECK(list_state_text(s) == "watching ep 5");
  s.progress = 0;
  CHECK(list_state_text(s) == "watching");
  CHECK(list_state_text(s, true) == "watching");
  s = history_show(2, "B", ListStatus::Paused, 3);
  CHECK(list_state_text(s) == "paused 3/12");
  CHECK(list_state_text(s, true) == "3/12");
  s.progress = 0;
  CHECK(list_state_text(s) == "paused");
  s = history_show(3, "C", ListStatus::Planning, 0);
  CHECK(list_state_text(s) == "planned");
  s = history_show(4, "D", ListStatus::Completed, 12);
  CHECK(list_state_text(s) == "completed");
  CHECK(list_state_text(s, true) == "completed");
  s = history_show(5, "E", ListStatus::Dropped, 4);
  CHECK(list_state_text(s) == "dropped");
}

// --- compose_cover_apc: transmit-once placement (terminal-flood regression) --
//
// The composer must emit the ~180KB transmit ONCE per placement change, not
// every frame: the frame-rate re-transmit is what flooded the PPC terminal
// into an mpv-quit freeze (term.write blocks once the pty backs up).

TEST_CASE("compose_cover_apc: transmit once, steady state emits nothing") {
  App app;
  app.view = View::Browse;
  app.pane = Pane::Detail;
  app.win = WinSize{100, 24, 0, 0};
  app.cover_caps.backend = CoverBackend::Kitty;
  CatalogRow row;
  row.meta.anilist_id = 42;
  row.meta.title_romaji = "Show";
  row.meta.cover_url = "https://example.com/c.jpg";
  app.catalog.push_back(row);
  app.list_cursor = 0;
  app.cover_render.have_pixels = true;
  app.cover_render.for_id = 42;
  app.cover_render.pixels.w = 2;
  app.cover_render.pixels.h = 2;
  app.cover_render.pixels.rgba.assign(16, 0xFF);

  detail::PlacedCover placed;
  std::string pre, post;

  // First frame with Ready pixels: one transmit, with the pixel dims on the
  // wire (s=/v= — mandatory for f=32; their omission was the no-covers bug).
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());  // nothing placed before: no delete owed.
  CHECK(post.find("a=T") != std::string::npos);
  CHECK(post.find("s=2") != std::string::npos);
  CHECK(post.find("v=2") != std::string::npos);
  CHECK(placed.id != 0);
  CHECK(placed.for_id == 42);

  // Steady state (same show, same rect, already placed): NOTHING goes out.
  CHECK_FALSE(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.empty());

  // Pixels withdrawn (begin_fetch / selection away): delete once, then quiet.
  app.cover_render.have_pixels = false;
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.find("a=d,d=I") != std::string::npos);
  CHECK(post.empty());
  CHECK(placed.id == 0);
  CHECK_FALSE(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
}

TEST_CASE("compose_cover_apc: no cover while a modal is up, back once it closes") {
  App app;
  app.view = View::Detail;
  app.detail_origin = View::Browse;
  app.win = WinSize{100, 24, 0, 0};
  app.cover_caps.backend = CoverBackend::Kitty;
  CatalogRow row;
  row.meta.anilist_id = 42;
  row.meta.title_romaji = "Show";
  row.meta.cover_url = "https://example.com/c.jpg";
  app.catalog.push_back(row);
  app.list_cursor = 0;
  app.cover_render.have_pixels = true;
  app.cover_render.for_id = 42;
  app.cover_render.pixels.w = 2;
  app.cover_render.pixels.h = 2;
  app.cover_render.pixels.rgba.assign(16, 0xFF);

  detail::PlacedCover placed;
  std::string pre, post;
  REQUIRE(detail::compose_cover_apc(app, placed, pre, post));
  REQUIRE(placed.id != 0);

  app.download_picker.open = true;
  CHECK(detail::modal_open(app));
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.find("a=d,d=I") != std::string::npos);
  CHECK(post.empty());
  CHECK(placed.id == 0);
  CHECK_FALSE(detail::compose_cover_apc(app, placed, pre, post));

  // draw() leaves the rect to the cells, so the picker paints over it.
  CellBuffer buf(100, 24);
  draw(app, buf);
  CHECK(buf.exclusions().empty());

  app.download_picker.open = false;
  CHECK_FALSE(detail::modal_open(app));
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(post.find("a=T") != std::string::npos);
  CHECK(placed.id != 0);
}

TEST_CASE("compose_cover_apc: iterm backend — OSC 1337 out, no delete bytes") {
  App app;
  app.view = View::Browse;
  app.pane = Pane::Detail;
  app.win = WinSize{100, 24, 0, 0};
  app.cover_caps.backend = CoverBackend::Iterm;
  CatalogRow row;
  row.meta.anilist_id = 42;
  row.meta.title_romaji = "Show";
  row.meta.cover_url = "https://example.com/c.jpg";
  app.catalog.push_back(row);
  app.list_cursor = 0;
  app.cover_render.have_pixels = true;
  app.cover_render.for_id = 42;
  app.cover_render.pixels.w = 2;
  app.cover_render.pixels.h = 2;
  app.cover_render.pixels.rgba.assign(16, 0xFF);

  detail::PlacedCover placed;
  std::string pre, post;

  // First frame: one OSC 1337 transmit after a CUP; nothing before the diff
  // (no delete command exists on this wire).
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.find("\x1b]1337;File=inline=1") != std::string::npos);
  CHECK(post.find("preserveAspectRatio=0;doNotMoveCursor=1:") !=
        std::string::npos);
  CHECK(post.find("\x1b_G") == std::string::npos);  // no kitty APC leaks.
  CHECK(placed.id != 0);

  // Steady state: nothing goes out (the flood rule holds for both backends).
  CHECK_FALSE(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.empty());

  // Pixels withdrawn: NO bytes either way — the returned true forces the
  // repaint that overwrites the vacated cells, which is the OSC 1337 erase.
  app.cover_render.have_pixels = false;
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.empty());
  CHECK(placed.id == 0);
}

TEST_CASE("compose_cover_apc: sixel backend — DCS out, no delete bytes") {
  App app;
  app.view = View::Browse;
  app.pane = Pane::Detail;
  app.win = WinSize{100, 24, 0, 0};
  app.cover_caps.backend = CoverBackend::Sixel;
  // SIXEL is sized in pixels, so this backend — alone — needs the geometry.
  app.cover_caps.cell = CellPx{8, 16};
  CatalogRow row;
  row.meta.anilist_id = 42;
  row.meta.title_romaji = "Show";
  row.meta.cover_url = "https://example.com/c.jpg";
  app.catalog.push_back(row);
  app.list_cursor = 0;
  app.cover_render.have_pixels = true;
  app.cover_render.for_id = 42;
  app.cover_render.pixels.w = 2;
  app.cover_render.pixels.h = 2;
  app.cover_render.pixels.rgba.assign(16, 0xFF);

  detail::PlacedCover placed;
  std::string pre, post;

  // First frame: a CUP then one DCS, nothing before the diff — like OSC 1337,
  // this wire has no delete command.
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.find("\x1bP7;0;q") != std::string::npos);
  CHECK(post.ends_with("\x1b\\"));                      // ST closes the DCS.
  CHECK(post.find("\x1b_G") == std::string::npos);      // no kitty APC leaks.
  CHECK(post.find("\x1b]1337") == std::string::npos);   // no OSC 1337 either.
  CHECK(post.starts_with("\x1b["));                     // CUP to the origin.
  CHECK(placed.id != 0);

  // Steady state: the flood rule holds for the third backend too.
  CHECK_FALSE(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.empty());

  // Pixels withdrawn: no bytes either way — the forced repaint is the erase.
  app.cover_render.have_pixels = false;
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  CHECK(post.empty());
  CHECK(placed.id == 0);
}

TEST_CASE("purge_placements: sixel clears placements without wire bytes") {
  // The cell-inline backends store no image to free; a delete APC written to
  // a terminal that never spoke kitty would be a stray command.
  detail::PlacedCover cover;
  cover.id = 7;
  cover.for_id = 42;
  std::map<std::string, detail::Placed> grid;
  grid["https://c/a.png"] = detail::Placed{11, Rect{}};
  std::string purge;
  CHECK(detail::purge_placements(CoverBackend::Sixel, cover, grid, purge));
  CHECK(purge.empty());  // held placements cleared, but nothing on the wire.
  CHECK(cover.id == 0);
  CHECK(grid.empty());
}

// --- App + Store: status/undo/recompute/delete (P16, 05 §3-§4) -------------

namespace {

// A minimal App wired to a real in-memory Store, mirroring the fixture shape
// resolve_transport_tests.cpp uses for App/Store integration. App holds a
// GenCounter (std::atomic members), so it is neither copyable nor movable —
// HistoryHarness is built in place (never returned by value) and tests hold
// it via std::unique_ptr.
struct HistoryHarness {
  Store store;
  AppDeps deps;
  App app;

  explicit HistoryHarness(Store s) : store(std::move(s)) {
    deps.store = &store;
    app.deps = &deps;
    app.view = View::History;
    app.pane = Pane::List;
    app.win = WinSize{100, 24, 0, 0};
  }

  static std::unique_ptr<HistoryHarness> make() {
    auto st = Store::open_memory();
    REQUIRE(st.has_value());
    return std::make_unique<HistoryHarness>(std::move(*st));
  }

  void add(std::int64_t aid, std::string_view title, std::uint32_t total) {
    Enrichment e;
    e.anilist_id = aid;
    e.title_romaji = std::string(title);
    e.total_episodes = total;
    REQUIRE(store.add_to_library(e, 50).has_value());
  }

  // Reload rides the H *entry* (05 §6: H is a goto whose entry reloads; a
  // same-view H is a no-op since P30) — hop out to Browse and back.
  void reload() {
    tick(app, Event{KeyEvent{U'B', KeyEvent::Special::None, false}});
    tick(app, Event{KeyEvent{U'H', KeyEvent::Special::None, false}});
  }
};

}  // namespace

TEST_CASE("history app: p/x/c/w transition status and capture undo") {
  auto h = HistoryHarness::make();
  h->add(1, "Show", 12);
  h->reload();
  REQUIRE(h->app.history.count() == 1);

  tick(h->app, Event{KeyEvent{U'c', KeyEvent::Special::None, false}});
  {
    auto g = h->store.get_show(1);
    REQUIRE(g->has_value());
    CHECK((*g)->list_status == ListStatus::Completed);
    CHECK((*g)->progress == 12);  // snapped to total.
  }
  REQUIRE(h->app.undo.has_value());
  CHECK(std::get<0>(*h->app.undo) == 1);
  CHECK(std::get<1>(*h->app.undo) == ListStatus::Planning);  // add_to_library default.

  // `u` restores the exact captured pair.
  tick(h->app, Event{KeyEvent{U'u', KeyEvent::Special::None, false}});
  {
    auto g = h->store.get_show(1);
    REQUIRE(g->has_value());
    CHECK((*g)->list_status == ListStatus::Planning);
    CHECK((*g)->progress == 0);
  }
  CHECK_FALSE(h->app.undo.has_value());  // single-level: consumed.

  // A second `u` with nothing pending is a no-op.
  tick(h->app, Event{KeyEvent{U'u', KeyEvent::Special::None, false}});
  CHECK_FALSE(h->app.undo.has_value());
}

TEST_CASE("history app: recompute clears a pending undo (c-then-r-then-u law)") {
  auto h = HistoryHarness::make();
  h->add(2, "Show", 12);
  h->reload();

  tick(h->app, Event{KeyEvent{U'c', KeyEvent::Special::None, false}});
  REQUIRE(h->app.undo.has_value());

  tick(h->app, Event{KeyEvent{U'r', KeyEvent::Special::None, false}});
  CHECK_FALSE(h->app.undo.has_value());  // recompute clears it, not undoable itself.
  {
    auto g = h->store.get_show(2);
    REQUIRE(g->has_value());
    CHECK((*g)->progress == 0);  // no episode_progress rows: recomputes to 0.
  }

  // `u` is now a no-op: the Completed/0 state from recompute survives.
  tick(h->app, Event{KeyEvent{U'u', KeyEvent::Special::None, false}});
  {
    auto g = h->store.get_show(2);
    REQUIRE(g->has_value());
    CHECK((*g)->list_status == ListStatus::Completed);
    CHECK((*g)->progress == 0);
  }
}

TEST_CASE("history app: X arms delete, only y fires, X/other cancels or re-arms") {
  auto h = HistoryHarness::make();
  h->add(3, "Doomed", 12);
  h->reload();

  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  REQUIRE(h->app.confirm_delete.has_value());
  CHECK(*h->app.confirm_delete == 3);

  // `q` does NOT quit while armed (DESIGN §6.5): it falls into "anything
  // else" and just cancels the confirm back to idle.
  tick(h->app, Event{KeyEvent{U'q', KeyEvent::Special::None, false}});
  CHECK_FALSE(h->app.quit);
  CHECK_FALSE(h->app.confirm_delete.has_value());

  // Re-arm, then a repeat X stays armed (no self-confirm from key-repeat).
  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  REQUIRE(h->app.confirm_delete.has_value());
  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  CHECK(h->app.confirm_delete.has_value());

  // Esc cancels.
  tick(h->app, Event{KeyEvent{0, KeyEvent::Special::Escape, false}});
  CHECK_FALSE(h->app.confirm_delete.has_value());

  // Re-arm and confirm with y: the row is gone.
  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  tick(h->app, Event{KeyEvent{U'y', KeyEvent::Special::None, false}});
  CHECK_FALSE(h->app.confirm_delete.has_value());
  {
    auto g = h->store.get_show(3);
    REQUIRE(g.has_value());
    CHECK_FALSE(g->has_value());  // deleted.
  }
  CHECK(h->app.history.empty());
}

TEST_CASE("history app: delete refuses the currently-playing show") {
  auto h = HistoryHarness::make();
  h->add(4, "Playing", 12);
  h->reload();
  h->app.play.active = true;
  h->app.play.for_id = 4;

  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  tick(h->app, Event{KeyEvent{U'y', KeyEvent::Special::None, false}});
  CHECK_FALSE(h->app.confirm_delete.has_value());  // refusal still disarms.
  {
    auto g = h->store.get_show(4);
    REQUIRE(g->has_value());  // NOT deleted.
  }
}

TEST_CASE("history app: delete nullifies a stale undo pointing at the same row") {
  auto h = HistoryHarness::make();
  h->add(5, "Target", 12);
  h->reload();
  tick(h->app, Event{KeyEvent{U'c', KeyEvent::Special::None, false}});
  REQUIRE(h->app.undo.has_value());
  CHECK(std::get<0>(*h->app.undo) == 5);

  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  tick(h->app, Event{KeyEvent{U'y', KeyEvent::Special::None, false}});
  CHECK_FALSE(h->app.undo.has_value());
}

TEST_CASE("history app: a background reload cancels an armed confirm") {
  auto h = HistoryHarness::make();
  h->add(6, "A", 12);
  h->reload();
  tick(h->app, Event{KeyEvent{U'X', KeyEvent::Special::None, false}});
  REQUIRE(h->app.confirm_delete.has_value());

  // Switching to History again re-triggers reload_history's unconditional
  // confirm_delete clear (DESIGN §6.5 frozen-list/reload-cancels rule).
  h->reload();
  CHECK_FALSE(h->app.confirm_delete.has_value());
}

// --- bounded_wait (P20, 04 §11 quitFlush DoD: "a hung endpoint cannot wedge
// quit") ----------------------------------------------------------------

TEST_CASE("bounded_wait: a hung worker cannot exceed its deadline") {
  std::atomic<bool> done{false};  // never set: models a hung endpoint.
  const auto start = std::chrono::steady_clock::now();
  const bool finished = detail::bounded_wait(done, std::chrono::milliseconds(100));
  const auto elapsed = std::chrono::steady_clock::now() - start;
  CHECK_FALSE(finished);
  CHECK(elapsed < std::chrono::milliseconds(500));  // generous margin, proves no wedge.
}

TEST_CASE("bounded_wait: returns promptly once the worker signals") {
  std::atomic<bool> done{false};
  std::thread t([&done] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    done.store(true, std::memory_order_release);
  });
  CHECK(detail::bounded_wait(done, std::chrono::milliseconds(1000)));
  t.join();
}

// --- Enrichment refresh three-state persist law (P21, 05 §8 / ROD-278) -----
//
// Drives the Enrichment* event handlers directly (no worker/network) so the
// store side-effects are deterministic. HistoryHarness gives an in-memory store
// and a live App; a library show under History is the source the handler patches
// + reloads. The contract: a metadata answer overwrites drift but PRESERVES user
// state and stamps freshness; a confirmed-null stamps freshness with no fields;
// a transport failure stamps NOTHING (never freeze a never-answered row) and
// raises the AniList toast.

namespace {
// A healed answer for `aid`: fresh drift fields, a FINISHED status. Never
// carries list_status/progress — the store merge owns user state, not enrich.
Enrichment healed(std::int64_t aid) {
  Enrichment e;
  e.anilist_id = aid;
  e.title_romaji = "Healed Title";
  e.title_english = "Healed EN";
  e.total_episodes = 24;
  e.status = "FINISHED";
  e.score = 88;
  return e;
}
}  // namespace

TEST_CASE("enrich refreshed: overwrites drift, preserves user state, stamps fresh") {
  auto h = HistoryHarness::make();
  h->add(700, "Stale Title", 12);
  h->reload();
  // Give the show real user state the enrich answer must NOT clobber. Snapping
  // to Watching is the guarded user-state write the merge must preserve.
  REQUIRE(h->store.set_list_status(700, ListStatus::Watching, 100).has_value());
  {
    auto pre = h->store.get_show(700);
    REQUIRE(pre->has_value());
    CHECK_FALSE((*pre)->enrichment_fetched_at.has_value());  // never enriched yet.
  }

  tick(h->app, Event{EnrichmentRefreshed{700, healed(700)}});

  auto g = h->store.get_show(700);
  REQUIRE(g->has_value());
  const Show& s = **g;
  // Drift fields overwritten from the answer.
  CHECK(s.enrichment.title_romaji == "Healed Title");
  CHECK(s.enrichment.status == std::optional<std::string>("FINISHED"));
  CHECK(s.enrichment.score == std::optional<std::uint32_t>(88));
  // User state preserved (the merge never touches list_status via enrich).
  CHECK(s.list_status == ListStatus::Watching);
  // Freshness stamped.
  CHECK(s.enrichment_fetched_at.has_value());
  // A success is the AniList recovery signal: no persistent error toast stands.
  for (const Toast& t : h->app.toasts.visible()) CHECK(t.topic != "anilist");
}

TEST_CASE("enrich null: a confirmed no-match stamps freshness with no fields") {
  auto h = HistoryHarness::make();
  h->add(701, "Keep Title", 12);
  h->reload();
  {
    auto pre = h->store.get_show(701);
    REQUIRE(pre->has_value());
    CHECK_FALSE((*pre)->enrichment_fetched_at.has_value());
  }

  tick(h->app, Event{EnrichmentNull{701}});

  auto g = h->store.get_show(701);
  REQUIRE(g->has_value());
  const Show& s = **g;
  CHECK(s.enrichment_fetched_at.has_value());     // stamped: a true negative is an answer.
  CHECK(s.enrichment.title_romaji == "Keep Title");  // no field overwrite.
}

TEST_CASE("enrich failed: no stamp, no persist, raises the AniList toast") {
  auto h = HistoryHarness::make();
  h->add(702, "Untouched", 12);
  h->reload();

  tick(h->app, Event{EnrichmentFailed{702}});

  auto g = h->store.get_show(702);
  REQUIRE(g->has_value());
  // Never freeze a never-answered row: no freshness stamp on a transport fail.
  CHECK_FALSE((*g)->enrichment_fetched_at.has_value());
  // A persistent AniList error toast now stands (§8.5).
  bool has_anilist_toast = false;
  for (const Toast& t : h->app.toasts.visible()) {
    if (t.topic == "anilist" && t.persistent) has_anilist_toast = true;
  }
  CHECK(has_anilist_toast);

  // Recovery: a later success clears the topic.
  tick(h->app, Event{EnrichmentNull{702}});
  for (const Toast& t : h->app.toasts.visible()) CHECK(t.topic != "anilist");
}

// --- Heal: a synthetic MAL-only row takes its real AniList id ---------------

namespace {

Enrichment synthetic_show(std::int64_t mal) {
  Enrichment e;
  e.anilist_id = -mal;
  e.mal_id = mal;
  e.title_romaji = "Synthetic";
  e.total_episodes = 12;
  return e;
}

Enrichment real_show(std::int64_t mal, std::int64_t aid) {
  Enrichment e = healed(aid);
  e.mal_id = mal;
  e.title_romaji = "Real Title";
  return e;
}

// Wait (bounded) for the worker's answer, so the detached thread is done
// before the harness leaves scope.
std::optional<Event> pump(EventQueue& queue) {
  for (int i = 0; i < 50; ++i) {
    if (auto ev = queue.wait_next(); ev.has_value()) return ev;
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("heal: viewing a fresh synthetic History row re-keys it onto the real id") {
  auto h = HistoryHarness::make();
  EventQueue queue;
  auto heals = std::make_shared<std::atomic<int>>(0);
  auto enriches = std::make_shared<std::atomic<int>>(0);
  h->deps.heal = [heals](std::int64_t mal) -> Result<std::optional<Enrichment>, ProviderError> {
    heals->fetch_add(1);
    return std::optional<Enrichment>(real_show(mal, 9555));
  };
  h->deps.enrich = [enriches](std::int64_t, std::optional<std::int64_t>)
      -> Result<std::optional<Enrichment>, ProviderError> {
    enriches->fetch_add(1);
    return std::optional<Enrichment>{};
  };
  REQUIRE(h->store.add_to_library(synthetic_show(555), 50).has_value());
  REQUIRE(h->store.set_list_status(-555, ListStatus::Watching, 60).has_value());
  REQUIRE(h->store.save_progress(-555, Translation::Sub, "3", 300.0, 1400.0, "senshi", 70)
              .has_value());
  // Fresh metadata from MAL: the heal must not wait for it to go stale.
  tick(h->app, Event{EnrichmentRefreshed{-555, synthetic_show(555)}});
  h->reload();
  REQUIRE(h->app.history.selected() != nullptr);
  REQUIRE(h->app.history.selected()->enrichment.anilist_id == -555);

  h->app.queue = &queue;
  tick(h->app, Event{Tick{}});
  CHECK(h->app.enrich_inflight);
  auto ev = pump(queue);
  REQUIRE(ev.has_value());
  tick(h->app, *ev);
  CHECK(heals->load() == 1);

  CHECK_FALSE(h->store.get_show(-555)->has_value());
  auto g = h->store.get_show(9555);
  REQUIRE(g->has_value());
  CHECK((*g)->enrichment.title_romaji == "Real Title");
  CHECK((*g)->enrichment.mal_id == std::optional<std::int64_t>(555));
  CHECK((*g)->list_status == ListStatus::Watching);
  CHECK((*g)->enrichment_fetched_at.has_value());
  CHECK(h->store.get_resume(9555, Translation::Sub, "3")->has_value());
  // History reloaded with the cursor still on the row, now under its real id.
  REQUIRE(h->app.history.selected() != nullptr);
  CHECK(h->app.history.selected()->enrichment.anilist_id == 9555);

  // Settled: the healed row is fresh, so nothing more is asked.
  tick(h->app, Event{Tick{}});
  tick(h->app, Event{Tick{}});
  CHECK_FALSE(h->app.enrich_inflight);
  CHECK(heals->load() == 1);
  CHECK(enriches->load() == 0);
  h->app.queue = nullptr;
}

TEST_CASE("heal: a miss falls through to the ordinary refresh, once") {
  auto h = HistoryHarness::make();
  EventQueue queue;
  auto heals = std::make_shared<std::atomic<int>>(0);
  auto enriches = std::make_shared<std::atomic<int>>(0);
  h->deps.heal = [heals](std::int64_t) -> Result<std::optional<Enrichment>, ProviderError> {
    heals->fetch_add(1);
    return std::optional<Enrichment>{};
  };
  h->deps.enrich = [enriches](std::int64_t, std::optional<std::int64_t>)
      -> Result<std::optional<Enrichment>, ProviderError> {
    enriches->fetch_add(1);
    return std::optional<Enrichment>{};
  };
  REQUIRE(h->store.add_to_library(synthetic_show(557), 50).has_value());
  h->reload();
  h->app.queue = &queue;

  tick(h->app, Event{Tick{}});
  auto missed = pump(queue);
  REQUIRE(missed.has_value());
  CHECK(std::holds_alternative<EnrichmentHealMissed>(*missed));
  tick(h->app, *missed);  // the row is stale: its ordinary refresh spawns.
  auto refreshed = pump(queue);
  REQUIRE(refreshed.has_value());
  tick(h->app, *refreshed);
  CHECK(heals->load() == 1);
  CHECK(enriches->load() == 1);
  CHECK(h->store.get_show(-557)->has_value());
  for (const Toast& t : h->app.toasts.visible()) CHECK(t.topic != "anilist");

  tick(h->app, Event{Tick{}});
  CHECK(heals->load() == 1);
  CHECK(enriches->load() == 1);
  h->app.queue = nullptr;
}

TEST_CASE("heal: deferred while the synthetic row is playing") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(synthetic_show(556), 50).has_value());
  h->reload();
  h->app.play.active = true;
  h->app.play.for_id = -556;

  tick(h->app, Event{EnrichmentRefreshed{-556, real_show(556, 9556)}});
  CHECK(h->store.get_show(-556)->has_value());
  CHECK_FALSE(h->store.get_show(9556)->has_value());
  CHECK_FALSE(h->app.enrich_inflight);

  // The play over, the next answer heals.
  h->app.play.active = false;
  tick(h->app, Event{EnrichmentRefreshed{-556, real_show(556, 9556)}});
  CHECK_FALSE(h->store.get_show(-556)->has_value());
  CHECK(h->store.get_show(9556)->has_value());
}

TEST_CASE("heal: Browse rows naming the synthetic id take the real one") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(CatalogRow{synthetic_show(558)});
  h->app.catalog.push_back(CatalogRow{synthetic_show(559)});
  h->app.catalog.push_back(CatalogRow{synthetic_show(558)});
  h->app.list_cursor = 0;

  tick(h->app, Event{EnrichmentRefreshed{-558, real_show(558, 9558)}});
  CHECK(h->app.catalog[0].meta.anilist_id == 9558);
  CHECK(h->app.catalog[0].meta.title_romaji == "Real Title");
  CHECK(h->app.catalog[1].meta.anilist_id == -559);
  CHECK(h->app.catalog[2].meta.anilist_id == 9558);
  CHECK(h->store.get_catalog(9558)->has_value());
}

// --- P30 parity-audit pins: view switching, narrow arms, P-add, pagination,
// resume landing, season chips ----------------------------------------------

namespace {
KeyEvent press(char32_t c) { return KeyEvent{c, KeyEvent::Special::None, false}; }
KeyEvent special_key(KeyEvent::Special s) { return KeyEvent{0, s, false}; }

CatalogRow row_for(std::int64_t aid, std::string_view title) {
  Enrichment e;
  e.anilist_id = aid;
  e.title_romaji = std::string(title);
  e.total_episodes = 12;
  return CatalogRow{e};
}
}  // namespace

TEST_CASE("same-view switch is a no-op that preserves the pane (05 §6)") {
  auto h = HistoryHarness::make();
  h->add(1, "Show", 12);
  h->reload();
  h->app.pane = Pane::Detail;
  tick(h->app, Event{press(U'H')});  // H while in History: inert.
  CHECK(h->app.view == View::History);
  CHECK(h->app.pane == Pane::Detail);

  h->app.view = View::Browse;
  h->app.pane = Pane::Detail;
  tick(h->app, Event{press(U'B')});  // B while in Browse: inert.
  CHECK(h->app.view == View::Browse);
  CHECK(h->app.pane == Pane::Detail);
}

TEST_CASE("narrow Browse Enter drills into the zoom (KEYS_AUDIT F2)") {
  // Deliberate divergence from app.rs's narrow no-op (was pinned here as
  // "05 §1.4"): after the Space rework made both narrow lists zoomable,
  // Enter now matches narrow History and drills straight into the zoom.
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  h->app.win = WinSize{50, 24, 0, 0};  // below kPaneSplitMin.
  h->app.catalog.push_back(row_for(9, "Narrow"));
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Browse);

  // Empty list: Enter stays inert — no blank zoom.
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  h->app.catalog.clear();
  h->app.list_cursor = 0;
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Browse);
}

TEST_CASE("narrow History Space opens the zoom (05 §1.4)") {
  auto h = HistoryHarness::make();
  h->add(2, "Zoomed", 12);
  h->reload();
  h->app.win = WinSize{50, 24, 0, 0};
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::History);
}

TEST_CASE("Space is the zoom toggle on every selection surface (§9 consistency)") {
  auto h = HistoryHarness::make();
  // Wide Browse list: Space drills into the zoom (previously a no-op — the
  // promote needed a focused pane first).
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  h->app.catalog.push_back(row_for(4, "Zoomable"));
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Browse);
  tick(h->app, Event{press(U' ')});  // and straight back out (§7.4 demote).
  CHECK(h->app.view == View::Browse);

  // Empty Browse list: nothing selected, Space stays inert.
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  h->app.catalog.clear();
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Browse);

  // Discover: Space lands exactly where Enter does — the zoom over the card.
  h->app.view = View::Discover;
  std::vector<CatalogRow> cards;
  cards.push_back(row_for(200, "Card"));
  h->app.discover.on_feed(DiscoverAxis::Trending, 1, cards, /*has_next=*/false,
                          nullptr, 500, h->app.discover.filter_gen());
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Discover);
}

TEST_CASE("the zoom opens the grid of the show it was opened over, not the Browse row") {
  const auto discover_card = [](App& app, std::int64_t aid) {
    std::vector<CatalogRow> cards;
    cards.push_back(row_for(aid, "Card"));
    app.discover.on_feed(DiscoverAxis::Trending, 1, cards, /*has_next=*/false, nullptr, 500,
                         app.discover.filter_gen());
  };

  SUBCASE("Discover Enter") {
    auto h = HistoryHarness::make();
    h->app.catalog.push_back(row_for(4, "Elsewhere"));
    h->app.view = View::Discover;
    discover_card(h->app, 200);
    tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
    REQUIRE(h->app.view == View::Detail);
    CHECK(h->app.episode.for_id == 200);
  }
  SUBCASE("Discover Space, with nothing in Browse at all") {
    auto h = HistoryHarness::make();
    h->app.view = View::Discover;
    discover_card(h->app, 200);
    tick(h->app, Event{press(U' ')});
    REQUIRE(h->app.view == View::Detail);
    CHECK(h->app.episode.for_id == 200);
  }
  SUBCASE("History Space") {
    auto h = HistoryHarness::make();
    h->add(2, "Zoomed", 12);
    h->reload();
    h->app.catalog.push_back(row_for(4, "Elsewhere"));
    tick(h->app, Event{press(U' ')});
    REQUIRE(h->app.view == View::Detail);
    CHECK(h->app.episode.for_id == 2);
  }
  SUBCASE("narrow History Enter") {
    auto h = HistoryHarness::make();
    h->add(2, "Zoomed", 12);
    h->reload();
    h->app.catalog.push_back(row_for(4, "Elsewhere"));
    h->app.win = WinSize{50, 24, 0, 0};
    tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
    REQUIRE(h->app.view == View::Detail);
    CHECK(h->app.episode.for_id == 2);
  }
}

TEST_CASE("a grid key inside a History zoom acts on the zoomed show") {
  auto h = HistoryHarness::make();
  h->add(2, "Zoomed", 12);
  h->reload();
  h->app.catalog.push_back(row_for(4, "Elsewhere"));
  tick(h->app, Event{press(U' ')});
  REQUIRE(h->app.view == View::Detail);

  // A landed grid, then `d`. No download dir is wired, so the answer is a
  // toast — one the key only reaches once the grid is matched to the show
  // on screen.
  h->app.episode.episodes = {"1"};
  h->app.episode.fetched = true;
  h->app.episode.provider_id = "1";
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<TierProbeProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->app.queue = &queue;
  const std::size_t toasts_before = h->app.toasts.size();
  tick(h->app, Event{press(U'd')});
  CHECK(h->app.toasts.size() == toasts_before + 1);
  CHECK_FALSE(h->app.download_picker.open);
  CHECK(h->app.downloads.jobs.empty());
}

TEST_CASE("the episode cell the user moved to is the one a finished play is measured from") {
  auto h = HistoryHarness::make();
  Enrichment e;
  e.anilist_id = 2;
  e.mal_id = 1;  // the fixture provider's one show: episodes "1" and "2".
  e.title_romaji = "Zoomed";
  e.total_episodes = 2;
  REQUIRE(h->store.add_to_library(e, 50).has_value());
  h->reload();

  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<shigoku::test::FixtureProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->app.queue = &queue;
  h->app.episode_session = std::make_unique<EpisodeSession>();

  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});  // into the pane: the grid fetch.
  for (int i = 0; i < 10 && !h->app.episode.fetched; ++i) {
    const auto ev = pump(queue);
    REQUIRE(ev.has_value());
    tick(h->app, *ev);
  }
  REQUIRE(h->app.episode.episodes.size() == 2);
  REQUIRE(h->app.episode.cursor == 0);

  tick(h->app, Event{press(U'l')});
  CHECK(h->app.episode.cursor == 1);
  CHECK(h->app.episode_session->cursor() == 1);

  // That cell's play runs to its end: the cursor stays on it (it is the last
  // cell) instead of snapping back to where the grid first landed.
  h->app.play.active = true;
  h->app.play.for_id = 2;
  h->app.play.episode = "2";
  h->app.play.episode_index = 2;
  h->app.play.duration = 1400.0;
  h->app.play.provider = "fixture";
  tick(h->app, Event{PlayDone{1395.0, 2, "2"}});
  CHECK(h->app.episode.cursor == 1);
}

TEST_CASE("the search line takes a codepoint outside the BMP whole") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  tick(h->app, Event{press(U'/')});
  REQUIRE(h->app.bar == BarMode::Search);
  tick(h->app, Event{press(U'\U0001F600')});
  CHECK(h->app.search_query == "\xF0\x9F\x98\x80");
}

TEST_CASE("/ searches from anywhere: non-Browse/History views jump to Browse (F1)") {
  auto h = HistoryHarness::make();
  // Settings: `/` used to arm the bar over a view that never shows results
  // (and the debounce fired regardless, replacing app.catalog invisibly).
  h->app.view = View::Settings;
  tick(h->app, Event{press(U'/')});
  CHECK(h->app.view == View::Browse);
  CHECK(h->app.pane == Pane::List);
  CHECK(h->app.bar == BarMode::Search);
  h->app.bar = BarMode::Idle;

  // Detail zoom: the worst case pre-F1 — a Browse-origin zoom reads
  // app.catalog live, so an invisible search could swap the show under it.
  h->app.catalog.push_back(row_for(4, "Zoomable"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  tick(h->app, Event{press(U'/')});
  CHECK(h->app.view == View::Browse);
  CHECK(h->app.bar == BarMode::Search);
  h->app.bar = BarMode::Idle;

  // Schedule jumps too.
  h->app.view = View::Schedule;
  tick(h->app, Event{press(U'/')});
  CHECK(h->app.view == View::Browse);
  CHECK(h->app.bar == BarMode::Search);
  h->app.bar = BarMode::Idle;

  // History keeps its own local filter — no jump.
  h->app.view = View::History;
  h->app.pane = Pane::List;
  tick(h->app, Event{press(U'/')});
  CHECK(h->app.view == View::History);
  CHECK(h->app.bar == BarMode::Search);
}

TEST_CASE("g/G jump the Discover grid and the focused rec section (F3/F4)") {
  auto h = HistoryHarness::make();
  h->app.win = WinSize{100, 40, 0, 0};

  // F3: Discover — first/last card of the active axis slot.
  h->app.view = View::Discover;
  std::vector<CatalogRow> cards;
  for (int i = 0; i < 3; ++i) cards.push_back(row_for(300 + i, "Card"));
  h->app.discover.on_feed(DiscoverAxis::Trending, 1, cards, /*has_next=*/false,
                          nullptr, 500, h->app.discover.filter_gen());
  tick(h->app, Event{press(U'G')});
  CHECK(h->app.discover.slot().cursor == 2);
  tick(h->app, Event{press(U'g')});
  CHECK(h->app.discover.slot().cursor == 0);

  // F4: in the zoom with the `c` section Tab-focused, g/G own the
  // recommendation cursor (the rule j/k already follow); the episode grid
  // cursor must not move underneath.
  h->app.catalog.push_back(row_for(9, "Zoomed"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.episode.episodes = {"01", "02", "03"};
  h->app.episode.cursor = 0;
  h->app.char_recs.visible = true;
  h->app.char_recs.focused = true;
  h->app.char_recs.data.recommendations.push_back(row_for(801, "RecA").meta);
  h->app.char_recs.data.recommendations.push_back(row_for(802, "RecB").meta);
  tick(h->app, Event{press(U'G')});
  CHECK(h->app.char_recs.cursor == 1);
  CHECK(h->app.episode.cursor == 0);  // grid untouched while focus is away.
  tick(h->app, Event{press(U'g')});
  CHECK(h->app.char_recs.cursor == 0);

  // Focus back on the grid: g/G return to the episode cursor.
  h->app.char_recs.focused = false;
  tick(h->app, Event{press(U'G')});
  CHECK(h->app.episode.cursor == 2);
}

// --- schedule notices (P37 slice 3) -----------------------------------------

namespace {
// Patch a show's airing data (the P21 refresh-on-view shape the notice
// machinery actually feeds on).
void patch_airing(Store& store, std::int64_t aid, const char* title, std::int64_t at,
                  std::uint32_t episode) {
  Enrichment e;
  e.anilist_id = aid;
  e.title_romaji = title;
  e.next_airing_at = at;
  e.next_airing_episode = episode;
  REQUIRE(store.patch_show_enrichment(e, /*stamp_fresh=*/true, test_now_secs()).has_value());
}
}  // namespace

TEST_CASE("schedule notices: first look seeds quietly, the next airing raises ONE toast") {
  auto h = HistoryHarness::make();
  h->add(1, "Airing Now", 12);
  h->add(2, "Not Airing", 12);
  // ep 6 aired an hour ago; the row has never been looked at (NULL mark).
  patch_airing(h->store, 1, "Airing Now", test_now_secs() - 3600, 6);
  h->reload();
  const std::size_t toasts_before = h->app.toasts.size();

  // First look: the mark SEEDS quietly — no toast, no NEW marker (P37
  // review: a mature library's stale next_airing_* rows must not storm the
  // first post-migration boot with months-old notices).
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});
  CHECK(h->app.toasts.size() == toasts_before);
  {
    auto g = h->store.get_show(1);
    REQUIRE(g->has_value());
    REQUIRE((*g)->notice_last_episode.has_value());
    CHECK(*(*g)->notice_last_episode == 6);  // the episode whose airtime passed.
    CHECK_FALSE((*g)->notice_pending);
  }

  // A later refresh moves the pair forward and ep 7's airtime passes: NOW it
  // raises — ONE aggregate toast + the NEW marker.
  patch_airing(h->store, 1, "Airing Now", test_now_secs() - 60, 7);
  h->reload();
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});
  CHECK(h->app.toasts.size() == toasts_before + 1);
  {
    auto g = h->store.get_show(1);
    REQUIRE(g->has_value());
    CHECK(*(*g)->notice_last_episode == 7);
    CHECK((*g)->notice_pending);
  }
  {
    auto g = h->store.get_show(2);
    REQUIRE(g->has_value());
    CHECK_FALSE((*g)->notice_pending);  // never had an airing time: untouched.
  }
  // History's in-memory copy picked up the marker without a manual H reload.
  const Show* row = nullptr;
  for (const Show& r : h->app.history.rows) {
    if (r.enrichment.anilist_id == 1) row = &r;
  }
  REQUIRE(row != nullptr);
  CHECK(row->notice_pending);
}

TEST_CASE("schedule notices: a second sync-flush never re-raises the same episode") {
  auto h = HistoryHarness::make();
  h->add(1, "Airing Now", 12);
  patch_airing(h->store, 1, "Airing Now", test_now_secs() - 7200, 6);
  h->reload();
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});  // seeds (mark 6).
  patch_airing(h->store, 1, "Airing Now", test_now_secs() - 3600, 7);
  h->reload();

  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});  // raises for ep 7.
  const std::size_t toasts_after_first = h->app.toasts.size();

  // Same next_airing_at/episode (no fresh enrichment landed): a second flush
  // must not raise a second toast for the same aired episode.
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});
  CHECK(h->app.toasts.size() == toasts_after_first);
}

TEST_CASE("schedule notices: opening the show clears NEW but keeps the dedup mark") {
  auto h = HistoryHarness::make();
  h->add(1, "Airing Now", 12);
  patch_airing(h->store, 1, "Airing Now", test_now_secs() - 7200, 6);
  h->reload();
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});  // seeds (mark 6).
  patch_airing(h->store, 1, "Airing Now", test_now_secs() - 3600, 7);
  h->reload();
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});  // raises for ep 7.
  {
    auto g = h->store.get_show(1);
    REQUIRE(g->has_value());
    CHECK((*g)->notice_pending);
  }

  // Enter on the History row opens detail — clear-on-open, regardless of the
  // (store-less-registry) degraded resolve path this harness exercises.
  h->app.history.select_aid(1, 24);
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});

  auto g = h->store.get_show(1);
  REQUIRE(g->has_value());
  CHECK_FALSE((*g)->notice_pending);          // marker cleared.
  REQUIRE((*g)->notice_last_episode.has_value());
  CHECK(*(*g)->notice_last_episode == 7);     // dedup mark untouched.

  // A further sync-flush with the same stale airing data must not re-raise.
  const std::size_t toasts_before = h->app.toasts.size();
  tick(h->app, Event{SyncFlushed{SyncOutcome::Completed, 0, 0, 0, 0}});
  CHECK(h->app.toasts.size() == toasts_before);
}

// --- P38 filter overlay: app-level dispatch (review follow-up) --------------

TEST_CASE("filter overlay: Discover-only, keys swallowed, Esc discards, Enter commits") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  tick(h->app, Event{press(U'f')});
  CHECK_FALSE(h->app.discover_filters.visible);  // f is Discover's own key.

  h->app.view = View::Discover;
  tick(h->app, Event{press(U'f')});
  REQUIRE(h->app.discover_filters.visible);

  // The overlay swallows the underlying view's keys (connect-modal tier).
  tick(h->app, Event{press(U'B')});
  CHECK(h->app.view == View::Discover);
  CHECK(h->app.discover_filters.visible);

  // Edit the draft (j to the Year row, l cycles a year in), then Esc: the
  // draft is DISCARDED — nothing committed, and re-opening re-seeds from the
  // committed (empty) set.
  tick(h->app, Event{press(U'j')});
  tick(h->app, Event{press(U'l')});
  CHECK_FALSE(h->app.discover_filters.draft.empty());
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK_FALSE(h->app.discover_filters.visible);
  CHECK(h->app.discover.filters().empty());

  tick(h->app, Event{press(U'f')});
  CHECK(h->app.discover_filters.draft.empty());  // Esc really discarded.

  // c = clear-all on a re-edited draft.
  tick(h->app, Event{press(U'j')});
  tick(h->app, Event{press(U'l')});
  REQUIRE_FALSE(h->app.discover_filters.draft.empty());
  tick(h->app, Event{press(U'c')});
  CHECK(h->app.discover_filters.draft.empty());

  // Enter commits: filters land on DiscoverState, generation bumps once.
  tick(h->app, Event{press(U'j')});   // -> Status row.
  tick(h->app, Event{press(U'l')});   // -> RELEASING.
  const std::uint32_t gen_before = h->app.discover.filter_gen();
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK_FALSE(h->app.discover_filters.visible);
  CHECK_FALSE(h->app.discover.filters().empty());
  CHECK(h->app.discover.filter_gen() == gen_before + 1);
}

TEST_CASE("schedule countdown text boundary table (P37 DoD)") {
  using shigoku::tui::detail::countdown_text;
  CHECK(countdown_text(0) == "<1m");
  CHECK(countdown_text(59) == "<1m");
  CHECK(countdown_text(60) == "1m");
  CHECK(countdown_text(37 * 60) == "37m");
  CHECK(countdown_text(3600) == "1h 0m");
  CHECK(countdown_text(4 * 3600 + 12 * 60) == "4h 12m");
  CHECK(countdown_text(24 * 3600) == "1d 0h");
  CHECK(countdown_text(2 * 24 * 3600 + 4 * 3600 + 30 * 60) == "2d 4h");
  CHECK(countdown_text(9 * 24 * 3600) == "9d 0h");
}

TEST_CASE("Calendar: dated headers from today, local clock times, countdown inside a day") {
  auto h = HistoryHarness::make();
  h->app.view = View::Schedule;
  h->app.win = WinSize{80, 30, 0, 0};
  const std::int64_t now = 1'766'232'000;  // Sat 2025-12-20 12:00 UTC
  auto show = [](std::int64_t aid, const char* title, std::int64_t at, std::uint32_t ep) {
    Show s;
    s.enrichment.anilist_id = aid;
    s.enrichment.title_romaji = title;
    s.enrichment.next_airing_at = at;
    s.enrichment.next_airing_episode = ep;
    s.list_status = ListStatus::Watching;
    return s;
  };
  h->app.schedule.rows = {
      show(1, "Monday Show", now + 2 * 86400 - 3 * 3600, 4),  // Mon 22 09:00
      show(2, "Today Show", now + 3 * 3600 + 12 * 60, 16),    // today 15:12
      show(3, "Premiere Show", 1'767'983'400, 1),             // Fri 2026-01-09 18:30
  };
  h->app.clock_epoch_secs = now;
  h->app.schedule.rebuild(now);

  CellBuffer buf;
  draw(h->app, buf);
  auto row_text = [&](int y) {
    std::string s;
    for (int x = 0; x < buf.width(); ++x) s += static_cast<char>(buf.at(x, y).glyph & 0x7F);
    return s;
  };
  auto find_row = [&](std::string_view needle) {
    for (int y = 0; y < buf.height(); ++y) {
      if (row_text(y).find(needle) != std::string::npos) return y;
    }
    return -1;
  };

  const int today = find_row("sat 20 dec");
  const int monday = find_row("mon 22 dec");
  const int later = find_row("later (1)");
  REQUIRE(today >= 0);
  REQUIRE(monday > today);
  REQUIRE(later > monday);
  CHECK(row_text(today).find("today") != std::string::npos);
  CHECK(buf.at(2, today).fg == theme::hot);   // today stands out
  CHECK(buf.at(2, monday).fg == theme::fg);

  const std::string today_row = row_text(find_row("Today Show"));
  CHECK(today_row.find("15:12") != std::string::npos);
  CHECK(today_row.find("ep 16") != std::string::npos);
  CHECK(today_row.find("in 3h 12m") != std::string::npos);

  // Two days out: the time and the date say it, no countdown.
  const std::string monday_row = row_text(find_row("Monday Show"));
  CHECK(monday_row.find("09:00") != std::string::npos);
  CHECK(monday_row.find("ep 4") != std::string::npos);
  CHECK(monday_row.find("in ") == std::string::npos);

  // Past the week: each row carries its own date.
  const std::string later_row = row_text(find_row("Premiere Show"));
  CHECK(later_row.find("fri 9 jan  18:30") != std::string::npos);
  CHECK(later_row.find("premiere") != std::string::npos);
}

TEST_CASE("Calendar: a click selects a show, a double-click opens it") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  app.view = View::Schedule;
  app.win = WinSize{80, 12, 0, 0};
  const std::int64_t now = 1'766'232'000;  // Sat 2025-12-20 12:00 UTC
  for (int i = 0; i < 8; ++i) {
    Show s;
    s.enrichment.anilist_id = i + 1;
    s.enrichment.title_romaji = "Show " + std::to_string(i + 1);
    s.enrichment.next_airing_at = now + (i + 1) * 43200;  // two a day.
    s.enrichment.next_airing_episode = 2;
    s.list_status = ListStatus::Watching;
    app.schedule.rows.push_back(s);
  }
  app.clock_epoch_secs = now;
  app.schedule.rebuild(now);

  auto row_of = [&](std::string_view needle) {
    CellBuffer buf;
    draw(app, buf);
    for (int y = 0; y < buf.height(); ++y) {
      std::string s;
      for (int x = 0; x < buf.width(); ++x) s += static_cast<char>(buf.at(x, y).glyph & 0x7F);
      if (s.find(needle) != std::string::npos) return y;
    }
    return -1;
  };
  const auto press_at = [&](int x, int y) {
    MouseEvent m;
    m.kind = MouseEvent::Kind::Press;
    m.button = MouseEvent::Button::Left;
    m.x = x;
    m.y = y;
    tick(app, Event{m});
  };
  const auto selected = [&] { return app.schedule.selected()->enrichment.anilist_id; };

  const int second = row_of("Show 2");
  REQUIRE(second > 0);
  press_at(12, second);
  CHECK(selected() == 2);
  CHECK(app.view == View::Schedule);

  // A day header, its rule, the edges and the bottom bar are no row.
  const int header = row_of("sun 21 dec");
  REQUIRE(header > 0);
  press_at(12, header);
  press_at(12, header + 1);
  press_at(0, second);
  press_at(79, second);
  press_at(12, 11);
  CHECK(selected() == 2);

  // Scrolled down, the row under the pointer is still the one that answers.
  for (int i = 0; i < 20; ++i) tick(app, Event{KeyEvent{U'j', KeyEvent::Special::None, false}});
  REQUIRE(app.schedule.scroll > 0);
  const int seventh = row_of("Show 7");
  REQUIRE(seventh > 0);
  press_at(12, seventh);
  CHECK(selected() == 7);
  press_at(12, seventh);
  CHECK(app.view == View::Detail);
  CHECK(app.detail_origin == View::Schedule);

  tick(app, Event{KeyEvent{0, KeyEvent::Special::Escape, false}});
  CHECK(app.view == View::Schedule);
  CHECK(selected() == 7);
}

TEST_CASE("Browse P adds the selected row to the watchlist (05 §4)") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  h->app.catalog.push_back(row_for(77, "Planned From Browse"));
  h->app.list_cursor = 0;
  tick(h->app, Event{press(U'P')});
  auto g = h->store.get_show(77);
  REQUIRE(g.has_value());
  REQUIRE(g->has_value());
  CHECK((*g)->list_status == ListStatus::Planning);
  // And the Browse detail pane is untouched (add, not open).
  CHECK(h->app.view == View::Browse);
}

TEST_CASE("search pagination: page 2 appends and keeps cursor; out-of-order drops") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.search_query = "frieren";
  tick(h->app, Event{SearchDone{{row_for(1, "A"), row_for(2, "B")},
                                "frieren", 1, /*has_next=*/true}});
  CHECK(h->app.catalog.size() == 2);
  CHECK(h->app.search_answered == "frieren");
  CHECK(h->app.search_has_next);
  h->app.list_cursor = 1;

  tick(h->app, Event{SearchDone{{row_for(3, "C"), row_for(4, "D")},
                                "frieren", 2, /*has_next=*/false}});
  CHECK(h->app.catalog.size() == 4);       // appended.
  CHECK(h->app.list_cursor == 1);          // cursor kept (05 §16).
  CHECK_FALSE(h->app.search_has_next);
  CHECK(h->app.search_page == 2);

  // Out-of-order page: dropped whole.
  tick(h->app, Event{SearchDone{{row_for(9, "X")}, "frieren", 4, true}});
  CHECK(h->app.catalog.size() == 4);

  // Applied rows landed in catalog_cache (04 §10 nulls-only merge rides it).
  auto hit = h->store.get_catalog(3);
  REQUIRE(hit.has_value());
  CHECK(hit->has_value());
}

TEST_CASE("search failure raises the persistent AniList topic; an applied answer clears it") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.search_query = "frieren";
  tick(h->app, Event{SearchError{ProviderError{}, "frieren"}});
  bool has_topic = false;
  for (const Toast& t : h->app.toasts.visible()) {
    if (t.topic == "anilist" && t.persistent) has_topic = true;
  }
  CHECK(has_topic);

  tick(h->app, Event{SearchDone{{row_for(1, "A")}, "frieren", 1, false}});
  for (const Toast& t : h->app.toasts.visible()) CHECK(t.topic != "anilist");
}

TEST_CASE("browse g/G jump list ends; grid consumes on a detail surface (05 §1.1)") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  for (int i = 0; i < 40; ++i) h->app.catalog.push_back(row_for(i + 1, "Row"));
  tick(h->app, Event{press(U'G')});
  CHECK(h->app.list_cursor == 39);
  CHECK(h->app.browse_scroll > 0);  // scrolled into view (21 content rows).
  tick(h->app, Event{press(U'g')});
  CHECK(h->app.list_cursor == 0);
  CHECK(h->app.browse_scroll == 0);

  // A focused grid consumes the jump instead of the list.
  h->app.pane = Pane::Detail;
  h->app.episode.episodes = {"1", "2", "3"};
  h->app.episode.cursor = 1;
  tick(h->app, Event{press(U'G')});
  CHECK(h->app.episode.cursor == 2);
  CHECK(h->app.list_cursor == 0);  // list untouched.
}

// --- P33: episode-grid arrow/hjkl navigation --------------------------------
// Inside the focused grid, j/k hop a visual row (per_row from
// the grid geometry, clamped) instead of the flat +/-1 the list panes use;
// h/l step the cursor left/right one cell. Everywhere else (list panes,
// Discover) keeps its existing bindings untouched.

TEST_CASE("episode grid: j/k step one visual row (per_row), not a flat +-1") {
  auto h = HistoryHarness::make();
  h->app.pane = Pane::Detail;
  // win.cols == 100 -> pane_split(100).detail_w == 57 -> per_row == 57/5 == 11.
  REQUIRE(detail::episode_grid_per_row(h->app) == 11);
  for (int i = 0; i < 30; ++i) h->app.episode.episodes.push_back(std::to_string(i));
  h->app.episode.cursor = 0;

  tick(h->app, Event{press(U'j')});
  CHECK(h->app.episode.cursor == 11);
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.episode.cursor == 22);
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.episode.cursor == 29);  // clamped at the last cell, not wrapped.

  tick(h->app, Event{press(U'k')});
  CHECK(h->app.episode.cursor == 18);
  h->app.episode.cursor = 5;
  tick(h->app, Event{press(U'k')});
  CHECK(h->app.episode.cursor == 0);  // clamped at 0, not negative.
}

TEST_CASE("episode grid: h/l step the cursor one cell left/right") {
  auto h = HistoryHarness::make();
  h->app.pane = Pane::Detail;
  h->app.episode.episodes = {"1", "2", "3"};
  h->app.episode.cursor = 1;

  tick(h->app, Event{press(U'l')});
  CHECK(h->app.episode.cursor == 2);
  tick(h->app, Event{press(U'l')});
  CHECK(h->app.episode.cursor == 2);  // clamped: no wrap past the last cell.

  tick(h->app, Event{press(U'h')});
  CHECK(h->app.episode.cursor == 1);
  CHECK(h->app.pane == Pane::Detail);  // h stayed in the grid: no demote.
  tick(h->app, Event{press(U'h')});
  CHECK(h->app.episode.cursor == 0);
  tick(h->app, Event{press(U'h')});
  CHECK(h->app.episode.cursor == 0);  // clamped at 0.
  CHECK(h->app.pane == Pane::Detail);  // still no "back to list" — Esc/space own that.
}

TEST_CASE("episode grid: h/j/k/l outside the grid keep their non-grid bindings") {
  auto h = HistoryHarness::make();
  h->add(1, "Show", 12);
  h->add(2, "Other", 12);
  h->reload();
  REQUIRE(h->app.pane == Pane::List);
  h->app.episode.episodes = {"1", "2", "3"};  // stale grid state from a prior open.
  h->app.episode.cursor = 1;

  // List pane: j/k move the row cursor, h/l are list-pane bindings — the
  // episode cursor must not move.
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.episode.cursor == 1);  // untouched.
  tick(h->app, Event{press(U'h')});
  CHECK(h->app.episode.cursor == 1);  // untouched.

  // Discover: h/l cycle the axis, not the (irrelevant, unfetched) grid.
  h->app.view = View::Discover;
  tick(h->app, Event{press(U'l')});
  CHECK(h->app.episode.cursor == 1);  // untouched.
}

TEST_CASE("resume landing fires once on the first real geometry (05 §10.6)") {
  auto h = HistoryHarness::make();
  h->add(5, "Resumed", 12);
  // A played row: record a finish so first_played() finds it.
  REQUIRE(h->store.record_finish(5, Translation::Sub, "1", 1, 96.0, 100.0,
                                 std::nullopt, 500)
              .has_value());
  h->reload();
  h->app.resume_pending = true;  // run() arms this under landing=last_watched.
  tick(h->app, Event{Resize{100, 24, 0, 0}});
  CHECK_FALSE(h->app.resume_pending);       // one-shot.
  CHECK(h->app.view == View::History);
  CHECK(h->app.pane == Pane::Detail);       // two-pane: in-pane grid, no zoom.

  // Narrow variant drills into the zoom instead.
  auto n = HistoryHarness::make();
  n->add(6, "Narrow Resume", 12);
  REQUIRE(n->store.record_finish(6, Translation::Sub, "1", 1, 96.0, 100.0,
                                 std::nullopt, 500)
              .has_value());
  n->reload();
  n->app.resume_pending = true;
  tick(n->app, Event{Resize{50, 24, 0, 0}});
  CHECK(n->app.view == View::Detail);
  CHECK(n->app.detail_origin == View::History);
}

TEST_CASE("season chips: kanji cour form, absent-not-empty, english fallback") {
  // chrome.rs cour_chip_matches_anilist_seasons, ported.
  CHECK(cour_chip(Cour{Season::Winter, 2026}, true) == "\xE5\x86\xAC 2026");
  CHECK(cour_chip(Cour{Season::Fall, 2025}, false) == "Autumn 2025");
  CHECK(season_chip(Season::Summer, 2024, true) ==
        std::optional<std::string>("\xE5\xA4\x8F 2024"));
  CHECK(season_chip(std::nullopt, 2024, true) == std::nullopt);   // no season.
  CHECK(season_chip(Season::Spring, std::nullopt, true) == std::nullopt);  // no year.
}

// --- P32 mouse (§9): hit-testing + on_mouse dispatch ------------------------

namespace {
Event click(int x, int y) {
  return Event{MouseEvent{MouseEvent::Kind::Press, MouseEvent::Button::Left, x, y}};
}
}  // namespace

TEST_CASE("top_bar_tab_at: spans replay draw_top_bar's walk") {
  using shigoku::tui::detail::top_bar_tab_at;
  // Tabs start at 11 ("SHIGOKU" + glyph + spacing): [B]rowse(8) [H]istory(9)
  // [D]iscover(10) [C]alendar(10) [T]ransfers(11) [S]ettings(10). Set apart
  // by a spaced middle dot (3 cells) when the strip then ends clear of the
  // right edge, by one space otherwise.
  constexpr int kWide = 100;
  CHECK(top_bar_tab_at(10, kWide) == std::nullopt);
  CHECK(top_bar_tab_at(11, kWide) == View::Browse);
  CHECK(top_bar_tab_at(18, kWide) == View::Browse);
  CHECK(top_bar_tab_at(19, kWide) == std::nullopt);  // separator.
  CHECK(top_bar_tab_at(21, kWide) == std::nullopt);
  CHECK(top_bar_tab_at(22, kWide) == View::History);
  CHECK(top_bar_tab_at(30, kWide) == View::History);
  CHECK(top_bar_tab_at(34, kWide) == View::Discover);
  CHECK(top_bar_tab_at(43, kWide) == View::Discover);
  CHECK(top_bar_tab_at(47, kWide) == View::Schedule);
  CHECK(top_bar_tab_at(56, kWide) == View::Schedule);
  CHECK(top_bar_tab_at(59, kWide) == std::nullopt);
  CHECK(top_bar_tab_at(60, kWide) == View::Transfers);
  CHECK(top_bar_tab_at(70, kWide) == View::Transfers);  // last char: 11 wide from 60.
  CHECK(top_bar_tab_at(71, kWide) == std::nullopt);
  CHECK(top_bar_tab_at(74, kWide) == View::Settings);
  CHECK(top_bar_tab_at(83, kWide) == View::Settings);
  CHECK(top_bar_tab_at(84, kWide) == std::nullopt);  // past the last tab.

  constexpr int kNarrow = 80;
  CHECK(top_bar_tab_at(10, kNarrow) == std::nullopt);
  CHECK(top_bar_tab_at(11, kNarrow) == View::Browse);
  CHECK(top_bar_tab_at(18, kNarrow) == View::Browse);
  CHECK(top_bar_tab_at(19, kNarrow) == std::nullopt);  // the one-space gap.
  CHECK(top_bar_tab_at(20, kNarrow) == View::History);
  CHECK(top_bar_tab_at(28, kNarrow) == View::History);
  CHECK(top_bar_tab_at(29, kNarrow) == std::nullopt);
  CHECK(top_bar_tab_at(30, kNarrow) == View::Discover);
  CHECK(top_bar_tab_at(39, kNarrow) == View::Discover);
  CHECK(top_bar_tab_at(41, kNarrow) == View::Schedule);
  CHECK(top_bar_tab_at(50, kNarrow) == View::Schedule);
  CHECK(top_bar_tab_at(52, kNarrow) == View::Transfers);
  CHECK(top_bar_tab_at(62, kNarrow) == View::Transfers);
  CHECK(top_bar_tab_at(63, kNarrow) == std::nullopt);
  CHECK(top_bar_tab_at(64, kNarrow) == View::Settings);
  CHECK(top_bar_tab_at(73, kNarrow) == View::Settings);
  CHECK(top_bar_tab_at(74, kNarrow) == std::nullopt);

  // The dotted strip ends at column 84 and must stay clear of the last three
  // cells: 87 columns take it, 86 do not.
  CHECK(top_bar_tab_at(20, 87) == std::nullopt);
  CHECK(top_bar_tab_at(74, 87) == View::Settings);
  CHECK(top_bar_tab_at(20, 86) == View::History);
  CHECK(top_bar_tab_at(74, 86) == std::nullopt);

  // The strip is drawn where the hit-test looks.
  App app;
  CellBuffer buf;
  app.win = WinSize{kWide, 24, 0, 0};
  draw(app, buf);
  CHECK(buf.at(20, 0).glyph == U'\xB7');
  CHECK(buf.at(60, 0).glyph == U'[');
  CHECK(buf.at(61, 0).glyph == U'T');
  CHECK(buf.at(74, 0).glyph == U'[');
  CHECK(buf.at(75, 0).glyph == U'S');
  app.win = WinSize{kNarrow, 24, 0, 0};
  draw(app, buf);
  CHECK(buf.at(19, 0).glyph == U' ');
  CHECK(buf.at(20, 0).glyph == U'[');
  CHECK(buf.at(52, 0).glyph == U'[');
  CHECK(buf.at(53, 0).glyph == U'T');
  CHECK(buf.at(64, 0).glyph == U'[');
  CHECK(buf.at(65, 0).glyph == U'S');
}

TEST_CASE("mouse: top-bar tab click rides the view-letter key path") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  tick(h->app, click(23, 0));  // inside [H]istory.
  CHECK(h->app.view == View::History);
  tick(h->app, click(12, 0));  // inside [B]rowse.
  CHECK(h->app.view == View::Browse);
  tick(h->app, click(20, 0));  // separator: no-op.
  CHECK(h->app.view == View::Browse);
}

TEST_CASE("mouse: Browse click selects, double-click opens the detail pane") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  for (int i = 0; i < 5; ++i) h->app.catalog.push_back(row_for(i + 1, "Row"));

  tick(h->app, click(3, 4));  // content row y=4 → catalog index 2 (y0=2).
  CHECK(h->app.list_cursor == 2);
  CHECK(h->app.pane == Pane::List);

  // Second press on the same cell within the window: the view's Enter.
  tick(h->app, click(3, 4));
  CHECK(h->app.pane == Pane::Detail);
  CHECK(h->app.episode.for_id == 3);  // open_detail engaged the selected row.
}

TEST_CASE("mouse: a moved or late second click never doubles") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  for (int i = 0; i < 5; ++i) h->app.catalog.push_back(row_for(i + 1, "Row"));

  tick(h->app, click(3, 2));
  tick(h->app, click(3, 3));  // different row: select only.
  CHECK(h->app.list_cursor == 1);
  CHECK(h->app.pane == Pane::List);

  // Same cell but outside the 400ms window: select only.
  h->app.tick_count += kDoubleClickTicks + 1;
  tick(h->app, click(3, 3));
  CHECK(h->app.pane == Pane::List);
}

TEST_CASE("mouse: inert while the search bar is armed, cancels an armed confirm") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  for (int i = 0; i < 3; ++i) h->app.catalog.push_back(row_for(i + 1, "Row"));
  h->app.bar = BarMode::Search;
  tick(h->app, click(3, 3));
  CHECK(h->app.list_cursor == 0);  // P32 ledger: mouse OFF while `/` is live.
  h->app.bar = BarMode::Idle;

  // Armed hard-delete: a click is the "anything else cancels" arm (§6.5).
  h->app.confirm_delete = 42;
  tick(h->app, click(3, 3));
  CHECK_FALSE(h->app.confirm_delete.has_value());
  CHECK(h->app.list_cursor == 0);  // the cancel consumed the click.
}

namespace {
Event wheel(bool up, int x, int y) {
  return Event{MouseEvent{up ? MouseEvent::Kind::WheelUp : MouseEvent::Kind::WheelDown,
                          MouseEvent::Button::None, x, y}};
}
}  // namespace

TEST_CASE("mouse: wheel aliases the view's Up/Down — Settings rows move") {
  auto h = HistoryHarness::make();
  h->app.view = View::Settings;
  CHECK(h->app.settings.cursor() == 0);
  tick(h->app, wheel(false, 10, 5));
  CHECK(h->app.settings.cursor() == 1);
  tick(h->app, wheel(false, 10, 5));
  CHECK(h->app.settings.cursor() == 2);
  tick(h->app, wheel(true, 10, 5));
  CHECK(h->app.settings.cursor() == 1);
}

TEST_CASE("mouse: wheel scrolls the Browse list and respects the input gates") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  for (int i = 0; i < 5; ++i) h->app.catalog.push_back(row_for(i + 1, "Row"));

  tick(h->app, wheel(false, 3, 3));  // position-blind: aliases Down.
  CHECK(h->app.list_cursor == 1);
  tick(h->app, wheel(true, 3, 3));
  CHECK(h->app.list_cursor == 0);

  // Armed search bar owns input — a notch must not move the list under it.
  h->app.bar = BarMode::Search;
  tick(h->app, wheel(false, 3, 3));
  CHECK(h->app.list_cursor == 0);
  h->app.bar = BarMode::Idle;

  // Wheel traffic between clicks leaves the double-click machinery intact.
  tick(h->app, click(3, 3));         // select row 1, arm the double.
  tick(h->app, wheel(false, 3, 3));  // notch moves the cursor off the row...
  CHECK(h->app.list_cursor == 2);
  tick(h->app, click(3, 3));  // ...so this click re-selects (not a double),
  CHECK(h->app.list_cursor == 1);
  CHECK(h->app.pane == Pane::List);
  tick(h->app, click(3, 3));  // and the next one doubles: Enter → detail.
  CHECK(h->app.pane == Pane::Detail);
}

TEST_CASE("frame chrome: row 1 is a spacer, content starts at kContentY0 (frame_rows)") {
  // layout.rs frame_rows: top bar, spacer, content, bottom bar. The spacer
  // is the visual separation the top bar owes the content (and the cover).
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  for (int i = 0; i < 3; ++i) h->app.catalog.push_back(row_for(i + 1, "Row"));
  CellBuffer buf;
  draw(h->app, buf);
  for (int x = 0; x < buf.width(); ++x) CHECK(buf.at(x, 1).glyph == U' ');
  bool content_on_origin = false;
  for (int x = 0; x < buf.width(); ++x) {
    if (buf.at(x, kContentY0).glyph != U' ') content_on_origin = true;
  }
  CHECK(content_on_origin);  // the first list row renders on the origin row.
}

TEST_CASE("zoom cover scales with the canvas: gallery floor, half-height growth") {
  auto h = HistoryHarness::make();
  CatalogRow row = row_for(7, "Poster");
  row.meta.cover_url = "https://c/poster.jpg";
  h->app.catalog.push_back(row);
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.cover_caps.cell = CellPx{9, 20};

  // 40-row frame: content_h = 37, growth target 37/2 = 18 rows → 26 cols wide
  // (poster_cols), rows re-derived from the 2:3 aspect = 17.
  h->app.win = WinSize{100, 40, 0, 0};
  const Rect grown = detail::cover_rect(h->app);
  CHECK(grown.x == 2);
  CHECK(grown.y == kContentY0);
  CHECK(grown.w == 26);
  CHECK(grown.h == 17);

  // 24-row frame: the growth target (content_h/2 = 10) falls under the
  // gallery-card floor — the tier box holds, same as the pre-§9 behavior.
  h->app.win = WinSize{100, 24, 0, 0};
  const Rect floor = detail::cover_rect(h->app);
  CHECK(floor.w == 20);
  CHECK(floor.h == 13);
}

TEST_CASE("wrap_text: display-column word wrap (zoom synopsis)") {
  using shigoku::tui::detail::wrap_text;
  const auto lines = wrap_text("alpha beta gamma", 10);
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == "alpha beta");  // exactly 10 columns fits.
  CHECK(lines[1] == "gamma");

  // A word wider than the box hard-breaks on a codepoint boundary.
  const auto hard = wrap_text("abcdefghijkl", 5);
  REQUIRE(hard.size() == 3);
  CHECK(hard[0] == "abcde");
  CHECK(hard[1] == "fghij");
  CHECK(hard[2] == "kl");

  // Wide glyphs budget 2 columns: 4 kana at 4 cols = 2 per line.
  const auto cjk = wrap_text("\xE3\x81\x82\xE3\x81\x82 \xE3\x81\x82\xE3\x81\x82", 4);
  REQUIRE(cjk.size() == 2);
  CHECK(cjk[0] == "\xE3\x81\x82\xE3\x81\x82");

  // Space runs collapse; empty/blank input wraps to nothing.
  CHECK(wrap_text("a  b", 10) == std::vector<std::string>{"a b"});
  CHECK(wrap_text("", 10).empty());
  CHECK(wrap_text("   ", 10).empty());
}

TEST_CASE("synopsis renders right of the cover (zoom and two-pane alike)") {
  auto h = HistoryHarness::make();
  CatalogRow row = row_for(7, "Poster");
  row.meta.cover_url = "https://c/poster.jpg";
  row.meta.description = "An epic tale of terminals and posters, told here.";
  h->app.catalog.push_back(row);
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.cover_caps.cell = CellPx{9, 20};
  h->app.win = WinSize{100, 40, 0, 0};

  CellBuffer buf;
  draw(h->app, buf);
  auto row_text = [&](int y) {
    std::string s;
    for (int x = 0; x < buf.width(); ++x) s += static_cast<char>(buf.at(x, y).glyph & 0x7F);
    return s;
  };
  // The scaled cover spans x=[2,28); the panel opens on the cover's top row,
  // clear of the poster box, body wrapped beneath the header.
  const std::string top = row_text(kContentY0);
  const std::size_t at = top.find("Synopsis");
  REQUIRE(at != std::string::npos);
  CHECK(at >= 28u);
  CHECK(row_text(kContentY0 + 1).find("An epic tale") != std::string::npos);

  // No description → the region stays blank (no orphaned header).
  h->app.catalog[0].meta.description = std::nullopt;
  draw(h->app, buf);
  CHECK(row_text(kContentY0).find("Synopsis") == std::string::npos);
  h->app.catalog[0].meta.description = "back";

  // The two-pane Browse detail pane carries the panel too
  // (every selection shows its synopsis, like the manga app).
  h->app.view = View::Browse;
  h->app.pane = Pane::Detail;
  draw(h->app, buf);
  bool saw = false;
  for (int y = 0; y < 40; ++y) {
    if (row_text(y).find("Synopsis") != std::string::npos) saw = true;
  }
  CHECK(saw);
}

TEST_CASE("Esc walks back to the previous view, never forward again") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;

  // Browse → Discover, Esc returns; a second Esc is inert (the slot popped).
  tick(h->app, Event{press(U'D')});
  REQUIRE(h->app.view == View::Discover);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Browse);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Browse);  // never forward again.

  // Settings falls through its own key handler to the same back-walk, and
  // the pop rides the letter path (persist-on-leave semantics included).
  tick(h->app, Event{press(U'S')});
  REQUIRE(h->app.view == View::Settings);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Browse);

  // Two hops are two steps back: B → D → S, then D, then B.
  tick(h->app, Event{press(U'D')});
  tick(h->app, Event{press(U'S')});
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Discover);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Browse);
}

// --- P34 `s` score prompt: dispatch coverage (review follow-up) -------------

namespace {
Event ch(char32_t c) { return Event{KeyEvent{c, KeyEvent::Special::None, false}}; }
Event special(KeyEvent::Special s) { return Event{KeyEvent{0, s, false}}; }
}  // namespace

TEST_CASE("score prompt: s opens pre-filled, Enter commits and reloads") {
  auto h = HistoryHarness::make();
  h->add(1, "Alpha", 12);
  REQUIRE(h->store.set_user_score(1, 75).has_value());
  h->reload();
  REQUIRE(h->app.history.count() == 1);

  tick(h->app, ch(U's'));
  CHECK(h->app.bar == BarMode::Score);
  CHECK(h->app.score_input == "7.5");  // pre-filled, trailing zeros trimmed.

  for (int i = 0; i < 3; ++i) tick(h->app, special(KeyEvent::Special::Backspace));
  tick(h->app, ch(U'9'));
  tick(h->app, special(KeyEvent::Special::Enter));
  CHECK(h->app.bar == BarMode::Idle);
  auto g = h->store.get_show(1);
  REQUIRE(g->has_value());
  REQUIRE((*g)->user_score.has_value());
  CHECK(*(*g)->user_score == 90);
}

TEST_CASE("score prompt: Esc cancels, keystroke filter holds, empty clears") {
  auto h = HistoryHarness::make();
  h->add(1, "Alpha", 12);
  REQUIRE(h->store.set_user_score(1, 60).has_value());
  h->reload();

  // Esc: no write.
  tick(h->app, ch(U's'));
  tick(h->app, ch(U'9'));
  tick(h->app, special(KeyEvent::Special::Escape));
  CHECK(h->app.bar == BarMode::Idle);
  {
    auto g = h->store.get_show(1);
    CHECK(*(*g)->user_score == 60);
  }

  // Per-keystroke filter: digits + one '.' only.
  tick(h->app, ch(U's'));
  CHECK(h->app.score_input == "6");
  tick(h->app, ch(U'x'));  // rejected.
  tick(h->app, ch(U'.'));
  tick(h->app, ch(U'.'));  // second dot rejected.
  tick(h->app, ch(U'5'));
  CHECK(h->app.score_input == "6.5");
  tick(h->app, special(KeyEvent::Special::Escape));

  // Empty input clears the score.
  tick(h->app, ch(U's'));
  while (!h->app.score_input.empty()) tick(h->app, special(KeyEvent::Special::Backspace));
  tick(h->app, special(KeyEvent::Special::Enter));
  {
    auto g = h->store.get_show(1);
    CHECK_FALSE((*g)->user_score.has_value());
  }
}

TEST_CASE("mouse: inert while the score prompt is armed") {
  // A mid-prompt click would silently retarget the commit — Enter re-reads
  // the selected row — so the mouse must be dead until the prompt resolves
  // (the same P32 ledger rule as the `/` search bar).
  auto h = HistoryHarness::make();
  h->add(1, "Alpha", 12);
  h->add(2, "Beta", 12);
  h->reload();
  REQUIRE(h->app.history.count() == 2);
  CHECK(h->app.history.cursor == 0);

  tick(h->app, ch(U's'));
  REQUIRE(h->app.bar == BarMode::Score);
  tick(h->app, ch(U'9'));
  tick(h->app, click(3, 6));  // the second entry's title row (see below).
  CHECK(h->app.history.cursor == 0);  // swallowed: the commit target held.
  tick(h->app, special(KeyEvent::Special::Enter));

  auto a = h->store.get_show(1);
  auto b = h->store.get_show(2);
  REQUIRE((*a)->user_score.has_value());
  CHECK(*(*a)->user_score == 90);
  CHECK_FALSE((*b)->user_score.has_value());
}

TEST_CASE("mouse: History click selects by ord; double-click opens detail") {
  auto h = HistoryHarness::make();
  h->add(1, "Alpha", 12);
  h->add(2, "Beta", 12);
  h->reload();
  REQUIRE(h->app.history.count() == 2);
  // One group: Header(0) Rule(1) Title0(2) Bar0(3) Title1(4) Bar1(5) → the
  // second entry's title row renders at y = 2 + 4.
  tick(h->app, click(3, 6));
  CHECK(h->app.history.cursor == 1);
  CHECK(h->app.pane == Pane::List);
  tick(h->app, click(3, 6));  // double: Enter → in-pane detail (wide).
  CHECK(h->app.pane == Pane::Detail);
}

TEST_CASE("mouse: Settings row click moves the cursor; double-click edits") {
  auto h = HistoryHarness::make();
  h->app.view = View::Settings;
  // Layout: Header(0) Rule(1) rows 0..5 at lines 2..7 → row 2 renders at y=6.
  tick(h->app, click(10, 6));
  CHECK(h->app.settings.cursor() == 2);
  // player path (row 1, a Text row) at y=5: select, then double-click to edit.
  tick(h->app, click(10, 5));
  CHECK(h->app.settings.cursor() == 1);
  CHECK_FALSE(h->app.settings.editing());
  tick(h->app, click(10, 5));
  CHECK(h->app.settings.editing());  // Enter on a Text row (05 §13).
}

TEST_CASE("mouse: Discover axis tab and card clicks select") {
  auto h = HistoryHarness::make();
  h->app.view = View::Discover;
  // Axis bar spans: "[1] Trending"(12) at x=2 · "[2] Popular"(11) at x=17,
  // on the content origin row (y=2).
  tick(h->app, click(18, 2));
  CHECK(h->app.discover.axis() == DiscoverAxis::Popular);
  tick(h->app, click(3, 2));
  CHECK(h->app.discover.axis() == DiscoverAxis::Trending);

  // Feed six cards into the active slot, then click card 1's cover rect.
  std::vector<CatalogRow> rows;
  for (int i = 0; i < 6; ++i) rows.push_back(row_for(100 + i, "Card"));
  h->app.discover.on_feed(DiscoverAxis::Trending, 1, rows, /*has_next=*/false,
                          nullptr, 500, h->app.discover.filter_gen());
  const GridGeo geo = grid_geo(100, 21, h->app.cover_caps.cell);
  const Rect r1 = card_cover_rect(geo, 1, 0, 2, 4, 100, 23);
  REQUIRE_FALSE(r1.empty());
  tick(h->app, click(r1.x + 1, r1.y));
  CHECK(h->app.discover.slot().cursor == 1);
  // The caption rows under the cover belong to the same card.
  tick(h->app, click(r1.x, r1.y + r1.h + 1));
  CHECK(h->app.discover.slot().cursor == 1);
}

TEST_CASE("mouse: episode cells hit-test against the drawn grid and select") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::Detail;
  h->app.catalog.push_back(row_for(7, "Gridded"));
  h->app.episode.for_id = 7;
  h->app.episode.fetched = true;
  h->app.episode.provider_id = "gridded";
  for (int i = 1; i <= 8; ++i) h->app.episode.episodes.push_back(std::to_string(i));

  // Collect every cell's origin by scanning the content region.
  std::vector<std::pair<int, int>> origin(8, {-1, -1});
  for (int y = 1; y < 23; ++y) {
    for (int x = 0; x < 100; ++x) {
      if (const auto c = shigoku::tui::detail::episode_cell_at(h->app, x, y);
          c.has_value() && origin[*c].first < 0) {
        origin[*c] = {x, y};
      }
    }
  }
  for (const auto& [ox, oy] : origin) REQUIRE(ox >= 0);  // all 8 cells on screen.

  // Draw-oracle: each cell origin renders its "[label]" bracket.
  CellBuffer buf;
  draw(h->app, buf);
  for (const auto& [ox, oy] : origin) CHECK(buf.at(ox, oy).glyph == U'[');

  // Click cell 5: cursor follows, focus stays on the detail surface.
  tick(h->app, click(origin[5].first, origin[5].second));
  CHECK(h->app.episode.cursor == 5);
  CHECK(h->app.pane == Pane::Detail);

  // Click a list row: focus returns to the list (focus follows the click).
  tick(h->app, click(3, 2));
  CHECK(h->app.pane == Pane::List);
  CHECK(h->app.list_cursor == 0);
}

// --- P36: detail zoom `c` section (characters + recommendations) -----------

namespace {
CharactersAndRecommendations sample_char_recs() {
  CharactersAndRecommendations cr;
  cr.characters.push_back(CharacterEntry{"Frieren", "MAIN", std::string("Atsumi Tanezaki"),
                                         176754,
                                         std::string("https://example.com/c/176754.png")});
  cr.characters.push_back(CharacterEntry{"Sein", "SUPPORTING", std::nullopt});  // no id: no page.
  cr.recommendations.push_back(row_for(101922, "Kimetsu no Yaiba").meta);
  cr.recommendations.push_back(row_for(21, "One Piece").meta);
  return cr;
}
}  // namespace

TEST_CASE("c toggles the zoom section visible/hidden and always drops focus on hide") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;

  CHECK_FALSE(h->app.char_recs.visible);
  tick(h->app, Event{press(U'c')});
  CHECK(h->app.char_recs.visible);

  h->app.char_recs.focused = true;  // simulate a prior Tab into the section.
  tick(h->app, Event{press(U'c')});  // hide again.
  CHECK_FALSE(h->app.char_recs.visible);
  CHECK_FALSE(h->app.char_recs.focused);  // re-opening must always land on the grid.
}

TEST_CASE("History-list c still transitions status; disjoint from the zoom toggle") {
  auto h = HistoryHarness::make();
  h->add(9, "Show", 12);
  h->reload();
  REQUIRE(h->app.view == View::History);
  tick(h->app, Event{press(U'c')});
  auto g = h->store.get_show(9);
  REQUIRE(g->has_value());
  CHECK((*g)->list_status == ListStatus::Completed);
  CHECK_FALSE(h->app.char_recs.visible);  // untouched: not the Detail zoom.
}

TEST_CASE("CharactersRecsDone/Null/Failed: session-cached only, stale answers dropped") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.char_recs.visible = true;
  h->app.char_recs.for_id = 700;
  h->app.char_recs.loading = true;

  tick(h->app, Event{CharactersRecsDone{700, sample_char_recs()}});
  CHECK_FALSE(h->app.char_recs.loading);
  CHECK(h->app.char_recs.fetched);
  CHECK_FALSE(h->app.char_recs.failed);
  CHECK(h->app.char_recs.data.characters.size() == 2);
  CHECK(h->app.char_recs.data.recommendations.size() == 2);
  // Session-cached only: no store row exists for a recommendation yet.
  CHECK_FALSE(h->store.get_catalog(101922)->has_value());

  // A stale answer for a show the zoom has since left is dropped WHOLE —
  // including its loading clear: when a fetch is out for the current show,
  // `loading` belongs to IT, and a stale answer unlatching the single-flight
  // let the reconciler spawn a duplicate (P36 review).
  h->app.char_recs.loading = true;
  tick(h->app, Event{CharactersRecsFailed{999}});
  CHECK(h->app.char_recs.loading);       // survives: it guards the live fetch.
  CHECK_FALSE(h->app.char_recs.failed);  // the stale for_id=999 answer is dropped.
  CHECK(h->app.char_recs.fetched);       // the real for_id=700 answer stands.

  tick(h->app, Event{CharactersRecsNull{700}});
  CHECK(h->app.char_recs.fetched);
  CHECK(h->app.char_recs.data.characters.empty());  // Null clears to an empty answer.

  h->app.char_recs.loading = true;
  tick(h->app, Event{CharactersRecsFailed{700}});
  CHECK(h->app.char_recs.failed);
  bool has_anilist_toast = false;
  for (const Toast& t : h->app.toasts.visible()) {
    if (t.topic == "anilist" && t.persistent) has_anilist_toast = true;
  }
  CHECK(has_anilist_toast);
}

TEST_CASE("reconcile_char_recs: zoom-only, failed is terminal, c re-open retries") {
  // The first test to actually WIRE deps.char_recs (P36 review found the
  // reconciler had zero coverage): a counting fetch fn + a live queue, so
  // the spawn gating is observed end-to-end.
  auto h = HistoryHarness::make();
  EventQueue queue;
  auto calls = std::make_shared<std::atomic<int>>(0);
  h->deps.char_recs = [calls](std::int64_t, std::optional<std::int64_t>)
      -> Result<std::optional<CharactersAndRecommendations>, ProviderError> {
    calls->fetch_add(1);
    return err(ProviderError::network());
  };
  h->app.queue = &queue;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;

  // Drain the queue until the worker's answer lands (bounded), proving the
  // detached thread finished before the harness leaves scope.
  auto pump_one = [&]() -> std::optional<Event> {
    for (int i = 0; i < 50; ++i) {  // <= ~5s of 100ms waits; real case: one.
      if (auto ev = queue.wait_next(); ev.has_value()) return ev;
    }
    return std::nullopt;
  };

  // visible=true outside the Detail zoom: NO fetch — the section neither
  // renders nor spends network there (the review's per-cursor-move POST bug).
  h->app.view = View::Browse;
  h->app.char_recs.visible = true;
  tick(h->app, Event{Tick{}});
  CHECK(calls->load() == 0);
  CHECK_FALSE(h->app.char_recs.loading);

  // In the zoom: exactly one fetch spawns; its failure lands as terminal.
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  tick(h->app, Event{Tick{}});
  CHECK(h->app.char_recs.loading);
  auto ev = pump_one();
  REQUIRE(ev.has_value());
  tick(h->app, *ev);  // CharactersRecsFailed{700}.
  CHECK(h->app.char_recs.failed);
  CHECK(calls->load() == 1);

  // failed is TERMINAL: further ticks must not respawn (the review's
  // offline thread+network busy-loop).
  tick(h->app, Event{Tick{}});
  tick(h->app, Event{Tick{}});
  CHECK(calls->load() == 1);

  // `c` close + re-open is the manual retry: failed clears, one new fetch.
  tick(h->app, Event{press(U'c')});
  tick(h->app, Event{press(U'c')});
  tick(h->app, Event{Tick{}});
  CHECK(h->app.char_recs.loading);
  ev = pump_one();
  REQUIRE(ev.has_value());
  tick(h->app, *ev);
  CHECK(calls->load() == 2);
  h->app.queue = nullptr;  // detach before the local queue leaves scope.
}

TEST_CASE("Tab swaps grid/section focus; j/k and Enter route to the focused surface") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.episode.for_id = 700;
  h->app.episode.fetched = true;
  h->app.episode.episodes = {"1", "2", "3"};
  h->app.episode.cursor = 0;
  h->app.char_recs.visible = true;
  h->app.char_recs.fetched = true;
  h->app.char_recs.data = sample_char_recs();

  // Grid-focused (default): j/k move the episode cursor, not the section.
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.char_recs.cursor == 0);

  tick(h->app, Event{special_key(KeyEvent::Special::Tab)});
  CHECK(h->app.char_recs.focused);

  // Section-focused: j/k walk one cursor through the characters and on into
  // the recommendations, clamping at the last row.
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.char_recs.cursor == 1);  // the second character.
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.char_recs.cursor == 2);  // the first recommendation.
  tick(h->app, Event{press(U'j')});
  tick(h->app, Event{press(U'j')});
  CHECK(h->app.char_recs.cursor == 3);  // clamped: 2 characters + 2 recommendations.
  tick(h->app, Event{press(U'k')});
  CHECK(h->app.char_recs.cursor == 2);
  tick(h->app, Event{press(U'g')});
  CHECK(h->app.char_recs.cursor == 0);
  tick(h->app, Event{press(U'G')});
  CHECK(h->app.char_recs.cursor == 3);

  tick(h->app, Event{special_key(KeyEvent::Special::Tab)});
  CHECK_FALSE(h->app.char_recs.focused);  // back to the grid.
}

TEST_CASE("Enter on a focused recommendation promotes it: fresh zoom, zero stale grid state") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  // The OLD show's episode grid: cursor parked mid-grid, provider pinned.
  h->app.episode.for_id = 700;
  h->app.episode.fetched = true;
  h->app.episode.provider_id = "megaplay";
  h->app.episode.episodes = {"1", "2", "3", "4"};
  h->app.episode.cursor = 3;
  h->app.char_recs.visible = true;
  h->app.char_recs.focused = true;
  h->app.char_recs.fetched = true;
  h->app.char_recs.data = sample_char_recs();
  h->app.char_recs.cursor = 2;  // past the two characters: Kimetsu no Yaiba, 101922.

  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});

  // The list the zoom was opened from is not touched: it is what Esc walks
  // back to.
  REQUIRE(h->app.catalog.size() == 1);
  CHECK(h->app.catalog[0].meta.anilist_id == 700);
  CHECK(h->app.list_cursor == 0);
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Browse);
  const Enrichment* shown = shigoku::tui::detail::selected_enrichment(h->app);
  REQUIRE(shown != nullptr);
  CHECK(shown->anilist_id == 101922);

  // catalog_cache upserted (02 L2) so the row survives a promote-and-return.
  auto hit = h->store.get_catalog(101922);
  REQUIRE(hit.has_value());
  CHECK(hit->has_value());

  // Zero provider-identity leakage: the new show's episode grid is a clean
  // slate keyed to 101922, NOT the previous show's provider/cursor/episodes.
  CHECK(h->app.episode.for_id != 700);
  CHECK(h->app.episode.provider_id.empty());
  CHECK(h->app.episode.cursor == 0);
  CHECK(h->app.episode.episodes.empty());

  // The section itself reset: the new zoom opens clean, no leftover focus.
  CHECK_FALSE(h->app.char_recs.visible);
  CHECK_FALSE(h->app.char_recs.focused);
  CHECK_FALSE(h->app.char_recs.fetched);
}

TEST_CASE("zoom section pty-style render: characters/recommendations draw with a live cursor") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.win = WinSize{100, 30, 0, 0};
  h->app.char_recs.visible = true;
  h->app.char_recs.fetched = true;
  h->app.char_recs.data = sample_char_recs();
  h->app.char_recs.focused = true;
  h->app.char_recs.cursor = 3;  // One Piece.

  CellBuffer buf;
  draw(h->app, buf);

  // The section rendered somewhere on screen: its header text is on a row.
  auto row_text = [&](int y) {
    std::string s;
    for (int x = 0; x < buf.width(); ++x) s += static_cast<char>(buf.at(x, y).glyph & 0x7F);
    return s;
  };
  bool saw_characters_header = false, saw_recs_header = false, saw_cursor_glyph = false;
  for (int y = 0; y < buf.height(); ++y) {
    const std::string line = row_text(y);
    if (line.find("Characters") != std::string::npos) saw_characters_header = true;
    if (line.find("Recommendations") != std::string::npos) saw_recs_header = true;
  }
  for (int y = 0; y < buf.height(); ++y) {
    for (int x = 0; x < buf.width(); ++x) {
      if (buf.at(x, y).glyph == U'▸') saw_cursor_glyph = true;  // ▸
    }
  }
  CHECK(saw_characters_header);
  CHECK(saw_recs_header);
  CHECK(saw_cursor_glyph);  // the focused recommendation row drew its cursor mark.
}

// --- character pages ---------------------------------------------------------

namespace {

CharacterDetail sample_character() {
  CharacterDetail d;
  d.id = 176754;
  d.name = "Frieren";
  d.native_name = "フリーレン";
  d.alt_names = {"Frieren the Slayer"};
  d.spoiler_names = {"Secret Name"};
  d.image_url = "https://example.com/c/176754.png";
  d.gender = "Female";
  d.age = "1000+";
  d.favourites = 36091;
  d.description = "An elven mage.\n~!She outlives everyone.!~\n\nSecond paragraph.";
  for (const auto& [id, title] : {std::pair<std::int64_t, const char*>{154587, "Sousou no Frieren"},
                                  {182255, "Sousou no Frieren 2"},
                                  {170068, "Frieren Mini Anime"}}) {
    CharacterAppearance a;
    a.media = row_for(id, title).meta;
    a.role = "MAIN";
    a.va_name = "Atsumi Tanezaki";
    d.appearances.push_back(std::move(a));
  }
  return d;
}

// A zoom over show 700 with the cast list open and focused.
std::unique_ptr<HistoryHarness> zoom_with_cast() {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  h->app.view = View::Detail;
  h->app.episode.for_id = 700;
  h->app.episode.fetched = true;
  h->app.episode.provider_id = "megaplay";
  h->app.episode.episodes = {"1", "2", "3"};
  h->app.char_recs.visible = true;
  h->app.char_recs.focused = true;
  h->app.char_recs.fetched = true;
  h->app.char_recs.for_id = 700;
  h->app.char_recs.data = sample_char_recs();
  return h;
}

// The same zoom with Frieren's page open and answered.
std::unique_ptr<HistoryHarness> zoom_with_character() {
  auto h = zoom_with_cast();
  h->app.character.open = true;
  h->app.character.id = 176754;
  h->app.character.show_id = 700;
  h->app.character.name = "Frieren";
  h->app.character.fetched = true;
  h->app.character.data = sample_character();
  return h;
}

std::string screen_text(const CellBuffer& buf) {
  std::string out;
  for (int y = 0; y < buf.height(); ++y) {
    for (int x = 0; x < buf.width(); ++x) {
      const char32_t g = buf.at(x, y).glyph;
      out += (g >= 0x20 && g < 0x7F) ? static_cast<char>(g) : ' ';
    }
    out += '\n';
  }
  return out;
}

}  // namespace

TEST_CASE("char_recs item lines: characters first, then recommendations") {
  using shigoku::tui::detail::char_recs_item_count;
  using shigoku::tui::detail::char_recs_item_line;
  const CharactersAndRecommendations both = sample_char_recs();
  CHECK(char_recs_item_count(both) == 4);
  CHECK(char_recs_item_line(both, 0) == 1);  // under the Characters header.
  CHECK(char_recs_item_line(both, 1) == 2);
  CHECK(char_recs_item_line(both, 2) == 5);  // blank + Recommendations header between.
  CHECK(char_recs_item_line(both, 3) == 6);

  CharactersAndRecommendations recs_only;
  recs_only.recommendations = both.recommendations;
  CHECK(char_recs_item_line(recs_only, 0) == 1);
  CharactersAndRecommendations chars_only;
  chars_only.characters = both.characters;
  CHECK(char_recs_item_count(chars_only) == 2);
  CHECK(char_recs_item_line(chars_only, 1) == 2);
}

TEST_CASE("Enter on a cast row opens the character page and fetches it once") {
  auto h = zoom_with_cast();
  EventQueue queue;
  auto calls = std::make_shared<std::atomic<int>>(0);
  auto asked = std::make_shared<std::atomic<std::int64_t>>(0);
  h->deps.character = [calls, asked](std::int64_t id)
      -> Result<std::optional<CharacterDetail>, ProviderError> {
    calls->fetch_add(1);
    asked->store(id);
    return std::optional<CharacterDetail>(sample_character());
  };
  h->app.queue = &queue;
  auto pump_one = [&]() -> std::optional<Event> {
    for (int i = 0; i < 50; ++i) {
      if (auto ev = queue.wait_next(); ev.has_value()) return ev;
    }
    return std::nullopt;
  };

  // A row the catalog gave no id has no page: a toast, nothing opens.
  h->app.char_recs.cursor = 1;  // Sein.
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK_FALSE(h->app.character.open);
  CHECK(calls->load() == 0);

  h->app.char_recs.cursor = 0;  // Frieren.
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(h->app.character.open);
  CHECK(h->app.character.id == 176754);
  CHECK(h->app.character.show_id == 700);
  CHECK(h->app.character.name == "Frieren");
  CHECK(h->app.character.show_voice == std::optional<std::string>("Atsumi Tanezaki"));
  CHECK(h->app.character.loading);  // the same tick's reconcile spawned the fetch.
  CHECK(h->app.view == View::Detail);
  CHECK_FALSE(h->app.play.active);  // Enter did not fall through to the grid.

  // The poster slot now asks for the portrait, under an id no show can have.
  const auto target = shigoku::tui::detail::cover_target(h->app);
  REQUIRE(target.has_value());
  CHECK(target->id == kCharacterCoverIdBase + 176754);
  CHECK(target->url == "https://example.com/c/176754.png");

  auto ev = pump_one();
  REQUIRE(ev.has_value());
  tick(h->app, *ev);
  CHECK(asked->load() == 176754);
  CHECK(h->app.character.fetched);
  CHECK_FALSE(h->app.character.loading);
  CHECK(h->app.character.data.appearances.size() == 3);
  tick(h->app, Event{Tick{}});
  tick(h->app, Event{Tick{}});
  CHECK(calls->load() == 1);  // answered: never asked again.

  // Esc closes the page and nothing else: the zoom and its cast list stand.
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK_FALSE(h->app.character.open);
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.char_recs.visible);
  CHECK(h->app.char_recs.cursor == 0);
  const auto back = shigoku::tui::detail::cover_target(h->app);
  CHECK_FALSE(back.has_value());  // row_for has no cover: the show's slot again.
  h->app.queue = nullptr;
}

TEST_CASE("mouse: a click on the cast section takes its focus, a double-click opens the row") {
  auto h = zoom_with_cast();
  h->app.char_recs.focused = false;
  h->deps.character = [](std::int64_t) -> Result<std::optional<CharacterDetail>, ProviderError> {
    return std::optional<CharacterDetail>{};
  };
  // 100x24: the section is the 7 rows above the bottom bar, from y=16 —
  // the Characters header, Frieren, Sein, a blank, the Recommendations
  // header, Kimetsu no Yaiba, One Piece.
  using shigoku::tui::detail::char_recs_item_at;
  CHECK(char_recs_item_at(h->app, 5, 16) == std::nullopt);  // header.
  CHECK(char_recs_item_at(h->app, 5, 17) == std::optional<std::size_t>(0));
  CHECK(char_recs_item_at(h->app, 5, 18) == std::optional<std::size_t>(1));
  CHECK(char_recs_item_at(h->app, 5, 19) == std::nullopt);  // blank.
  CHECK(char_recs_item_at(h->app, 5, 21) == std::optional<std::size_t>(2));
  CHECK(char_recs_item_at(h->app, 5, 22) == std::optional<std::size_t>(3));
  CHECK(char_recs_item_at(h->app, 1, 17) == std::nullopt);  // left of the column.
  CHECK(char_recs_item_at(h->app, 5, 15) == std::nullopt);  // above the section.

  tick(h->app, click(5, 18));
  CHECK(h->app.char_recs.focused);
  CHECK(h->app.char_recs.cursor == 1);
  CHECK_FALSE(h->app.character.open);

  tick(h->app, click(5, 17));  // another row: select only.
  CHECK(h->app.char_recs.cursor == 0);
  CHECK_FALSE(h->app.character.open);
  tick(h->app, click(5, 17));  // the same row again: Enter.
  REQUIRE(h->app.character.open);
  CHECK(h->app.character.id == 176754);
  CHECK(h->app.view == View::Detail);
  CHECK_FALSE(h->app.play.active);

  // Scrolled: the rows on screen move with the section.
  h->app.character = CharacterPageState{};
  h->app.char_recs.scroll = 2;
  CHECK(char_recs_item_at(h->app, 5, 16) == std::optional<std::size_t>(1));
  CHECK(char_recs_item_at(h->app, 5, 19) == std::optional<std::size_t>(2));

  // Hidden, or under a character page: nothing to hit.
  h->app.character.open = true;
  CHECK(char_recs_item_at(h->app, 5, 16) == std::nullopt);
  h->app.character.open = false;
  h->app.char_recs.visible = false;
  CHECK(char_recs_item_at(h->app, 5, 16) == std::nullopt);
}

TEST_CASE("character page: a failed fetch rests, a stale answer is dropped") {
  auto h = zoom_with_cast();
  EventQueue queue;
  auto calls = std::make_shared<std::atomic<int>>(0);
  h->deps.character = [calls](std::int64_t)
      -> Result<std::optional<CharacterDetail>, ProviderError> {
    calls->fetch_add(1);
    return err(ProviderError::network());
  };
  h->app.queue = &queue;
  h->app.char_recs.cursor = 0;
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(h->app.character.loading);

  // An answer for some other character (a page closed and reopened on a
  // different row meanwhile) must not land on this one.
  tick(h->app, Event{CharacterDone{999, sample_character()}});
  CHECK(h->app.character.loading);
  CHECK_FALSE(h->app.character.fetched);

  std::optional<Event> ev;
  for (int i = 0; i < 50 && !ev.has_value(); ++i) ev = queue.wait_next();
  REQUIRE(ev.has_value());
  tick(h->app, *ev);  // CharacterFailed{176754}.
  CHECK(h->app.character.failed);
  CHECK_FALSE(h->app.character.loading);
  tick(h->app, Event{Tick{}});
  tick(h->app, Event{Tick{}});
  CHECK(calls->load() == 1);  // no retry loop while offline.

  // "No such character" is an answer of its own.
  h->app.character.failed = false;
  h->app.character.loading = true;
  tick(h->app, Event{CharacterNull{176754}});
  CHECK(h->app.character.missing);
  CHECK(h->app.character.fetched);

  // With the page closed, a late answer is nothing.
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  tick(h->app, Event{CharacterDone{176754, sample_character()}});
  CHECK_FALSE(h->app.character.open);
  CHECK_FALSE(h->app.character.fetched);
  h->app.queue = nullptr;
}

TEST_CASE("character page keys: scroll, then walk the appearances; the grid stays untouched") {
  auto h = zoom_with_character();
  h->app.win = WinSize{100, 14, 0, 0};  // 11 content rows: the page must scroll.
  App& app = h->app;
  using shigoku::tui::detail::character_page_box;
  using shigoku::tui::detail::character_page_lines;
  const auto box = character_page_box(app);
  const auto lines = character_page_lines(app.character, box.w);
  REQUIRE(box.rows == 11);
  REQUIRE(lines.size() > static_cast<std::size_t>(box.rows));
  const std::size_t max_scroll = lines.size() - static_cast<std::size_t>(box.rows);

  // j scrolls the text to its end before the cursor enters the list.
  for (std::size_t i = 0; i < max_scroll; ++i) {
    tick(app, Event{press(U'j')});
    CHECK_FALSE(app.character.selected.has_value());
  }
  CHECK(app.character.scroll == max_scroll);
  tick(app, Event{press(U'j')});
  CHECK(app.character.selected == std::optional<std::size_t>(0));
  tick(app, Event{special_key(KeyEvent::Special::Down)});  // arrows are j/k here too.
  tick(app, Event{press(U'j')});
  tick(app, Event{press(U'j')});
  CHECK(app.character.selected == std::optional<std::size_t>(2));  // clamped at the last.

  // k walks back out of the list, then scrolls up.
  tick(app, Event{press(U'k')});
  tick(app, Event{press(U'k')});
  CHECK(app.character.selected == std::optional<std::size_t>(0));
  tick(app, Event{press(U'k')});
  CHECK_FALSE(app.character.selected.has_value());
  CHECK(app.character.scroll == max_scroll);
  tick(app, Event{press(U'k')});
  CHECK(app.character.scroll == max_scroll - 1);

  tick(app, Event{press(U'G')});
  CHECK(app.character.selected == std::optional<std::size_t>(2));
  tick(app, Event{press(U'g')});
  CHECK_FALSE(app.character.selected.has_value());
  CHECK(app.character.scroll == 0);
  tick(app, Event{special_key(KeyEvent::Special::PageDown)});
  CHECK(app.character.scroll == std::min<std::size_t>(max_scroll, 10));
  tick(app, Event{special_key(KeyEvent::Special::PageUp)});
  CHECK(app.character.scroll == 0);

  // s reveals the spoilers (the page has some) and back.
  CHECK_FALSE(app.character.reveal_spoilers);
  tick(app, Event{press(U's')});
  CHECK(app.character.reveal_spoilers);
  tick(app, Event{press(U's')});
  CHECK_FALSE(app.character.reveal_spoilers);

  // The zoom's own keys do not reach the hidden grid or the cast list.
  const int grid_cursor = app.episode.cursor;
  const std::size_t cast_cursor = app.char_recs.cursor;
  for (const char32_t c : {U'l', U'd', U'v', U'~', U'p', U'x', U'w'}) {
    tick(app, Event{press(c)});
  }
  tick(app, Event{special_key(KeyEvent::Special::Tab)});
  CHECK(app.character.open);
  CHECK(app.episode.cursor == grid_cursor);
  CHECK(app.char_recs.cursor == cast_cursor);
  CHECK(app.char_recs.focused);
  CHECK_FALSE(app.download_picker.open);
  CHECK(app.downloads.jobs.empty());
  CHECK_FALSE(app.play.active);
  CHECK(app.view == View::Detail);

  // Enter with no appearance selected plays nothing and opens nothing.
  tick(app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(app.character.open);
  CHECK_FALSE(app.play.active);

  // A click on the page is inert (the grid it would hit is not drawn).
  tick(app, Event{MouseEvent{MouseEvent::Kind::Press, MouseEvent::Button::Left, 10, 8}});
  CHECK(app.character.open);
  CHECK(app.episode.cursor == grid_cursor);

  // c / space / h all close the page, back to the cast list.
  for (const char32_t c : {U'c', U' ', U'h'}) {
    app.character.open = true;
    app.character.id = 176754;
    app.character.show_id = 700;
    tick(app, Event{press(c)});
    CHECK_FALSE(app.character.open);
    CHECK(app.view == View::Detail);
    CHECK(app.char_recs.visible);
  }
}

namespace {
Event right_click(int x, int y) {
  return Event{MouseEvent{MouseEvent::Kind::Press, MouseEvent::Button::Right, x, y}};
}

// Click the first cell of `hint` where the frame shows it.
void click_hint(App& app, const std::string& hint) {
  CellBuffer buf;
  draw(app, buf);
  const std::string text = screen_text(buf);
  const std::size_t at = text.rfind(hint);
  REQUIRE(at != std::string::npos);
  const std::size_t row = static_cast<std::size_t>(buf.width()) + 1;  // screen_text's newline.
  tick(app, click(static_cast<int>(at % row), static_cast<int>(at / row)));
}
}  // namespace

TEST_CASE("mouse: a right click is Esc, one layer at a time") {
  auto h = zoom_with_character();
  App& app = h->app;
  app.pane = Pane::Detail;
  tick(app, right_click(40, 10));
  CHECK_FALSE(app.character.open);
  CHECK(app.view == View::Detail);
  tick(app, right_click(40, 10));
  CHECK(app.view == View::Browse);
  CHECK(app.pane == Pane::Detail);
  tick(app, right_click(3, 3));  // over a list row: still only Esc.
  CHECK(app.pane == Pane::List);
  tick(app, right_click(3, 3));  // nowhere further back.
  CHECK(app.view == View::Browse);
  CHECK_FALSE(app.quit);

  // Only the press counts, or one click would walk back twice.
  app.view = View::Detail;
  tick(app, Event{MouseEvent{MouseEvent::Kind::Release, MouseEvent::Button::Right, 3, 3}});
  CHECK(app.view == View::Detail);
  tick(app, Event{MouseEvent{MouseEvent::Kind::Press, MouseEvent::Button::Middle, 3, 3}});
  CHECK(app.view == View::Detail);
}

TEST_CASE("mouse: a right click returns to the previous view and never pairs with a left one") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  app.view = View::Browse;
  app.pane = Pane::List;
  for (int i = 0; i < 5; ++i) app.catalog.push_back(row_for(i + 1, "Row"));
  tick(app, click(3, 3));
  tick(app, right_click(3, 3));
  tick(app, click(3, 3));  // selects: the right click came between.
  CHECK(app.pane == Pane::List);

  tick(app, Event{press(U'D')});
  REQUIRE(app.view == View::Discover);
  tick(app, right_click(50, 12));
  CHECK(app.view == View::Browse);
}

TEST_CASE("Esc and the right click retrace every view, each one once") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  const auto esc = [&] { tick(app, Event{special_key(KeyEvent::Special::Escape)}); };
  app.view = View::History;

  tick(app, click(65, 0));  // the [T]ransfers tab.
  REQUIRE(app.view == View::Transfers);
  tick(app, Event{press(U'C')});
  tick(app, Event{press(U'D')});
  REQUIRE(app.view == View::Discover);
  esc();
  CHECK(app.view == View::Schedule);
  tick(app, right_click(50, 12));
  CHECK(app.view == View::Transfers);
  esc();
  CHECK(app.view == View::History);
  CHECK(app.view_trail.empty());
  esc();
  CHECK(app.view == View::History);

  // Going to and fro between two views leaves one step, not one per switch.
  for (int i = 0; i < 4; ++i) {
    tick(app, Event{press(U'D')});
    tick(app, Event{press(U'H')});
  }
  CHECK(app.view_trail == std::vector<View>{View::Discover});

  // A step taken after walking back starts from there.
  tick(app, Event{press(U'C')});
  esc();
  REQUIRE(app.view == View::History);
  tick(app, Event{press(U'T')});
  esc();
  CHECK(app.view == View::History);
  esc();
  CHECK(app.view == View::Discover);
  esc();
  CHECK(app.view == View::Discover);
}

TEST_CASE("mouse: a click on a character page selects a show, a double-click opens it") {
  auto h = zoom_with_character();
  App& app = h->app;
  app.win = WinSize{100, 14, 0, 0};  // too short for the whole page.
  const auto box = shigoku::tui::detail::character_page_box(app);
  auto row_of = [&](std::string_view needle) {
    CellBuffer buf;
    draw(app, buf);
    for (int y = 0; y < buf.height(); ++y) {
      std::string s;
      for (int x = 0; x < buf.width(); ++x) s += static_cast<char>(buf.at(x, y).glyph & 0x7F);
      if (s.find(needle) != std::string::npos) return y;
    }
    return -1;
  };
  tick(app, Event{press(U'G')});
  REQUIRE(app.character.scroll > 0);
  REQUIRE(app.character.selected == std::optional<std::size_t>(2));

  // The heading and the scroll gutter are no row.
  const int second = row_of("Sousou no Frieren 2");
  const int header = row_of("Appears in");
  REQUIRE(second > 0);
  REQUIRE(header > 0);
  tick(app, click(box.x + 4, header));
  tick(app, click(box.x + box.w, second));
  CHECK(app.character.selected == std::optional<std::size_t>(2));

  tick(app, click(box.x + 4, second));
  CHECK(app.character.selected == std::optional<std::size_t>(1));
  CHECK(app.character.open);
  tick(app, click(box.x + 4, second));
  CHECK_FALSE(app.character.open);
  CHECK(app.view == View::Detail);
  REQUIRE(shigoku::tui::detail::selected_enrichment(app) != nullptr);
  CHECK(shigoku::tui::detail::selected_enrichment(app)->anilist_id == 182255);
}

TEST_CASE("mouse: a right click leaves the prompts and the dialogs") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  app.view = View::Browse;
  app.bar = BarMode::Search;
  app.search_query = "esc";
  // The typed text is no hint, whatever it says.
  tick(app, click(5, static_cast<int>(app.win.rows) - 1));
  CHECK(app.bar == BarMode::Search);
  tick(app, right_click(3, 3));
  CHECK(app.bar == BarMode::Idle);

  app.view = View::Discover;
  tick(app, Event{press(U'f')});
  REQUIRE(app.discover_filters.visible);
  tick(app, right_click(1, 1));
  CHECK_FALSE(app.discover_filters.visible);

  app.download_picker.open = true;
  tick(app, right_click(1, 1));
  CHECK_FALSE(app.download_picker.open);

  app.confirm_delete = 42;
  tick(app, right_click(1, 1));
  CHECK_FALSE(app.confirm_delete.has_value());
}

TEST_CASE("mouse: the hints naming Esc are the way back too") {
  SUBCASE("show page and character page, at 80 columns") {
    auto h = zoom_with_character();
    App& app = h->app;
    app.win = WinSize{80, 24, 0, 0};
    click_hint(app, "space/esc back");
    CHECK_FALSE(app.character.open);
    CHECK(app.view == View::Detail);
    click_hint(app, "space/esc back");  // the cast list has the keys.
    CHECK(app.view == View::Browse);

    app.view = View::Detail;
    app.char_recs.visible = false;
    click_hint(app, "space/esc back");
    CHECK(app.view == View::Browse);

  }
  SUBCASE("preview pane") {
    auto h = zoom_with_cast();
    h->app.view = View::Browse;
    h->app.pane = Pane::Detail;
    click_hint(h->app, "esc back");
    CHECK(h->app.pane == Pane::List);
  }
  SUBCASE("dialogs") {
    auto h = HistoryHarness::make();
    App& app = h->app;
    app.view = View::Discover;
    tick(app, Event{press(U'f')});
    REQUIRE(app.discover_filters.visible);
    click_hint(app, "esc cancel");
    CHECK_FALSE(app.discover_filters.visible);

    app.download_picker.open = true;
    click_hint(app, "esc close");
    CHECK_FALSE(app.download_picker.open);
  }
}

TEST_CASE("mouse: a click on a key hint is that key") {
  SUBCASE("show page") {
    auto h = zoom_with_cast();
    App& app = h->app;
    app.win = WinSize{120, 24, 0, 0};
    click_hint(app, "tab grid");
    CHECK_FALSE(app.char_recs.focused);
    CHECK(app.char_recs.visible);
    click_hint(app, "c hide");
    CHECK_FALSE(app.char_recs.visible);
  }
  SUBCASE("History: single keys act; groups, quitting and deleting do not") {
    auto h = HistoryHarness::make();
    h->add(1, "One", 12);
    h->reload();
    App& app = h->app;
    app.win = WinSize{170, 24, 0, 0};
    REQUIRE(app.history.selected() != nullptr);
    for (const char* inert : {"jk move", "p/x/c/w/P status", "X delete", "r/u reset", "q quit"}) {
      click_hint(app, inert);
      CHECK_FALSE(app.quit);
      CHECK_FALSE(app.confirm_delete.has_value());
      CHECK(app.view == View::History);
      CHECK(app.pane == Pane::List);
    }
    click_hint(app, "f status");
    CHECK(app.history.status_filter == ListStatus::Watching);
    click_hint(app, "f status");  // the line did not change: a click like any other.
    CHECK(app.history.status_filter == ListStatus::Planning);
    app.history.clear_status_filter();
    REQUIRE(app.history.selected() != nullptr);

    // The prompt it opens takes Enter and Esc from the line, not letters.
    click_hint(app, "s score");
    REQUIRE(app.bar == BarMode::Score);
    tick(app, Event{press(U'8')});
    CellBuffer buf;
    draw(app, buf);
    REQUIRE(buf.at(2, 23).glyph == U's');
    tick(app, click(2, 23));
    CHECK(app.score_input == "8");
    click_hint(app, "enter save");
    CHECK(app.bar == BarMode::Idle);
    REQUIRE(app.history.selected() != nullptr);
    CHECK(app.history.selected()->user_score == std::optional<std::uint32_t>(80));

    // An armed delete is not confirmed by a click, on its own hint or off it.
    tick(app, Event{press(U'X')});
    REQUIRE(app.confirm_delete.has_value());
    click_hint(app, "y confirm");
    CHECK_FALSE(app.confirm_delete.has_value());
    CHECK(app.history.count() == 1);
  }
  SUBCASE("typed text is not a hint") {
    auto h = HistoryHarness::make();
    App& app = h->app;
    app.view = View::Browse;
    app.bar = BarMode::Search;
    app.search_query = "c cast";
    click_hint(app, "c cast");
    CHECK(app.search_query == "c cast");
    CHECK(app.bar == BarMode::Search);
  }
  SUBCASE("the second press of a double-click is not a new choice") {
    auto h = zoom_with_cast();
    App& app = h->app;
    app.win = WinSize{120, 24, 0, 0};
    app.char_recs.focused = false;
    CellBuffer buf;
    draw(app, buf);
    const std::size_t at = screen_text(buf).rfind("c hide");
    REQUIRE(at != std::string::npos);
    const int x = static_cast<int>(at % 121);
    const Event there = click(x, 23);
    tick(app, there);
    REQUIRE_FALSE(app.char_recs.visible);
    draw(app, buf);
    REQUIRE_FALSE(hint_key_at(buf, x, 23).empty());  // another hint took its place.
    const std::string line = screen_text(buf);
    tick(app, there);
    draw(app, buf);
    CHECK(screen_text(buf) == line);
    CHECK(app.view == View::Detail);
    CHECK_FALSE(app.char_recs.visible);
  }
  SUBCASE("connect") {
    auto h = HistoryHarness::make();
    App& app = h->app;
    App::ConnectSession session;
    session.url = "https://example.invalid/authorize";
    session.cancel = []() {};
    std::string clip;
    bool works = false;
    session.copy = [&](const std::string& text) {
      if (works) clip = text;
      return works;
    };
    app.connect = std::move(session);
    click_hint(app, "copy link");
    REQUIRE(app.connect.has_value());
    CHECK(app.connect->copied == LinkCopy::Failed);
    app.tick_count += 10;
    works = true;
    click_hint(app, "couldn't copy the link");
    CHECK(app.connect->copied == LinkCopy::Done);
    CHECK(clip == "https://example.invalid/authorize");
  }
}

TEST_CASE("mouse: the filter dialog's rows, arrows and genres") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  app.view = View::Discover;
  app.discover_cour.year = 2026;
  DiscoverFilterOverlay& ov = app.discover_filters;
  ov.visible = true;
  ov.genres = {"Action", "Comedy", "Drama"};
  ov.genres_fetched = true;
  // Clicks the cell `dx` right of where the frame shows `text`.
  const auto click_text = [&](const std::string& text, int dx = 0) {
    CellBuffer buf;
    draw(app, buf);
    const std::size_t at = screen_text(buf).rfind(text);
    REQUIRE(at != std::string::npos);
    const int row = buf.width() + 1;
    tick(app, click(static_cast<int>(at) % row + dx, static_cast<int>(at) / row));
  };

  // Genre is the row the dialog opens on: the arrows walk, a click on the
  // genre takes it in and out.
  click_text("[ ] Action", 10);  // the arrow after it.
  CHECK(ov.genre_cursor == 1);
  click_text("[ ] Comedy", -1);  // the one before.
  CHECK(ov.genre_cursor == 0);
  click_text("[ ] Action", 5);
  CHECK(ov.draft.genres == std::vector<std::string>{"Action"});
  click_text("[x] Action");
  CHECK(ov.draft.genres.empty());

  click_text("status");
  CHECK(ov.row_cursor == 2);
  CHECK_FALSE(ov.draft.status.has_value());  // picking a row leaves its value be.
  click_text("status", 11);  // "status  any" and the arrow.
  REQUIRE(ov.draft.status.has_value());
  CHECK(*ov.draft.status == "RELEASING");
  click_text("status", 7);  // the arrow before the value.
  CHECK_FALSE(ov.draft.status.has_value());

  // The wheel steps the picked row, wherever the pointer is.
  click_text("year");
  CHECK(ov.row_cursor == 1);
  tick(app, wheel(true, 1, 5));
  CHECK(ov.draft.year == std::optional<std::uint32_t>(2026));
  tick(app, wheel(true, 1, 5));
  CHECK(ov.draft.year == std::optional<std::uint32_t>(2025));
  tick(app, wheel(false, 1, 5));
  CHECK(ov.draft.year == std::optional<std::uint32_t>(2026));

  click_hint(app, "c clear");
  CHECK(ov.draft.empty());

  // The screen behind the box, its bottom bar included, is out of reach.
  tick(app, click(1, 5));
  click_hint(app, "enter open");
  CHECK(ov.visible);
  CHECK(app.view == View::Discover);

  tick(app, wheel(true, 1, 5));
  click_hint(app, "enter apply");
  CHECK_FALSE(ov.visible);
  CHECK(app.discover.filters().year == std::optional<std::uint32_t>(2026));
}

TEST_CASE("character page: the Transfers tab works from it like the other tabs") {
  auto h = zoom_with_character();
  tick(h->app, Event{press(U'T')});
  CHECK(h->app.view == View::Transfers);
}

TEST_CASE("character page: Enter on an appearance opens that show") {
  auto h = zoom_with_character();
  App& app = h->app;
  tick(app, Event{press(U'G')});
  REQUIRE(app.character.selected == std::optional<std::size_t>(2));
  tick(app, Event{special_key(KeyEvent::Special::Enter)});

  CHECK_FALSE(app.character.open);
  CHECK(app.view == View::Detail);
  const Enrichment* shown = shigoku::tui::detail::selected_enrichment(app);
  REQUIRE(shown != nullptr);
  CHECK(shown->anilist_id == 170068);
  CHECK(app.catalog.size() == 1);  // the list below is not touched.
  CHECK_FALSE(app.char_recs.visible);  // the new show's page opens clean.
  auto hit = h->store.get_catalog(170068);
  REQUIRE(hit.has_value());
  CHECK(hit->has_value());
}

namespace {

std::int64_t shown_id(const App& app) {
  const Enrichment* e = shigoku::tui::detail::selected_enrichment(app);
  return e == nullptr ? 0 : e->anilist_id;
}

Show airing(std::int64_t aid, const char* title, std::int64_t at) {
  Show s;
  s.enrichment = row_for(aid, title).meta;
  s.enrichment.next_airing_at = at;
  s.enrichment.next_airing_episode = 4;
  s.list_status = ListStatus::Watching;
  return s;
}

// zoom_with_cast, its show opened from the Calendar's second row.
std::unique_ptr<HistoryHarness> zoom_from_calendar() {
  auto h = zoom_with_cast();
  App& app = h->app;
  app.clock_epoch_secs = 1'766'232'000;
  app.schedule.rows = {airing(1, "First", app.clock_epoch_secs + 3600),
                       airing(700, "Frieren", app.clock_epoch_secs + 7200)};
  app.schedule.rebuild(app.clock_epoch_secs);
  app.schedule.cursor = 1;
  app.detail_origin = View::Schedule;
  app.view_trail = {View::History};
  return h;
}

}  // namespace

TEST_CASE("Esc from a show opened on another show's page returns to that page") {
  auto h = zoom_from_calendar();
  App& app = h->app;
  const auto esc = [&] { tick(app, Event{special_key(KeyEvent::Special::Escape)}); };
  const auto enter = [&] { tick(app, Event{special_key(KeyEvent::Special::Enter)}); };
  REQUIRE(shown_id(app) == 700);

  // Through a recommendation.
  app.char_recs.cursor = 2;
  enter();
  CHECK(shown_id(app) == 101922);
  CHECK(shigoku::tui::detail::selected_show(app) == nullptr);  // not Frieren's library row.
  esc();
  CHECK(app.view == View::Detail);
  CHECK(shown_id(app) == 700);
  CHECK(app.char_recs.visible);
  CHECK(app.char_recs.focused);
  CHECK(app.char_recs.cursor == 2);  // on the row that was opened.
  CHECK(app.char_recs.data.recommendations.size() == 2);

  // Through a character: the character's page is a step of its own.
  app.character.open = true;
  app.character.id = 176754;
  app.character.show_id = 700;
  app.character.fetched = true;
  app.character.data = sample_character();
  tick(app, Event{press(U'G')});
  enter();
  CHECK(shown_id(app) == 170068);
  CHECK_FALSE(app.character.open);
  tick(app, right_click(50, 12));
  CHECK(app.character.open);
  CHECK(app.character.selected == std::optional<std::size_t>(2));
  CHECK(shown_id(app) == 700);
  esc();
  CHECK_FALSE(app.character.open);
  CHECK(shown_id(app) == 700);

  // Out of the zoom: the Calendar, on its row, then the view before it.
  esc();
  CHECK(app.view == View::Schedule);
  CHECK(app.schedule.cursor == 1);
  esc();
  CHECK(app.view == View::History);
}

TEST_CASE("show pages stack, and a view switch drops them all") {
  auto h = zoom_from_calendar();
  App& app = h->app;
  const auto open_first_rec = [&] {
    app.char_recs.visible = true;
    app.char_recs.focused = true;
    app.char_recs.fetched = true;
    app.char_recs.for_id = shown_id(app);
    app.char_recs.data = sample_char_recs();
    app.char_recs.cursor = shown_id(app) == 700 ? 2 : 3;
    tick(app, Event{special_key(KeyEvent::Special::Enter)});
  };
  open_first_rec();
  REQUIRE(shown_id(app) == 101922);
  open_first_rec();
  REQUIRE(shown_id(app) == 21);
  tick(app, Event{press(U' ')});  // Space is the same way back.
  CHECK(shown_id(app) == 101922);
  CHECK(app.view == View::Detail);

  // Leaving by a tab returns to the Calendar, not to a page.
  tick(app, Event{press(U'B')});
  CHECK(app.view == View::Browse);
  CHECK(app.pages.empty());
  tick(app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(app.view == View::Schedule);
}

TEST_CASE("Esc finds the show again when the list below has changed") {
  const auto open_rec = [](App& app) {
    app.char_recs.cursor = 2;
    tick(app, Event{special_key(KeyEvent::Special::Enter)});
    REQUIRE(shown_id(app) == 101922);
  };
  {
    auto h = zoom_from_calendar();
    App& app = h->app;
    open_rec(app);
    app.schedule.rows.push_back(airing(2, "New", app.clock_epoch_secs + 1800));
    app.schedule.rebuild(app.clock_epoch_secs);
    tick(app, Event{special_key(KeyEvent::Special::Escape)});
    CHECK(app.view == View::Detail);
    CHECK(shown_id(app) == 700);
    CHECK(app.schedule.cursor == 2);
  }
  {
    // Gone from it: the list itself, never some other show's page.
    auto h = zoom_from_calendar();
    App& app = h->app;
    open_rec(app);
    app.schedule.rows.pop_back();
    app.schedule.rebuild(app.clock_epoch_secs);
    tick(app, Event{special_key(KeyEvent::Special::Escape)});
    CHECK(app.view == View::Schedule);
    CHECK(app.pages.empty());
  }
}

TEST_CASE("fresh metadata for a stacked page lands on that page only") {
  auto h = zoom_with_cast();
  App& app = h->app;
  app.char_recs.cursor = 2;
  tick(app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(shown_id(app) == 101922);
  Enrichment fresh = row_for(101922, "Kimetsu no Yaiba").meta;
  fresh.description = "Fresh.";
  EnrichmentRefreshed ev;
  ev.for_id = 101922;
  ev.enrichment = fresh;
  tick(app, Event{ev});
  REQUIRE(shigoku::tui::detail::selected_enrichment(app) != nullptr);
  CHECK(shigoku::tui::detail::selected_enrichment(app)->description ==
        std::optional<std::string>("Fresh."));
  CHECK(app.catalog[0].meta.anilist_id == 700);
  CHECK_FALSE(app.catalog[0].meta.description.has_value());
}

TEST_CASE("character page closes with its show: a view switch or another selection") {
  {
    auto h = zoom_with_character();
    tick(h->app, Event{press(U'H')});
    CHECK(h->app.view == View::History);
    CHECK_FALSE(h->app.character.open);
  }
  {
    auto h = zoom_with_character();
    h->app.catalog.push_back(row_for(701, "Other"));
    h->app.list_cursor = 1;  // the zoom now shows another show.
    tick(h->app, Event{Tick{}});
    CHECK_FALSE(h->app.character.open);
  }
  {
    auto h = zoom_with_character();
    tick(h->app, Event{press(U'q')});
    CHECK(h->app.quit);  // quit works from the page.
  }
}

TEST_CASE("character page lines and spoilers") {
  using namespace shigoku::tui::detail;
  using K = CharacterLine::Kind;

  CHECK(spoiler_text("a ~!b\nc!~ d", false) == "a [spoiler] d");
  CHECK(spoiler_text("a ~!b\nc!~ d", true) == "a b\nc d");
  CHECK(spoiler_text("open ~!to the end", false) == "open [spoiler]");
  CHECK(spoiler_text("open ~!to the end", true) == "open to the end");
  CHECK(spoiler_text("plain !~ text", false) == "plain !~ text");

  CharacterPageState page;
  page.open = true;
  page.name = "Frieren";
  page.show_voice = "Atsumi Tanezaki";
  page.loading = true;
  // Before the answer: the heading and the voice from the cast row, and a note.
  auto lines = character_page_lines(page, 60);
  REQUIRE(lines.size() >= 3);
  CHECK(lines.front().kind == K::Name);
  CHECK(lines.front().text == "Frieren");
  CHECK(std::any_of(lines.begin(), lines.end(), [](const CharacterLine& l) {
    return l.kind == K::Fact && l.label == "Voice" && l.text == "Atsumi Tanezaki";
  }));
  CHECK(lines.back().kind == K::Note);

  page.loading = false;
  page.fetched = true;
  page.data = sample_character();
  CHECK(has_spoilers(page.data));
  lines = character_page_lines(page, 60);
  auto count = [&](K k) {
    return std::count_if(lines.begin(), lines.end(),
                         [&](const CharacterLine& l) { return l.kind == k; });
  };
  auto has_text = [&](std::string_view needle) {
    return std::any_of(lines.begin(), lines.end(), [&](const CharacterLine& l) {
      return l.text.find(needle) != std::string::npos;
    });
  };
  CHECK(count(K::Appearance) == 3);
  CHECK(count(K::Header) == 1);
  CHECK(count(K::Note) == 0);
  CHECK(has_text("36,091"));
  CHECK(has_text("Frieren the Slayer"));
  CHECK(has_text("[spoiler]"));
  CHECK_FALSE(has_text("outlives"));
  CHECK_FALSE(has_text("Secret Name"));
  // Never two blank lines in a row, none at either end.
  CHECK(lines.front().kind != K::Blank);
  CHECK(lines.back().kind != K::Blank);
  for (std::size_t i = 1; i < lines.size(); ++i) {
    CHECK_FALSE((lines[i].kind == K::Blank && lines[i - 1].kind == K::Blank));
  }

  page.reveal_spoilers = true;
  lines = character_page_lines(page, 60);
  CHECK(has_text("outlives"));
  CHECK(has_text("Secret Name"));
  CHECK_FALSE(has_text("[spoiler]"));

  // A narrow column wraps the text instead of clipping it.
  const auto wide = character_page_lines(page, 60).size();
  const auto narrow = character_page_lines(page, 12).size();
  CHECK(narrow > wide);
  CHECK(character_page_lines(page, 0).empty());

  CharacterDetail plain;
  plain.description = "no fences here";
  CHECK_FALSE(has_spoilers(plain));
}

TEST_CASE("character page render: name, facts and appearances draw; the portrait takes the slot") {
  auto h = zoom_with_character();
  App& app = h->app;
  app.win = WinSize{120, 40, 0, 0};
  app.character.image_url = "https://example.com/c/176754.png";
  tick(app, Event{press(U'G')});  // the cursor on the last appearance.

  // A portrait is placed: the body sits right of it, clear of the slot.
  const Rect portrait = shigoku::tui::detail::cover_rect(app);
  REQUIRE_FALSE(portrait.empty());
  const auto box = shigoku::tui::detail::character_page_box(app);
  CHECK(box.x >= portrait.x + portrait.w + 1);
  CHECK(box.w >= shigoku::tui::detail::kCharacterBodyMinCols);

  CellBuffer buf;
  draw(app, buf);
  const std::string text = screen_text(buf);
  CHECK(text.find("Frieren") != std::string::npos);
  CHECK(text.find("Gender") != std::string::npos);
  CHECK(text.find("36,091") != std::string::npos);
  CHECK(text.find("An elven mage.") != std::string::npos);
  CHECK(text.find("[spoiler]") != std::string::npos);
  CHECK(text.find("Appears in") != std::string::npos);
  CHECK(text.find("Frieren Mini Anime") != std::string::npos);
  CHECK(text.find("s spoilers") != std::string::npos);  // the bar names the page's keys.
  // The show's own page is not drawn underneath.
  CHECK(text.find("Characters") == std::string::npos);
  CHECK(text.find("Recommendations") == std::string::npos);

  // Too narrow for a portrait and readable text: the text wins.
  app.win = WinSize{50, 40, 0, 0};
  CHECK(shigoku::tui::detail::cover_rect(app).empty());
  const auto narrow = shigoku::tui::detail::character_page_box(app);
  CHECK(narrow.x == 2);
  CHECK(narrow.w > 0);
  draw(app, buf);
  CHECK(screen_text(buf).find("Frieren") != std::string::npos);
}

TEST_CASE("cover art off: placeholder mode on a graphics terminal, live from Settings") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  app.cover_caps.backend = CoverBackend::Kitty;
  REQUIRE(app.cover_caps.images());  // on by default.

  // A cover is held for the open show.
  app.cover_render.have_pixels = true;
  app.cover_render.for_id = 700;
  app.cover_render.pixels.w = 2;
  app.cover_render.pixels.h = 3;
  const Generation held_gen = app.cover_gen.bump();

  // The Settings toggle is the switch; the same event's reconcile applies it.
  app.view = View::Settings;
  app.settings.select(settings_row_index(SettingsRowId::CoverArt));
  tick(app, Event{press(U' ')});
  CHECK_FALSE(app.config.cover_art);
  CHECK_FALSE(app.cover_caps.enabled);
  CHECK_FALSE(app.cover_caps.images());
  CHECK(app.cover_caps.backend == CoverBackend::Kitty);  // the terminal did not change.
  CHECK_FALSE(app.cover_render.have_pixels);  // the held cover is dropped,
  CHECK_FALSE(app.cover_gen.is_current(held_gen));  // and a fetch in flight is stale.

  // What was on the terminal is taken down: kitty gets its delete, and the
  // caller its full repaint.
  detail::PlacedCover placed;
  placed.id = 7;
  placed.for_id = 700;
  std::string pre, post;
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(placed.id == 0);
  CHECK(pre.find("a=d,d=I,i=7,") != std::string::npos);
  CHECK(post.empty());
  // Nothing held: nothing more to send.
  CHECK_FALSE(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());

  // The cell-inline backends have no delete; the repaint is the erase.
  app.cover_caps.backend = CoverBackend::Iterm;
  placed.id = 7;
  CHECK(detail::compose_cover_apc(app, placed, pre, post));
  CHECK(pre.empty());
  app.cover_caps.backend = CoverBackend::Kitty;

  // Grid covers come down the same way, through the composer's own diff.
  std::map<std::string, detail::Placed> grid;
  grid["https://c/a.png"] = detail::Placed{11, Rect{2, 4, 10, 6}};
  app.view = View::Discover;
  CHECK(detail::compose_grid_apc(app, grid, pre, post));
  CHECK(grid.empty());
  CHECK(pre.find("a=d,d=I,i=11,") != std::string::npos);

  // Back on: images again, nothing else to undo.
  app.view = View::Settings;
  tick(app, Event{press(U' ')});
  CHECK(app.config.cover_art);
  CHECK(app.cover_caps.images());
}

TEST_CASE("cover art off never fetches a cover") {
  // A wired pipeline on a graphics terminal with a selection that has a
  // cover: on, the reconcile starts a fetch; off, it never does.
  auto h = HistoryHarness::make();
  App& app = h->app;
  EventQueue queue;
  Covers covers([](std::string_view, const std::optional<std::string>&,
                   const std::optional<std::string>&)
                    -> Result<std::vector<unsigned char>, CoverFetchError> {
    return err(CoverFetchError::Fetch);
  });
  h->deps.covers = &covers;
  app.queue = &queue;
  app.cover_caps.backend = CoverBackend::Kitty;
  CatalogRow row = row_for(700, "Frieren");
  row.meta.cover_url = "https://example.com/covers/700.jpg";
  app.catalog.push_back(row);
  app.list_cursor = 0;
  app.detail_origin = View::Browse;
  app.view = View::Detail;

  app.config.cover_art = false;
  tick(app, Event{Tick{}});
  tick(app, Event{Tick{}});
  CHECK_FALSE(app.cover.is_loading());

  app.config.cover_art = true;
  tick(app, Event{Tick{}});
  CHECK(app.cover.is_loading());

  // Off while that fetch is out: the loading mark does not strand in the
  // placeholder, and the answer, when it lands, is nobody's.
  app.config.cover_art = false;
  tick(app, Event{Tick{}});
  CHECK_FALSE(app.cover.is_loading());
  std::optional<Event> ev;
  for (int i = 0; i < 50 && !ev.has_value(); ++i) ev = queue.wait_next();
  REQUIRE(ev.has_value());
  tick(app, *ev);
  CHECK_FALSE(app.cover.is_loading());
  CHECK_FALSE(app.cover_render.have_pixels);
  app.queue = nullptr;
}

TEST_CASE("resize purge deletes every held placement and empties the records") {
  // The placement model must not survive a geometry change: terminals
  // reflow, re-anchor, or drop images on resize, so run()'s post-SIGWINCH
  // paint purges everything and lets compose_* re-transmit from scratch.
  detail::PlacedCover cover;
  cover.id = 7;
  cover.for_id = 42;
  std::map<std::string, detail::Placed> grid;
  grid["https://c/a.png"] = detail::Placed{11, Rect{}};
  grid["https://c/b.png"] = detail::Placed{12, Rect{}};
  std::string purge;
  CHECK(detail::purge_placements(CoverBackend::Kitty, cover, grid, purge));
  CHECK(cover.id == 0);
  CHECK(grid.empty());
  // One a=d,d=I delete per held id (the A4 free-stored-data form).
  CHECK(purge.find("a=d,d=I,i=7,") != std::string::npos);
  CHECK(purge.find("a=d,d=I,i=11,") != std::string::npos);
  CHECK(purge.find("a=d,d=I,i=12,") != std::string::npos);
  // Nothing held -> nothing to purge, no forced repaint owed.
  CHECK(!detail::purge_placements(CoverBackend::Kitty, cover, grid, purge));
  CHECK(purge.empty());
}

TEST_CASE("purge_placements: iterm sends no bytes but still forces repaint") {
  // OSC 1337 has no delete command — the resize ED clear wipes the image with
  // its cells. The purge must still empty the records and return true so the
  // caller repaints and compose re-transmits.
  detail::PlacedCover cover;
  cover.id = 7;
  cover.for_id = 42;
  std::map<std::string, detail::Placed> grid;
  grid["https://c/a.png"] = detail::Placed{11, Rect{}};
  std::string purge;
  CHECK(detail::purge_placements(CoverBackend::Iterm, cover, grid, purge));
  CHECK(purge.empty());
  CHECK(cover.id == 0);
  CHECK(grid.empty());
}

// ── sync flushed: the MyAnimeList token's month ─────────────────────────────

TEST_CASE("sync flushed: a MyAnimeList token nothing could renew toasts the reconnect") {
  auto h = HistoryHarness::make();
  h->app.settings_mal_account = "connected";
  const std::size_t before = h->app.toasts.size();
  SyncFlushed refused;
  refused.outcome = SyncOutcome::Completed;
  refused.mal_unauthorized = true;
  tick(h->app, Event{refused});
  REQUIRE(h->app.toasts.size() == before + 1);
  CHECK(h->app.toasts.visible().back().text ==
        "MyAnimeList sign-in expired; reconnect under Settings");
  // Whatever date the stored token carries, the row says what MAL said.
  CHECK(h->app.settings_mal_account == "expired");
  // A plain missed fetch keeps its generic line and leaves the row alone.
  h->app.settings_mal_account = "connected";
  SyncFlushed missed;
  missed.outcome = SyncOutcome::Completed;
  missed.mal_pull_failed = true;
  tick(h->app, Event{missed});
  CHECK(h->app.toasts.visible().back().text == "couldn't pull your MyAnimeList list");
  CHECK(h->app.settings_mal_account == "connected");
}

TEST_CASE("sync flushed: a renewed MyAnimeList token is reloaded from the auth file") {
  auto h = HistoryHarness::make();
  const std::string path =
      "/tmp/shigoku-app-test-" + std::to_string(static_cast<long>(::getpid())) + "-rolled.json";
  std::remove(path.c_str());
  Auth renewed;
  renewed.mal.access_token = "renewed-access-token-value";
  renewed.mal.refresh_token = "renewed-refresh-token-value";
  renewed.mal.expires_at = test_now_secs() + 2'678'400;
  REQUIRE(renewed.save(path).has_value());
  h->app.auth_file = path;
  h->app.settings_mal_account = "expired";

  SyncFlushed rolled;
  rolled.outcome = SyncOutcome::Completed;
  rolled.mal_token_rolled = true;
  tick(h->app, Event{rolled});
  CHECK(h->app.auth.mal.access_token == "renewed-access-token-value");
  CHECK(h->app.settings_mal_account == "connected");
  CHECK(h->app.toasts.visible().back().text == "renewed MyAnimeList sign-in");

  // Renewed in memory only (the file would not take it): nothing to reload,
  // and the toast says what went wrong.
  Auth other;
  other.mal.access_token = "a-different-token-on-disk-value";
  REQUIRE(other.save(path).has_value());
  SyncFlushed unsaved;
  unsaved.outcome = SyncOutcome::Completed;
  unsaved.mal_token_rolled = true;
  unsaved.mal_token_unsaved = true;
  tick(h->app, Event{unsaved});
  CHECK(h->app.auth.mal.access_token == "renewed-access-token-value");
  CHECK(h->app.toasts.visible().back().text == "renewed MyAnimeList sign-in, but saving it failed");
  std::remove(path.c_str());
}

// --- compose_grid_apc: the Similar feed's covers ----------------------------
//
// The placement diff must read the slot on screen. Keyed by the axis, the
// Similar tab asked for the axis slot's covers and its own never went up:
// the cards kept their "#N" placeholders after the pixels had landed.

TEST_CASE("compose_grid_apc places the Similar feed's covers, not the axis slot's") {
  App app;
  app.view = View::Discover;
  app.win = WinSize{100, 40, 0, 0};
  app.cover_caps.backend = CoverBackend::Kitty;
  CoverPixels px;
  px.w = 2;
  px.h = 2;
  px.rgba.assign(16, 0xFF);

  CatalogRow axis_row = row_for(1, "Trending show");
  axis_row.meta.cover_url = "https://example.com/trending.jpg";
  app.discover.on_feed(DiscoverAxis::Trending, 1, {axis_row}, /*has_next=*/false, nullptr, 1000,
                       app.discover.filter_gen());
  CatalogRow sim_row = row_for(2, "Similar show");
  sim_row.meta.cover_url = "https://example.com/similar.jpg";
  SimilarSeed seed;
  seed.anilist_id = 7;
  seed.title = "Seed";
  app.discover.open_similar(seed);
  app.discover.on_similar_feed(1, {sim_row}, /*has_next=*/false, nullptr, 1000,
                               app.discover.similar_gen());
  REQUIRE(app.cover_render_store.install(*axis_row.meta.cover_url, px).has_value());
  REQUIRE(app.cover_render_store.install(*sim_row.meta.cover_url, px).has_value());

  std::map<std::string, detail::Placed> placed;
  std::string pre, post;
  REQUIRE(app.discover.on_similar());
  CHECK(detail::compose_grid_apc(app, placed, pre, post));
  CHECK(placed.size() == 1);
  CHECK(placed.count(*sim_row.meta.cover_url) == 1);
  CHECK(placed.count(*axis_row.meta.cover_url) == 0);
  CHECK(post.find("a=T") != std::string::npos);

  // Steady state on the same tab: nothing goes out.
  CHECK_FALSE(detail::compose_grid_apc(app, placed, pre, post));

  // Back on the axis: its cover goes up and the Similar one comes down.
  app.discover.select_axis(0);
  CHECK(detail::compose_grid_apc(app, placed, pre, post));
  CHECK(placed.size() == 1);
  CHECK(placed.count(*axis_row.meta.cover_url) == 1);
  CHECK_FALSE(pre.empty());
}

TEST_CASE("transparent background: draw leaves the base colour to the terminal") {
  auto h = HistoryHarness::make();
  CellBuffer buf;
  draw(h->app, buf);
  CHECK_FALSE(buf.see_through().has_value());
  h->app.config.transparent_background = true;
  draw(h->app, buf);
  CHECK(buf.see_through() == std::optional<Rgb>(theme::bg));
}

// --- downloads: the picker, the worker's reports, the Transfers view --------

namespace {

// Every ask for a stream fails.
class NoStreamProvider final : public StreamProvider {
 public:
  std::string_view name() const override { return "nostream"; }
  std::string_view display_name() const override { return "NoStream"; }
  std::optional<std::string> canonical_key(const Enrichment&) const override {
    return std::nullopt;
  }
  Result<std::vector<SearchHit>, ProviderError> search(std::string_view,
                                                        const SearchOptions&) const override {
    return std::vector<SearchHit>{};
  }
  Result<std::vector<std::string>, ProviderError> episodes(
      std::string_view, Translation, std::optional<std::uint32_t>) const override {
    return std::vector<std::string>{};
  }
  Result<StreamLink, ProviderError> resolve(std::string_view, std::string_view, Translation,
                                            Quality) const override {
    return err(ProviderError::network());
  }
  Result<CoverRequest, ProviderError> cover_request(std::string_view) const override {
    return err(ProviderError::unsupported());
  }
};

constexpr char32_t kDownArrow = U'\x21E3';

// Show 700's landed grid, episodes 1-3, focused in Browse's detail pane.
void land_grid(App& app) {
  app.view = View::Browse;
  app.pane = Pane::Detail;
  app.catalog.push_back(row_for(700, "Frieren"));
  app.list_cursor = 0;
  app.episode.for_id = 700;
  app.episode.fetched = true;
  app.episode.provider_id = "frieren-700";
  app.episode.episodes = {"1", "2", "3"};
}

DownloadJob job_for(std::string episode) {
  DownloadJob job;
  job.show_id = 700;
  job.title = "Frieren";
  job.episode = std::move(episode);
  job.translation = Translation::Sub;
  return job;
}

StreamOffer ladder_offer() {
  StreamOffer offer;
  offer.shape = StreamOffer::Shape::Ladder;
  const std::pair<std::uint32_t, std::uint64_t> rungs[] = {
      {1080, 4000000}, {720, 2000000}, {480, 800000}};
  for (const auto& [height, bandwidth] : rungs) {
    OfferRow row;
    row.rung = Rung(height, bandwidth);
    row.height = height;
    row.bandwidth = bandwidth;
    offer.rows.push_back(row);
  }
  return offer;
}

std::string temp_path(std::string_view tag) {
  return "/tmp/shigoku-app-test-" + std::to_string(static_cast<long>(::getpid())) + "-" +
         std::string(tag);
}

void wipe_tree(const std::string& path) {
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) return;
  if (!S_ISDIR(st.st_mode)) {
    ::unlink(path.c_str());
    return;
  }
  std::vector<std::string> names;
  if (DIR* d = ::opendir(path.c_str()); d != nullptr) {
    while (const struct dirent* e = ::readdir(d)) {
      const std::string_view name = e->d_name;
      if (name != "." && name != "..") names.emplace_back(name);
    }
    ::closedir(d);
  }
  for (const std::string& name : names) wipe_tree(path + "/" + name);
  ::rmdir(path.c_str());
}

// mkdir -p the parent, then the file holding `body`.
void plant_file(const std::string& path, std::string_view body) {
  for (std::size_t i = 1; i < path.size(); ++i) {
    if (path[i] == '/') ::mkdir(path.substr(0, i).c_str(), 0755);
  }
  FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  const std::size_t wrote = std::fwrite(body.data(), 1, body.size(), f);
  REQUIRE(std::fclose(f) == 0);
  REQUIRE(wrote == body.size());
}

bool path_exists(const std::string& path) {
  struct stat st{};
  return ::stat(path.c_str(), &st) == 0;
}

// The next T the queue delivers; whatever comes first is ticked into the app.
template <class T>
std::optional<T> await_event(App& app, EventQueue& queue) {
  for (int i = 0; i < 50; ++i) {
    std::optional<Event> ev = queue.wait_next();
    if (!ev.has_value()) continue;
    if (const T* hit = std::get_if<T>(&*ev)) return *hit;
    tick(app, *ev);
  }
  return std::nullopt;
}

std::string screen_row(const CellBuffer& buf, int y) {
  std::string out;
  for (int x = 0; x < buf.width(); ++x) {
    const char32_t g = buf.at(x, y).glyph;
    out += (g >= 0x20 && g < 0x7F) ? static_cast<char>(g) : ' ';
  }
  return out;
}

}  // namespace

TEST_CASE("download picker: d opens it loading; only the current token's answer lands") {
  auto h = HistoryHarness::make();
  land_grid(h->app);
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<NoStreamProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->deps.download_dir = temp_path("picker-answers");
  h->app.queue = &queue;
  const DownloadPicker& picker = h->app.download_picker;

  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  CHECK(picker.loading);
  CHECK(picker.failed.empty());
  CHECK_FALSE(picker.job.has_value());
  CHECK(picker.token == 1);
  CHECK(picker.draft.show_id == 700);
  CHECK(picker.draft.title == "Frieren");
  CHECK(picker.draft.episode == "1");
  CHECK(picker.draft.ordinal == 1);
  CHECK(picker.draft.translation == Translation::Sub);
  CHECK(picker.draft.provider_id == "frieren-700");
  CHECK(h->app.downloads.jobs.empty());

  const auto first = await_event<DownloadOfferFailed>(h->app, queue);
  REQUIRE(first.has_value());
  CHECK(first->token == 1);
  tick(h->app, Event{*first});
  CHECK(picker.open);
  CHECK_FALSE(picker.loading);
  CHECK(picker.failed.rfind("couldn't reach the stream", 0) == 0);

  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK_FALSE(picker.open);

  // Asked again: a fresh token, and an answer to the first ask is stale.
  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  CHECK(picker.token == 2);
  CHECK(picker.loading);
  CHECK(picker.failed.empty());
  tick(h->app, Event{DownloadOfferDone{1, ladder_offer()}});
  CHECK(picker.loading);
  CHECK(picker.offer.rows.empty());

  const auto second = await_event<DownloadOfferFailed>(h->app, queue);
  REQUIRE(second.has_value());
  CHECK(second->token == 2);
  tick(h->app, Event{*second});
  REQUIRE_FALSE(picker.failed.empty());

  tick(h->app, Event{DownloadOfferDone{1, ladder_offer()}});
  CHECK_FALSE(picker.failed.empty());
  CHECK(picker.offer.rows.empty());
  tick(h->app, Event{DownloadOfferDone{2, ladder_offer()}});
  CHECK_FALSE(picker.loading);
  CHECK(picker.failed.empty());
  CHECK(picker.offer == ladder_offer());
  h->app.queue = nullptr;
}

TEST_CASE("download picker: the cursor starts on the row the download quality names") {
  auto h = HistoryHarness::make();
  land_grid(h->app);
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<NoStreamProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->deps.download_dir = temp_path("picker-cursor");
  h->app.queue = &queue;
  h->app.config.download_quality = "720";
  const DownloadPicker& picker = h->app.download_picker;

  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  CHECK(picker.draft.quality == Quality::P720);
  // The worker's own answer is dropped; the ladder stands in for it.
  REQUIRE(await_event<DownloadOfferFailed>(h->app, queue).has_value());
  tick(h->app, Event{DownloadOfferDone{picker.token, ladder_offer()}});
  REQUIRE_FALSE(picker.loading);
  CHECK(picker.cursor == 1);

  tick(h->app, Event{press(U'j')});
  CHECK(picker.cursor == 2);
  tick(h->app, Event{press(U'j')});
  CHECK(picker.cursor == 2);  // clamped at the last row.
  tick(h->app, Event{press(U'k')});
  CHECK(picker.cursor == 1);
  tick(h->app, Event{press(U'k')});
  tick(h->app, Event{press(U'k')});
  CHECK(picker.cursor == 0);  // and at the first.
  tick(h->app, Event{press(U'G')});
  CHECK(picker.cursor == 2);
  tick(h->app, Event{press(U'g')});
  CHECK(picker.cursor == 0);
  tick(h->app, Event{special_key(KeyEvent::Special::Down)});
  CHECK(picker.cursor == 1);
  tick(h->app, Event{special_key(KeyEvent::Special::Up)});
  CHECK(picker.cursor == 0);
  CHECK(picker.open);
  CHECK(h->app.downloads.jobs.empty());
  h->app.queue = nullptr;
}

TEST_CASE("download picker: Enter queues the row under the cursor") {
  auto h = HistoryHarness::make();
  land_grid(h->app);
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<NoStreamProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->deps.download_dir = temp_path("picker-enter");
  h->app.queue = &queue;
  h->app.config.download_quality = "720";
  const DownloadPicker& picker = h->app.download_picker;
  const DownloadQueue& dq = h->app.downloads;

  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  REQUIRE(await_event<DownloadOfferFailed>(h->app, queue).has_value());
  tick(h->app, Event{DownloadOfferDone{picker.token, ladder_offer()}});
  tick(h->app, Event{press(U'j')});
  REQUIRE(picker.cursor == 2);

  // No queue at Enter: the job is queued, and nothing starts it.
  h->app.queue = nullptr;
  const std::size_t toasts_before = h->app.toasts.size();
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK_FALSE(picker.open);
  REQUIRE(dq.jobs.size() == 1);
  {
    const DownloadJob& job = dq.jobs.front();
    CHECK(job.state == DownloadJob::State::Queued);
    CHECK(job.rung == Rung(480, 800000));
    CHECK(job.show_id == 700);
    CHECK(job.title == "Frieren");
    CHECK(job.episode == "1");
    CHECK(job.ordinal == 1);
    CHECK(job.translation == Translation::Sub);
    CHECK(job.provider_id == "frieren-700");
  }
  REQUIRE(h->app.toasts.size() == toasts_before + 1);
  CHECK(h->app.toasts.visible().back().text == "queued Frieren ep 1 \xC2\xB7 480p");

  // A stream with nothing to choose from is asked for the download quality.
  StreamOffer single;
  single.shape = StreamOffer::Shape::Single;
  OfferRow only;
  only.rung = Rung(1080);
  only.height = 1080;
  single.rows.push_back(only);
  h->app.episode.cursor = 1;
  h->app.queue = &queue;
  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  REQUIRE_FALSE(picker.job.has_value());
  CHECK(picker.draft.episode == "2");
  REQUIRE(await_event<DownloadOfferFailed>(h->app, queue).has_value());
  tick(h->app, Event{DownloadOfferDone{picker.token, single}});
  CHECK(picker.cursor == 0);
  h->app.queue = nullptr;
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK_FALSE(picker.open);
  REQUIRE(dq.jobs.size() == 2);
  CHECK(dq.jobs.back().episode == "2");
  CHECK(dq.jobs.back().state == DownloadJob::State::Queued);
  CHECK(dq.jobs.back().rung == Rung(Quality::P720));
  CHECK(h->app.toasts.visible().back().text == "queued Frieren ep 2 \xC2\xB7 1080p");
}

TEST_CASE("download picker: every other key and the mouse stop at it") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  h->app.pane = Pane::List;
  DownloadPicker& picker = h->app.download_picker;
  picker.open = true;
  picker.draft = job_for("1");
  picker.offer = ladder_offer();

  for (const char32_t c : {U'q', U'T', U'H', U'B', U'S', U'd', U'/', U'x'}) {
    tick(h->app, Event{press(c)});
  }
  tick(h->app, click(65, 0));  // the Transfers tab.
  tick(h->app, click(23, 0));  // the History tab.
  CHECK(picker.open);
  CHECK(picker.cursor == 0);
  CHECK(h->app.view == View::Browse);
  CHECK_FALSE(h->app.quit);
  CHECK(h->app.bar == BarMode::Idle);
  CHECK(h->app.downloads.jobs.empty());

  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK_FALSE(picker.open);
  CHECK(h->app.view == View::Browse);
}

TEST_CASE("download picker: a click picks a format, a second one or the hint takes it") {
  auto h = HistoryHarness::make();
  App& app = h->app;
  app.view = View::Browse;
  app.pane = Pane::List;
  DownloadPicker& picker = app.download_picker;
  const auto open = [&]() {
    picker = DownloadPicker{};
    picker.open = true;
    picker.draft = job_for("1");
    picker.draft.title = "Enter the Dragon";
    picker.offer = ladder_offer();
  };
  const auto at = [&](const std::string& text) {
    CellBuffer buf;
    draw(app, buf);
    const std::size_t pos = screen_text(buf).rfind(text);
    REQUIRE(pos != std::string::npos);
    const int row = buf.width() + 1;
    return std::pair<int, int>(static_cast<int>(pos) % row, static_cast<int>(pos) / row);
  };

  open();
  const auto [x480, y480] = at("480p");
  tick(app, click(x480, y480));
  CHECK(picker.cursor == 2);
  CHECK(app.downloads.jobs.empty());
  const auto [x720, y720] = at("720p");
  tick(app, click(x720, y720));  // another row: picked, not taken.
  CHECK(picker.cursor == 1);
  CHECK(app.downloads.jobs.empty());
  tick(app, click(x720, y720));
  CHECK_FALSE(picker.open);
  REQUIRE(app.downloads.jobs.size() == 1);
  CHECK(app.downloads.jobs.front().rung == Rung(720, 2000000));

  // The wheel moves, and parts two clicks.
  open();
  tick(app, click(x480, y480));
  tick(app, wheel(true, x480, y480));
  CHECK(picker.cursor == 1);
  tick(app, click(x480, y480));
  CHECK(picker.open);
  CHECK(picker.cursor == 2);

  // A title that starts with a key's name is a title.
  const auto [xt, yt] = at("Enter the Dragon");
  tick(app, click(xt, yt));
  CHECK(picker.open);

  click_hint(app, "enter download");
  CHECK_FALSE(picker.open);
  REQUIRE(app.downloads.jobs.size() == 2);
  CHECK(app.downloads.jobs.back().rung == Rung(480, 800000));

  // A list longer than the box: the row picked is the one taken, though
  // picking it moves the rows under the pointer.
  open();
  picker.offer.rows.clear();
  for (std::uint32_t i = 1; i <= 30; ++i) {
    OfferRow row;
    row.rung = Rung(i * 10 + 1000);
    row.height = i * 10 + 1000;
    picker.offer.rows.push_back(row);
  }
  picker.cursor = 29;
  const auto [xl, yl] = at("1280p");
  tick(app, click(xl, yl));
  CHECK(picker.cursor == 27);
  tick(app, click(xl, yl));
  CHECK_FALSE(picker.open);
  REQUIRE(app.downloads.jobs.size() == 3);
  CHECK(app.downloads.jobs.back().rung == Rung(1280));

  // A job's own face: cancel and retry are hints like the rest.
  open();
  picker.job = app.downloads.jobs.front().id;
  click_hint(app, "x cancel");
  const DownloadJob* job = app.downloads.find(*picker.job);
  REQUIRE(job != nullptr);
  CHECK(job->state == DownloadJob::State::Cancelled);
  app.tick_count += 10;
  click_hint(app, "r retry");
  job = app.downloads.find(*picker.job);
  REQUIRE(job != nullptr);
  CHECK(job->state == DownloadJob::State::Queued);
}

TEST_CASE("download picker: d over an episode that has a job opens that job") {
  auto h = HistoryHarness::make();
  land_grid(h->app);
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<NoStreamProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->deps.download_dir = temp_path("picker-job");
  h->app.queue = &queue;
  DownloadQueue& dq = h->app.downloads;
  const DownloadPicker& picker = h->app.download_picker;

  const std::uint64_t waiting = dq.add(job_for("1"));
  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  CHECK(picker.job == std::optional<std::uint64_t>(waiting));
  CHECK_FALSE(picker.loading);  // nothing asked of the stream.

  // x stops a job still wanted, then takes the stopped one off the list.
  tick(h->app, Event{press(U'x')});
  REQUIRE(dq.find(waiting) != nullptr);
  CHECK(dq.find(waiting)->state == DownloadJob::State::Cancelled);
  CHECK(picker.open);
  tick(h->app, Event{press(U'x')});
  CHECK(dq.find(waiting) == nullptr);
  CHECK_FALSE(picker.open);

  // r puts a failed one back in line; with no queue nothing starts it.
  const std::uint64_t failed = dq.add(job_for("1"));
  REQUIRE(dq.begin(failed, 0));
  dq.on_failed(failed, false, "disk error");
  REQUIRE(dq.find(failed)->state == DownloadJob::State::Failed);
  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  CHECK(picker.job == std::optional<std::uint64_t>(failed));
  h->app.queue = nullptr;
  tick(h->app, Event{press(U'r')});
  REQUIRE(dq.find(failed) != nullptr);
  CHECK(dq.find(failed)->state == DownloadJob::State::Queued);
  CHECK(picker.open);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK_FALSE(picker.open);

  // A finished job is not one: d asks the stream again.
  h->app.queue = &queue;
  h->app.episode.cursor = 1;
  const std::uint64_t done = dq.add(job_for("2"));
  REQUIRE(dq.begin(done, 0));
  dq.on_done(done, 4);
  REQUIRE(dq.find(done)->state == DownloadJob::State::Done);
  tick(h->app, Event{press(U'd')});
  REQUIRE(picker.open);
  CHECK_FALSE(picker.job.has_value());
  CHECK(picker.loading);
  CHECK(picker.draft.episode == "2");
  REQUIRE(await_event<DownloadOfferFailed>(h->app, queue).has_value());
  h->app.queue = nullptr;
}

TEST_CASE("downloads: the worker's reports move its job; reports for any other are dropped") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  DownloadQueue& dq = h->app.downloads;
  const std::string dest = "/tmp/shigoku-app-test-unused/700/sub/1.mp4";

  const std::uint64_t id = dq.add(job_for("1"));
  REQUIRE(dq.begin(id, 0));
  tick(h->app, Event{DownloadStarted{id, dest, 720u, 5000u}});
  REQUIRE(dq.find(id) != nullptr);
  CHECK(dq.find(id)->state == DownloadJob::State::Running);
  CHECK(dq.find(id)->dest == dest);
  CHECK(dq.find(id)->height == std::optional<std::uint32_t>(720));
  CHECK(dq.find(id)->estimate == 5000);
  tick(h->app, Event{DownloadProgress{id, 100, 400}});
  CHECK(dq.find(id)->bytes == 100);
  CHECK(dq.find(id)->total == 400);
  tick(h->app, Event{DownloadProgress{id, 150, 0}});
  CHECK(dq.find(id)->bytes == 150);
  CHECK(dq.find(id)->total == 400);  // an unknown total keeps the known one.

  // A job no worker holds yet, and one that does not exist.
  const std::uint64_t waiting = dq.add(job_for("2"));
  const std::size_t toasts_before = h->app.toasts.size();
  for (const std::uint64_t other : {waiting, std::uint64_t{999}}) {
    tick(h->app, Event{DownloadStarted{other, dest, 480u, 1u}});
    tick(h->app, Event{DownloadProgress{other, 9, 9}});
    tick(h->app, Event{DownloadDone{other, dest, 9}});
    tick(h->app, Event{DownloadFailed{other, DownloadOutcome::Fetch, "network unreachable"}});
  }
  CHECK(dq.jobs.size() == 2);
  REQUIRE(dq.find(waiting) != nullptr);
  CHECK(dq.find(waiting)->state == DownloadJob::State::Queued);
  CHECK(dq.find(waiting)->bytes == 0);
  CHECK(dq.find(id)->state == DownloadJob::State::Running);
  CHECK(dq.find(id)->bytes == 150);
  CHECK(h->app.toasts.size() == toasts_before);

  // Done: the file is the record now; the job leaves the list, and a picker
  // showing it closes.
  h->app.download_picker.open = true;
  h->app.download_picker.job = id;
  h->app.toasts = ToastQueue{};
  tick(h->app, Event{DownloadDone{id, dest, 400}});
  CHECK(dq.find(id) == nullptr);
  CHECK(dq.jobs.size() == 1);
  CHECK_FALSE(h->app.download_picker.open);
  REQUIRE(h->app.toasts.size() == 1);
  CHECK(h->app.toasts.visible().back().kind == ToastKind::Success);
  CHECK(h->app.toasts.visible().back().text == "downloaded Frieren ep 1");

  // A softsub that could not be saved is said, not dropped silently.
  const std::uint64_t subbed = dq.add(job_for("3"));
  REQUIRE(dq.begin(subbed, 0));
  h->app.toasts = ToastQueue{};
  tick(h->app, Event{DownloadDone{subbed, dest, 400, true}});
  CHECK(dq.find(subbed) == nullptr);
  REQUIRE(h->app.toasts.size() == 1);
  CHECK(h->app.toasts.visible().back().kind == ToastKind::Warning);
  CHECK(h->app.toasts.visible().back().text ==
        "downloaded Frieren ep 3 \xC2\xB7 subtitles not saved");

  // Each way a transfer can fail: the row's reason, and one toast.
  struct Failure {
    DownloadOutcome outcome;
    const char* detail;
    DownloadJob::State state;
    const char* reason;
    ToastKind kind;
    const char* toast;
  };
  const Failure failures[] = {
      {DownloadOutcome::Fetch, "network unreachable", DownloadJob::State::Failed,
       "network unreachable", ToastKind::Error, "download failed \xC2\xB7 network unreachable"},
      {DownloadOutcome::Io, "No space left on device", DownloadJob::State::Failed, "disk error",
       ToastKind::Error, "download failed \xC2\xB7 disk error"},
      {DownloadOutcome::Cancelled, "", DownloadJob::State::Cancelled, "", ToastKind::Info,
       "cancelled Frieren ep 3"},
      {DownloadOutcome::UnsafeUrl, "", DownloadJob::State::Failed, "unsafe url", ToastKind::Error,
       "download blocked \xC2\xB7 unsafe url"},
      {DownloadOutcome::UnsafeArg, "", DownloadJob::State::Failed, "unsafe stream field",
       ToastKind::Error, "download blocked \xC2\xB7 unsafe stream field"},
      {DownloadOutcome::FfmpegNotFound, "", DownloadJob::State::Failed, "ffmpeg not found",
       ToastKind::Warning, "install ffmpeg to download this stream"},
      {DownloadOutcome::Ffmpeg, "exited with 1", DownloadJob::State::Failed,
       "ffmpeg exited with 1", ToastKind::Error, "download failed \xC2\xB7 ffmpeg exited with 1"},
  };
  for (const Failure& f : failures) {
    const int outcome = static_cast<int>(f.outcome);
    CAPTURE(outcome);
    const std::uint64_t fid = dq.add(job_for("3"));
    REQUIRE(dq.begin(fid, 0));
    h->app.toasts = ToastQueue{};
    tick(h->app, Event{DownloadFailed{fid, f.outcome, f.detail}});
    const DownloadJob* job = dq.find(fid);
    REQUIRE(job != nullptr);
    CHECK(job->state == f.state);
    CHECK(job->error == f.reason);
    REQUIRE(h->app.toasts.size() == 1);
    CHECK(h->app.toasts.visible().back().kind == f.kind);
    CHECK(h->app.toasts.visible().back().text == f.toast);
  }
}

TEST_CASE("Transfers: T opens it, Esc goes back, its tab does what T does") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  tick(h->app, Event{press(U'T')});
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.pane == Pane::List);
  CHECK(h->app.view_trail == std::vector<View>{View::Browse});
  tick(h->app, Event{press(U'T')});  // already there: nothing.
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.view_trail == std::vector<View>{View::Browse});
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Browse);
  CHECK(h->app.view_trail.empty());

  tick(h->app, click(65, 0));  // [T]ransfers spans 60..70 on this 100-column screen.
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.view_trail == std::vector<View>{View::Browse});
}

TEST_CASE("Transfers: T from a page opened there leaves Esc its way back") {
  auto h = HistoryHarness::make();
  h->add(700, "Frieren", 12);
  const std::string root = temp_path("esc-back");
  wipe_tree(root);
  plant_file(root + "/700/sub/1.mp4", "abcd");
  h->deps.download_dir = root;
  h->app.view = View::Browse;

  tick(h->app, Event{press(U'T')});
  REQUIRE(h->app.view == View::Transfers);
  tick(h->app, Event{press(U' ')});
  REQUIRE(h->app.view == View::Detail);
  REQUIRE(h->app.detail_origin == View::Transfers);
  tick(h->app, Event{press(U'T')});
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.view_trail == std::vector<View>{View::Browse});
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Browse);

  // The same for any view's letter typed on a page opened over it.
  h->app.catalog.push_back(row_for(700, "Frieren"));
  h->app.list_cursor = 0;
  tick(h->app, Event{press(U'H')});
  REQUIRE(h->app.view == View::History);
  tick(h->app, Event{press(U'B')});
  REQUIRE(h->app.view_trail == std::vector<View>{View::History});
  tick(h->app, Event{press(U' ')});
  REQUIRE(h->app.view == View::Detail);
  tick(h->app, Event{press(U'B')});
  CHECK(h->app.view == View::Browse);
  CHECK(h->app.view_trail == std::vector<View>{View::History});
  wipe_tree(root);
}

TEST_CASE("Transfers: Space on a download opens its show's page") {
  auto h = HistoryHarness::make();
  h->add(700, "Frieren", 12);
  h->app.view = View::Browse;
  tick(h->app, Event{press(U'T')});
  REQUIRE(h->app.view == View::Transfers);

  DownloadJob unknown = job_for("1");
  unknown.show_id = 999;
  h->app.downloads.add(job_for("1"));
  h->app.downloads.add(std::move(unknown));
  REQUIRE(h->app.transfers.cursor == 0);
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Transfers);
  const Enrichment* shown = shigoku::tui::detail::selected_enrichment(h->app);
  REQUIRE(shown != nullptr);
  CHECK(shown->anilist_id == 700);
  CHECK_FALSE(h->app.download_picker.open);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  REQUIRE(h->app.view == View::Transfers);

  // A show neither the library nor the catalog cache holds has no page.
  tick(h->app, Event{press(U'j')});
  REQUIRE(h->app.transfers.cursor == 1);
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.toasts.visible().back().text == "no catalogue entry for this show");
}

TEST_CASE("Transfers keys: jk/gG walk the list, x stops then removes, r re-queues") {
  auto h = HistoryHarness::make();
  h->app.view = View::Browse;
  tick(h->app, Event{press(U'T')});
  REQUIRE(h->app.view == View::Transfers);

  // Nothing listed: the action keys have nothing to act on.
  const std::size_t toasts_before = h->app.toasts.size();
  for (const char32_t c : {U'x', U'r', U'X'}) tick(h->app, Event{press(c)});
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.downloads.jobs.empty());
  CHECK_FALSE(h->app.transfers.confirm_delete.has_value());
  CHECK_FALSE(h->app.download_picker.open);
  CHECK(h->app.toasts.size() == toasts_before);

  DownloadQueue& dq = h->app.downloads;
  const std::uint64_t a = dq.add(job_for("1"));
  const std::uint64_t b = dq.add(job_for("2"));
  const std::uint64_t c = dq.add(job_for("3"));
  const TransfersState& ts = h->app.transfers;
  REQUIRE(ts.cursor == 0);
  tick(h->app, Event{press(U'j')});
  CHECK(ts.cursor == 1);
  tick(h->app, Event{press(U'j')});
  tick(h->app, Event{press(U'j')});
  CHECK(ts.cursor == 2);  // clamped at the last row.
  tick(h->app, Event{press(U'k')});
  CHECK(ts.cursor == 1);
  tick(h->app, Event{press(U'G')});
  CHECK(ts.cursor == 2);
  tick(h->app, Event{press(U'g')});
  CHECK(ts.cursor == 0);

  // The last row: x stops it (still listed, now among the stopped), a second
  // x takes it off the list.
  tick(h->app, Event{press(U'G')});
  REQUIRE(ts.cursor == 2);
  tick(h->app, Event{press(U'x')});
  REQUIRE(dq.find(c) != nullptr);
  CHECK(dq.find(c)->state == DownloadJob::State::Cancelled);
  CHECK(ts.cursor == 2);
  tick(h->app, Event{press(U'x')});
  CHECK(dq.find(c) == nullptr);
  CHECK(ts.cursor == 1);  // pulled back onto the list.

  // r puts a stopped job back in line.
  tick(h->app, Event{press(U'x')});
  REQUIRE(dq.find(b) != nullptr);
  CHECK(dq.find(b)->state == DownloadJob::State::Cancelled);
  tick(h->app, Event{press(U'r')});
  CHECK(dq.find(b)->state == DownloadJob::State::Queued);
  REQUIRE(dq.find(a) != nullptr);
  CHECK(dq.find(a)->state == DownloadJob::State::Queued);
  CHECK(ts.cursor == 1);

  // Enter on a job opens it in the picker.
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.download_picker.open);
  CHECK(h->app.download_picker.job == std::optional<std::uint64_t>(b));
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK_FALSE(h->app.download_picker.open);
  CHECK(h->app.view == View::Transfers);
}

TEST_CASE("Transfers on disk: the library names the show, X then y deletes, Enter opens it") {
  auto h = HistoryHarness::make();
  h->add(700, "Frieren", 12);
  const std::string root = temp_path("on-disk");
  wipe_tree(root);
  const std::string finished = root + "/700/sub/1.mp4";
  const std::string partial = root + "/700/sub/2.mp4.part";
  plant_file(finished, "abcd");
  plant_file(partial, "ab");
  plant_file(root + "/hianime-86/sub/1.mp4", "abc");
  h->deps.download_dir = root;
  h->app.view = View::Browse;
  const TransfersState& ts = h->app.transfers;

  tick(h->app, Event{press(U'T')});
  REQUIRE(ts.disk.size() == 2);
  CHECK(ts.disk[0].folder == "700");
  CHECK(ts.disk[0].show_id == std::optional<std::int64_t>(700));
  CHECK(ts.disk[0].title == "Frieren");
  CHECK(ts.disk[0].entry.has_value());
  REQUIRE(ts.disk[0].files.size() == 2);
  CHECK(ts.disk[0].files[0].label == "1");
  CHECK(ts.disk[0].files[0].path == finished);
  CHECK(ts.disk[0].files[0].bytes == 4);
  CHECK_FALSE(ts.disk[0].files[0].partial);
  CHECK(ts.disk[0].files[1].label == "2");
  CHECK(ts.disk[0].files[1].path == partial);
  CHECK(ts.disk[0].files[1].partial);
  CHECK(ts.disk[1].title == "hianime-86");
  CHECK_FALSE(ts.disk[1].show_id.has_value());
  CHECK_FALSE(ts.disk[1].entry.has_value());
  REQUIRE(ts.cursor == 0);  // the show row.

  tick(h->app, Event{press(U'X')});
  CHECK_FALSE(ts.confirm_delete.has_value());  // a show row has no file.

  // A finished file arms; any key but y disarms, and goes no further.
  tick(h->app, Event{press(U'j')});
  REQUIRE(ts.cursor == 1);
  tick(h->app, Event{press(U'X')});
  CHECK(ts.confirm_delete == std::optional<std::string>(finished));
  tick(h->app, Event{press(U'j')});
  CHECK_FALSE(ts.confirm_delete.has_value());
  CHECK(ts.cursor == 1);
  CHECK(path_exists(finished));

  // X, a repeated X, then y: the file goes and the rescan drops it.
  tick(h->app, Event{press(U'X')});
  tick(h->app, Event{press(U'X')});
  CHECK(ts.confirm_delete == std::optional<std::string>(finished));
  tick(h->app, Event{press(U'y')});
  CHECK_FALSE(ts.confirm_delete.has_value());
  CHECK_FALSE(path_exists(finished));
  CHECK(path_exists(partial));
  REQUIRE(ts.disk.size() == 2);
  REQUIRE(ts.disk[0].files.size() == 1);
  CHECK(ts.disk[0].files[0].path == partial);
  CHECK(h->app.toasts.visible().back().text == "deleted");
  CHECK(ts.cursor == 0);  // back on the show.

  // Enter and Space on the show row open its page; Esc comes back.
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Transfers);
  const Enrichment* shown = shigoku::tui::detail::selected_enrichment(h->app);
  REQUIRE(shown != nullptr);
  CHECK(shown->anilist_id == 700);
  CHECK(h->app.episode.for_id == 700);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.pane == Pane::List);
  CHECK(ts.cursor == 0);
  tick(h->app, Event{press(U' ')});
  CHECK(h->app.view == View::Detail);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  CHECK(h->app.view == View::Transfers);

  // An unfinished file has nothing to play: Enter opens the show's page.
  tick(h->app, Event{press(U'j')});
  REQUIRE(ts.cursor == 1);
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Detail);
  tick(h->app, Event{special_key(KeyEvent::Special::Escape)});
  REQUIRE(h->app.view == View::Transfers);

  // A folder the library does not know has no page.
  tick(h->app, Event{press(U'g')});
  tick(h->app, Event{press(U'j')});
  tick(h->app, Event{press(U'j')});
  REQUIRE(ts.cursor == 2);
  const std::size_t toasts_before = h->app.toasts.size();
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Transfers);
  CHECK(h->app.toasts.size() == toasts_before + 1);
  CHECK(h->app.toasts.visible().back().text == "no catalogue entry for this folder");

  // Nor does X arm anything on a job row.
  (void)h->app.downloads.add(job_for("5"));
  tick(h->app, Event{press(U'g')});
  REQUIRE(ts.cursor == 0);
  tick(h->app, Event{press(U'X')});
  CHECK_FALSE(ts.confirm_delete.has_value());

  wipe_tree(root);
}

TEST_CASE("Transfers: Enter plays a finished file, one play at a time") {
  auto h = HistoryHarness::make();
  h->add(700, "Frieren", 12);
  const std::string root = temp_path("play");
  const std::string sockets = temp_path("play-sockets");
  wipe_tree(root);
  wipe_tree(sockets);
  plant_file(root + "/700/sub/1.mp4", "abcd");
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<NoStreamProvider>());
  const ProviderRegistry registry(std::move(providers));
  EventQueue queue;
  h->deps.registry = &registry;
  h->deps.download_dir = root;
  h->deps.mpv_path = root + "/no-such-mpv";
  h->deps.socket_dir = sockets;
  h->app.queue = &queue;
  h->app.view = View::Browse;

  tick(h->app, Event{press(U'T')});
  REQUIRE(h->app.transfers.disk.size() == 1);
  tick(h->app, Event{press(U'j')});
  REQUIRE(h->app.transfers.cursor == 1);
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.play.active);
  CHECK(h->app.play.from_disk);
  CHECK(h->app.play.for_id == 700);
  CHECK(h->app.play.episode == "1");
  CHECK(h->app.play.episode_index == 1);
  CHECK(h->app.play.translation == Translation::Sub);
  CHECK(h->app.play.provider.empty());
  CHECK(h->app.toasts.visible().back().text == "playing Frieren ep 1");

  // The file a play holds is not deleted under it.
  tick(h->app, Event{press(U'X')});
  CHECK_FALSE(h->app.transfers.confirm_delete.has_value());
  CHECK(h->app.toasts.visible().back().text == "can't delete, currently playing");

  // A second Enter while it plays only says so.
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.play.active);
  CHECK(h->app.toasts.visible().back().text == "something is already playing");

  // No player at that path: the worker says so and the play ends.
  const auto ended = await_event<PlayErrorEvent>(h->app, queue);
  REQUIRE(ended.has_value());
  CHECK(ended->for_id == 700);
  CHECK(ended->episode == "1");
  tick(h->app, Event{*ended});
  CHECK_FALSE(h->app.play.active);
  h->app.queue = nullptr;
  wipe_tree(root);
  wipe_tree(sockets);
}

TEST_CASE("downloads render: the cell's arrow, the line under the grid, the chip, the prompt") {
  auto h = HistoryHarness::make();
  land_grid(h->app);
  DownloadQueue& dq = h->app.downloads;
  const std::uint64_t running = dq.add(job_for("1"));
  REQUIRE(dq.begin(running, 0));
  dq.on_started(running, "/tmp/shigoku-app-test-unused/700/sub/1.mp4", 720u, 0);
  dq.on_progress(running, 100ull * 1024 * 1024, 400ull * 1024 * 1024);
  const std::uint64_t failed = dq.add(job_for("3"));
  REQUIRE(dq.begin(failed, 0));
  dq.on_failed(failed, false, "disk error");

  std::vector<std::pair<int, int>> origin(3, {-1, -1});
  for (int y = 0; y < 24; ++y) {
    for (int x = 0; x < 100; ++x) {
      if (const auto c = shigoku::tui::detail::episode_cell_at(h->app, x, y);
          c.has_value() && *c < origin.size() && origin[*c].first < 0) {
        origin[*c] = {x, y};
      }
    }
  }
  for (const auto& [ox, oy] : origin) REQUIRE(ox >= 0);

  CellBuffer buf;
  draw(h->app, buf);
  // "[1" then the arrow where the bracket closes; idle and failed cells keep it.
  CHECK(buf.at(origin[0].first + 2, origin[0].second).glyph == kDownArrow);
  CHECK(buf.at(origin[1].first + 2, origin[1].second).glyph == U']');
  CHECK(buf.at(origin[2].first + 2, origin[2].second).glyph == U']');
  CHECK(screen_text(buf).find("ep 1  100 MB / 400 MB  25%") != std::string::npos);
  const auto chip_x = [&]() {
    for (int x = 0; x + 1 < buf.width(); ++x) {
      if (buf.at(x, 0).glyph == kDownArrow && buf.at(x + 1, 0).glyph == U'1') return x;
    }
    return -1;
  };
  CHECK(chip_x() >= 0);

  // Nothing waiting or in flight: no arrow, no line, no chip.
  dq.on_failed(running, true, "");
  draw(h->app, buf);
  CHECK(buf.at(origin[0].first + 2, origin[0].second).glyph == U']');
  CHECK(screen_text(buf).find("100 MB / 400 MB") == std::string::npos);
  bool arrow_on_top = false;
  for (int x = 0; x < buf.width(); ++x) {
    if (buf.at(x, 0).glyph == kDownArrow) arrow_on_top = true;
  }
  CHECK_FALSE(arrow_on_top);

  // An armed file delete owns the bottom bar.
  h->app.view = View::Transfers;
  h->app.pane = Pane::List;
  DiskShow show;
  show.folder = "700";
  show.show_id = 700;
  show.title = "Frieren";
  DiskFile file;
  file.label = "1";
  file.path = "/tmp/shigoku-app-test-unused/700/sub/1.mp4";
  file.bytes = 4;
  show.files.push_back(file);
  h->app.transfers.disk.push_back(show);
  h->app.transfers.confirm_delete = file.path;
  draw(h->app, buf);
  const std::string armed = screen_row(buf, buf.height() - 1);
  CHECK(armed.find("[!] delete \"Frieren ep 1\"? the file is removed") != std::string::npos);
  CHECK(armed.find("y confirm") != std::string::npos);
  h->app.transfers.confirm_delete = std::nullopt;
  draw(h->app, buf);
  const std::string idle = screen_row(buf, buf.height() - 1);
  CHECK(idle.find("the file is removed") == std::string::npos);
  CHECK(idle.find("x cancel/remove") != std::string::npos);

  const std::string help = detail::idle_help(View::Transfers, Pane::List);
  CHECK(help.find("x cancel") != std::string::npos);
  CHECK(help.find("r retry") != std::string::npos);
  CHECK(help.find("X delete") != std::string::npos);
}

// --- History order: the `o` key, the header tag, the title language ---------

TEST_CASE("o flips History between latest activity and title, and remembers it") {
  auto h = HistoryHarness::make();
  const std::string path =
      "/tmp/shigoku-app-test-" + std::to_string(static_cast<long>(::getpid())) + "-sort.json";
  std::remove(path.c_str());
  h->app.config_file = path;
  h->add(1, "Zulu", 12);
  h->add(2, "alpha", 12);
  h->add(3, "Mike", 12);
  // The status edits date all three alike; the later play lifts the first.
  for (std::int64_t aid : {1, 2, 3}) {
    REQUIRE(h->store.set_list_status(aid, ListStatus::Watching, 600).has_value());
  }
  REQUIRE(h->store.record_finish(1, Translation::Sub, "1", 1, 96.0, 100.0, std::nullopt, 700)
              .has_value());
  h->reload();
  REQUIRE(h->app.history.sort == HistorySort::Recent);
  CHECK(nav_ids(h->app.history) == std::vector<std::int64_t>{1, 2, 3});
  REQUIRE(h->app.history.select_aid(3, 24));

  tick(h->app, Event{press(U'o')});
  CHECK(h->app.history.sort == HistorySort::Title);
  CHECK(nav_ids(h->app.history) == std::vector<std::int64_t>{2, 3, 1});
  REQUIRE(h->app.history.selected() != nullptr);
  CHECK(h->app.history.selected()->enrichment.anilist_id == 3);
  CHECK(h->app.config.history_sort == "title");
  CHECK(h->app.toasts.visible().back().text == "sorted by title");
  CHECK(h->app.toasts.visible().back().kind == ToastKind::Info);
  CHECK(Config::load(path).history_sort == "title");

  // The loader reads the order back from the config.
  h->reload();
  CHECK(h->app.history.sort == HistorySort::Title);
  CHECK(nav_ids(h->app.history) == std::vector<std::int64_t>{2, 3, 1});

  tick(h->app, Event{press(U'o')});
  CHECK(h->app.history.sort == HistorySort::Recent);
  CHECK(nav_ids(h->app.history) == std::vector<std::int64_t>{1, 2, 3});
  CHECK(h->app.history.selected()->enrichment.anilist_id == 3);
  CHECK(h->app.config.history_sort == "recent");
  CHECK(h->app.toasts.visible().back().text == "sorted by latest activity");
  CHECK(Config::load(path).history_sort == "recent");

  // Only the History list takes it.
  h->app.pane = Pane::Detail;
  tick(h->app, Event{press(U'o')});
  CHECK(h->app.history.sort == HistorySort::Recent);
  h->app.pane = Pane::List;
  h->app.view = View::Browse;
  tick(h->app, Event{press(U'o')});
  CHECK(h->app.history.sort == HistorySort::Recent);
  CHECK(h->app.config.history_sort == "recent");
  std::remove(path.c_str());
}

TEST_CASE("History names the title order on its first header only") {
  auto h = HistoryHarness::make();
  h->add(1, "Alpha", 12);
  h->add(2, "Beta", 12);
  REQUIRE(h->store.set_list_status(2, ListStatus::Completed, 60).has_value());
  h->reload();
  CellBuffer buf(100, 24);
  auto row_with = [&](std::string_view needle) {
    for (int y = 0; y < buf.height(); ++y) {
      if (screen_row(buf, y).find(needle) != std::string::npos) return y;
    }
    return -1;
  };
  draw(h->app, buf);
  CHECK(row_with("by title") < 0);
  CHECK(row_with("o latest") < 0);
  const CellBuffer recent = buf;

  h->app.history.set_sort(HistorySort::Title);  // the key's toast would change the frame.
  draw(h->app, buf);
  const int first = row_with("planning (1)");
  const int second = row_with("completed (1)");
  REQUIRE(first >= 0);
  REQUIRE(second > first);
  const std::string head = screen_row(buf, first);
  CHECK(head.find("by title") != std::string::npos);
  CHECK(head.find("o latest") != std::string::npos);
  CHECK(head.find("o latest") + 8 <= static_cast<std::size_t>(2 + pane_split(100).list_w));
  CHECK(buf.at(static_cast<int>(head.find("by title")), first).fg == theme::fg3);
  CHECK(screen_row(buf, second).find("by title") == std::string::npos);
  // Everything but that one header reads as it did in the default order.
  for (int y = 0; y < buf.height(); ++y) {
    if (y == first) continue;
    for (int x = 0; x < buf.width(); ++x) CHECK(buf.at(x, y) == recent.at(x, y));
  }
}

TEST_CASE("a title-language change in Settings re-sorts a History in title order") {
  auto h = HistoryHarness::make();
  h->add(1, "Zeta", 12);
  h->add(2, "Mu", 12);
  Enrichment e1;
  e1.anilist_id = 1;
  e1.title_romaji = "Zeta";
  e1.title_english = "Apple";
  REQUIRE(h->store.patch_show_enrichment(e1, /*stamp_fresh=*/false, 70).has_value());
  Enrichment e2;
  e2.anilist_id = 2;
  e2.title_romaji = "Mu";
  e2.title_english = "Banana";
  REQUIRE(h->store.patch_show_enrichment(e2, /*stamp_fresh=*/false, 70).has_value());
  h->app.config.history_sort = "title";
  h->reload();
  REQUIRE(h->app.history.sort == HistorySort::Title);
  CHECK(nav_ids(h->app.history) == std::vector<std::int64_t>{2, 1});
  REQUIRE(h->app.history.select_aid(2, 24));

  h->app.view = View::Settings;
  h->app.settings.select(settings_row_index(SettingsRowId::TitleLanguage));
  tick(h->app, Event{press(U'l')});
  REQUIRE(h->app.config.title_language == "english");
  CHECK(h->app.history.title_language == TitleLanguage::English);
  CHECK(nav_ids(h->app.history) == std::vector<std::int64_t>{1, 2});
  CHECK(h->app.history.selected()->enrichment.anilist_id == 2);
}

// --- Discover cards: the list state ------------------------------------------

namespace {

// The UTF-8 text of `w` cells of row `y` from column `x`.
std::string cells_utf8(const CellBuffer& buf, int x, int y, int w) {
  std::string out;
  for (int cx = x; cx < x + w; ++cx) {
    const Cell& c = buf.at(cx, y);
    if (c.continuation) continue;
    encode_utf8(c.glyph == 0 ? U' ' : c.glyph, out);
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

CatalogRow card_show(std::int64_t aid, std::optional<std::int64_t> mal, std::string_view title) {
  Enrichment e;
  e.anilist_id = aid;
  e.mal_id = mal;
  e.title_romaji = std::string(title);
  e.kind = "TV";
  e.total_episodes = 12;
  e.genres = {"Romance"};
  return CatalogRow{e};
}

void set_history(App& app, std::vector<Show> rows) {
  app.history.resume.assign(rows.size(), std::nullopt);
  app.history.rows = std::move(rows);
  app.history.rebuild(std::nullopt);
}

void feed_discover(App& app, std::vector<CatalogRow> rows) {
  app.discover.on_feed(DiscoverAxis::Trending, 1, std::move(rows), /*has_next=*/false, nullptr,
                       500, app.discover.filter_gen());
}

// Card `i`'s cover cell on a cols x 24 frame (draw_discover's geometry).
Rect card_rect(const App& app, std::size_t i, int cols) {
  const GridGeo geo = grid_geo(cols, 21, app.cover_caps.cell);
  return card_cover_rect(geo, i, 0, 2, 4, cols, 23);
}

}  // namespace

TEST_CASE("Discover cards: a show not on the list draws its caption as before") {
  auto h = HistoryHarness::make();
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(500, 50, "Unlisted"), card_show(501, 51, "Other")});
  CellBuffer before(100, 24);
  draw(h->app, before);
  Show elsewhere = history_show(900, "Elsewhere", ListStatus::Watching, 3);
  elsewhere.enrichment.mal_id = 90;
  set_history(h->app, {elsewhere});
  CellBuffer after(100, 24);
  draw(h->app, after);
  for (int y = 4; y < 23; ++y) {
    for (int x = 0; x < 100; ++x) CHECK(after.at(x, y) == before.at(x, y));
  }
  const Rect r = card_rect(h->app, 1, 100);
  REQUIRE_FALSE(r.empty());
  const int fmt = r.y + r.h + 2;
  CHECK(cells_utf8(after, r.x, fmt, r.w).rfind("TV \xC2\xB7 12ep", 0) == 0);
  CHECK(after.at(r.x + r.w - 1, fmt).glyph == U'♥');  // the genre glyph.
  CHECK(after.at(r.x, r.y + r.h + 1).fg == theme::fg);
}

TEST_CASE("Discover cards: a listed show's third caption row says where it stands") {
  struct Case {
    ListStatus status;
    std::uint32_t progress;
    std::optional<std::uint32_t> total;
    const char* line;
    bool receded;
  };
  const Case cases[] = {
      {ListStatus::Watching, 5, 12, "\xE2\x96\xB8 watching 5/12", false},
      {ListStatus::Watching, 5, std::nullopt, "\xE2\x96\xB8 watching ep 5", false},
      {ListStatus::Watching, 0, 12, "\xE2\x96\xB8 watching", false},
      {ListStatus::Paused, 3, 12, "\xE2\x97\x90 paused 3/12", false},
      {ListStatus::Paused, 0, 12, "\xE2\x97\x90 paused", false},
      {ListStatus::Planning, 0, 12, "\xE2\x97\x8B planned", false},
      {ListStatus::Completed, 12, 12, "\xE2\x97\x8F completed", true},
      {ListStatus::Dropped, 4, 12, "\xC2\xB7 dropped", true},
  };
  auto h = HistoryHarness::make();
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(500, 50, "Selected"), card_show(501, 51, "Listed")});
  CellBuffer plain(100, 24);
  draw(h->app, plain);
  const Rect r = card_rect(h->app, 1, 100);
  REQUIRE_FALSE(r.empty());
  const int rank_y = r.y + r.h;
  for (const Case& c : cases) {
    CAPTURE(c.line);
    Show row = history_show(501, "Listed", c.status, c.progress);
    row.enrichment.total_episodes = c.total;
    set_history(h->app, {row});
    CellBuffer buf(100, 24);
    draw(h->app, buf);
    CHECK(cells_utf8(buf, r.x, rank_y + 2, r.w) == c.line);
    CHECK(buf.at(r.x, rank_y + 2).fg == (c.receded ? theme::fg3 : theme::focus));
    CHECK(buf.at(r.x + 2, rank_y + 2).fg == (c.receded ? theme::fg3 : theme::fg));
    CHECK(buf.at(r.x, rank_y + 1).fg == (c.receded ? theme::fg3 : theme::fg));
    // The rank row and the cover cell are untouched.
    for (int y = r.y; y <= rank_y; ++y) {
      for (int x = r.x - 1; x < r.x + r.w; ++x) CHECK(buf.at(x, y) == plain.at(x, y));
    }
  }

  // A finished show recedes only while it is not the one selected.
  Show done = history_show(500, "Selected", ListStatus::Completed, 12);
  set_history(h->app, {done});
  CellBuffer buf(100, 24);
  draw(h->app, buf);
  const Rect r0 = card_rect(h->app, 0, 100);
  CHECK(buf.at(r0.x, r0.y + r0.h + 1).fg == theme::focus);
  CHECK(cells_utf8(buf, r0.x, r0.y + r0.h + 2, r0.w) == "\xE2\x97\x8F completed");
}

TEST_CASE("Discover cards: a narrow card keeps the count, and a twin is found by its MAL id") {
  auto h = HistoryHarness::make();
  h->app.view = View::Discover;
  h->app.win = WinSize{70, 24, 0, 0};
  feed_discover(h->app, {card_show(500, 50, "First"), card_show(501, 51, "Second")});
  const Rect r = card_rect(h->app, 1, 70);
  REQUIRE_FALSE(r.empty());
  REQUIRE(r.w == 14);
  const int line_y = r.y + r.h + 2;

  // The MyAnimeList import's synthetic row: another id, the same MAL id.
  Show twin = history_show(-51, "Second", ListStatus::Watching, 5);
  twin.enrichment.mal_id = 51;
  set_history(h->app, {twin});
  CellBuffer buf(70, 24);
  draw(h->app, buf);
  CHECK(cells_utf8(buf, r.x, line_y, r.w) == "\xE2\x96\xB8 5/12");
  twin.enrichment.total_episodes = std::nullopt;
  set_history(h->app, {twin});
  draw(h->app, buf);
  CHECK(cells_utf8(buf, r.x, line_y, r.w) == "\xE2\x96\xB8 ep 5");
  // A full form that fits stays full.
  twin.list_status = ListStatus::Paused;
  twin.progress = 3;
  twin.enrichment.total_episodes = 12;
  set_history(h->app, {twin});
  draw(h->app, buf);
  CHECK(cells_utf8(buf, r.x, line_y, r.w) == "\xE2\x97\x90 paused 3/12");
}

// --- P on Discover: add, already listed, the synthetic twin ------------------

TEST_CASE("P on Discover: a fresh add lands on the list and the card shows it") {
  auto h = HistoryHarness::make();
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(600, 60, "Fresh")});
  tick(h->app, Event{press(U'P')});
  auto g = h->store.get_show(600);
  REQUIRE(g.has_value());
  REQUIRE(g->has_value());
  CHECK((*g)->list_status == ListStatus::Planning);
  CHECK(h->app.toasts.visible().back().text == "added to your list \xC2\xB7 planned");
  const Show* listed = h->app.history.find(h->app.discover.slot().entries[0].meta);
  REQUIRE(listed != nullptr);
  CHECK(list_state_text(*listed) == "planned");
}

TEST_CASE("P on Discover: a show already on the list is not written again") {
  auto h = HistoryHarness::make();
  h->add(601, "Listed", 12);
  REQUIRE(h->store.restore_list_status(601, ListStatus::Watching, 5, 60).has_value());
  h->reload();
  h->app.auth.mal.access_token = "live-mal-token-value";  // undated: usable.
  const auto before = h->store.get_show(601);
  REQUIRE(before.has_value());
  REQUIRE(before->has_value());
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(601, std::nullopt, "Listed")});

  tick(h->app, Event{press(U'P')});
  CHECK(h->app.toasts.visible().back().text == "already on your list \xC2\xB7 watching 5/12");
  CHECK(h->app.toasts.visible().back().kind == ToastKind::Info);
  const auto after = h->store.get_show(601);
  REQUIRE(after->has_value());
  CHECK(**after == **before);
  CHECK(h->app.sync_flush_deadline == 0);
}

TEST_CASE("P on Discover: the synthetic twin takes the show's id, no second row") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(synthetic_show(555), 50).has_value());
  REQUIRE(h->store.restore_list_status(-555, ListStatus::Watching, 3, 60).has_value());
  h->reload();
  h->app.auth.mal.access_token = "live-mal-token-value";
  h->app.view = View::Discover;
  feed_discover(h->app, {CatalogRow{real_show(555, 9555)}});

  tick(h->app, Event{press(U'P')});
  CHECK_FALSE(h->store.get_show(-555)->has_value());
  auto g = h->store.get_show(9555);
  REQUIRE(g->has_value());
  CHECK((*g)->list_status == ListStatus::Watching);
  CHECK((*g)->progress == 3);
  CHECK((*g)->library_added_at.has_value());
  CHECK((*g)->enrichment.title_romaji == "Real Title");
  auto all = h->store.list_history();
  REQUIRE(all.has_value());
  CHECK(all->size() == 1);
  REQUIRE(h->app.history.rows.size() == 1);
  CHECK(h->app.history.rows[0].enrichment.anilist_id == 9555);
  CHECK(h->app.toasts.visible().back().text == "already on your list \xC2\xB7 watching 3/24");
  CHECK(h->app.sync_flush_deadline != 0);
}

TEST_CASE("P on Discover: a twin busy playing stays as it is") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(synthetic_show(557), 50).has_value());
  h->reload();
  h->app.play.active = true;
  h->app.play.for_id = -557;
  h->app.view = View::Discover;
  feed_discover(h->app, {CatalogRow{real_show(557, 9557)}});

  tick(h->app, Event{press(U'P')});
  CHECK(h->store.get_show(-557)->has_value());
  CHECK_FALSE(h->store.get_show(9557)->has_value());
  CHECK(h->app.toasts.visible().back().text == "already on your list \xC2\xB7 planned");
}

TEST_CASE("opening a Discover card re-keys its synthetic twin before the grid engages") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(synthetic_show(556), 50).has_value());
  REQUIRE(h->store.restore_list_status(-556, ListStatus::Paused, 2, 60).has_value());
  h->reload();
  h->app.view = View::Discover;
  feed_discover(h->app, {CatalogRow{real_show(556, 9556)}});

  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  CHECK(h->app.view == View::Detail);
  CHECK(h->app.detail_origin == View::Discover);
  CHECK_FALSE(h->store.get_show(-556)->has_value());
  auto g = h->store.get_show(9556);
  REQUIRE(g->has_value());
  CHECK((*g)->list_status == ListStatus::Paused);
  CHECK((*g)->progress == 2);
  CHECK(h->app.episode.for_id == 9556);
  REQUIRE(h->app.history.rows.size() == 1);
  CHECK(h->app.history.rows[0].enrichment.anilist_id == 9556);
}

// --- Sync: what MyAnimeList did not take, and the renewable sign-in ----------

TEST_CASE("sync flushed: changes MyAnimeList did not take raise one warning") {
  {
    auto h = HistoryHarness::make();
    SyncFlushed s;
    s.outcome = SyncOutcome::Completed;
    s.mal_unsent = 3;
    tick(h->app, Event{s});
    REQUIRE(h->app.toasts.size() == 1);
    CHECK(h->app.toasts.visible().back().text == "3 changes not sent to MyAnimeList");
    CHECK(h->app.toasts.visible().back().kind == ToastKind::Warning);
  }
  {
    auto h = HistoryHarness::make();
    SyncFlushed s;
    s.outcome = SyncOutcome::Completed;
    s.mal_unsent = 1;
    tick(h->app, Event{s});
    REQUIRE(h->app.toasts.size() == 1);
    CHECK(h->app.toasts.visible().back().text == "1 change not sent to MyAnimeList");
  }
  {
    // The refused sign-in says it all: no second warning beside it.
    auto h = HistoryHarness::make();
    SyncFlushed s;
    s.outcome = SyncOutcome::Completed;
    s.mal_unauthorized = true;
    s.mal_unsent = 2;
    tick(h->app, Event{s});
    REQUIRE(h->app.toasts.size() == 1);
    CHECK(h->app.toasts.visible().back().text ==
          "MyAnimeList sign-in expired; reconnect under Settings");
  }
  {
    auto h = HistoryHarness::make();
    SyncFlushed s;
    s.outcome = SyncOutcome::Completed;
    s.mal_pushed = 2;
    tick(h->app, Event{s});
    REQUIRE(h->app.toasts.size() == 1);
    CHECK(h->app.toasts.visible().back().text == "\xE2\x86\x91 2 to MyAnimeList");
  }
}

TEST_CASE("sync gate: a MyAnimeList token past its date still arms the flush if renewable") {
  auto arm = [](bool with_refresh) {
    auto h = HistoryHarness::make();
    h->add(1, "Show", 12);
    h->reload();
    h->app.auth.mal.access_token = "expired-access-token";
    if (with_refresh) h->app.auth.mal.refresh_token = "refresh-token-value";
    h->app.auth.mal.expires_at = test_now_secs() - 60;
    REQUIRE(h->app.sync_flush_deadline == 0);
    tick(h->app, Event{press(U'w')});
    auto g = h->store.get_show(1);
    REQUIRE(g->has_value());
    CHECK((*g)->list_status == ListStatus::Watching);  // the edit lands either way.
    return h->app.sync_flush_deadline;
  };
  CHECK(arm(true) == kSyncFlushTicks);
  CHECK(arm(false) == 0);
}

TEST_CASE("a counted play reloads History, so the card it was played from shows it") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.ensure_show(610, "Played", std::nullopt, 12, std::nullopt).has_value());
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(610, std::nullopt, "Played")});
  const Enrichment& card = h->app.discover.slot().entries[0].meta;
  REQUIRE(h->app.history.find(card) == nullptr);
  h->app.play.active = true;
  h->app.play.for_id = 610;
  h->app.play.episode = "1";
  h->app.play.episode_index = 1;
  h->app.play.duration = 1400.0;
  tick(h->app, Event{PlayDone{1395.0, 610, "1"}});
  const Show* listed = h->app.history.find(card);
  REQUIRE(listed != nullptr);
  CHECK(listed->last_watched_at.has_value());
}

// --- P on a show's page -------------------------------------------------------

TEST_CASE("P on a show's page opened from Discover adds the show") {
  auto h = HistoryHarness::make();
  h->app.auth.mal.access_token = "live-mal-token-value";
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(620, 62, "Zoomed Fresh")});
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(h->app.view == View::Detail);
  REQUIRE(h->app.detail_origin == View::Discover);
  REQUIRE_FALSE(h->store.get_show(620)->has_value());

  tick(h->app, Event{press(U'P')});
  auto g = h->store.get_show(620);
  REQUIRE(g->has_value());
  CHECK((*g)->library_added_at.has_value());
  CHECK((*g)->list_status == ListStatus::Planning);
  CHECK(h->app.toasts.visible().back().text == "added to your list \xC2\xB7 planned");
  CHECK(h->app.sync_flush_deadline != 0);
  CHECK(h->app.view == View::Detail);  // the page stays up.
}

TEST_CASE("a show's page offers P plan only while the show is on no list") {
  auto h = HistoryHarness::make();
  h->app.win = WinSize{120, 30, 0, 0};
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(623, 63, "Unlisted")});
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(h->app.view == View::Detail);
  auto offers_plan = [&] {
    CellBuffer buf;
    draw(h->app, buf);
    for (int y = 0; y < buf.height(); ++y) {
      std::string row;
      for (int x = 0; x < buf.width(); ++x) row += static_cast<char>(buf.at(x, y).glyph & 0x7F);
      if (row.find("enter play") != std::string::npos) {
        return row.find("P plan") != std::string::npos;
      }
    }
    return false;
  };
  CHECK(offers_plan());
  tick(h->app, Event{press(U'P')});
  REQUIRE(h->app.history.find(card_show(623, 63, "Unlisted").meta) != nullptr);
  CHECK_FALSE(offers_plan());
}

TEST_CASE("P on the page of a show already listed says so and writes nothing") {
  auto h = HistoryHarness::make();
  h->add(621, "Listed", 12);
  REQUIRE(h->store.restore_list_status(621, ListStatus::Watching, 4, 60).has_value());
  h->reload();
  h->app.auth.mal.access_token = "live-mal-token-value";
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(621, std::nullopt, "Listed")});
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(h->app.view == View::Detail);
  const auto before = h->store.get_show(621);
  REQUIRE(before->has_value());

  tick(h->app, Event{press(U'P')});
  CHECK(h->app.toasts.visible().back().text == "already on your list \xC2\xB7 watching 4/12");
  const auto after = h->store.get_show(621);
  REQUIRE(after->has_value());
  CHECK(**after == **before);
  CHECK(h->app.sync_flush_deadline == 0);
}

TEST_CASE("P on a page opened from History is not History's re-plan") {
  auto h = HistoryHarness::make();
  h->add(622, "Mine", 12);
  REQUIRE(h->store.restore_list_status(622, ListStatus::Paused, 2, 60).has_value());
  h->reload();
  const auto before = h->store.get_show(622);
  REQUIRE(before->has_value());

  // The zoom over the History row: P only says where it stands.
  tick(h->app, Event{press(U' ')});
  REQUIRE(h->app.view == View::Detail);
  REQUIRE(h->app.detail_origin == View::History);
  tick(h->app, Event{press(U'P')});
  CHECK(h->app.toasts.visible().back().text == "already on your list \xC2\xB7 paused 2/12");
  CHECK(**h->store.get_show(622) == **before);

  // History's own detail pane keeps P inert: the re-plan is the list's.
  tick(h->app, Event{press(U' ')});  // back out of the zoom.
  REQUIRE(h->app.view == View::History);
  h->app.pane = Pane::Detail;
  const std::size_t toasts = h->app.toasts.size();
  tick(h->app, Event{press(U'P')});
  CHECK(h->app.toasts.size() == toasts);
  CHECK((*h->store.get_show(622))->list_status == ListStatus::Paused);
}

TEST_CASE("P does nothing while a character page is up") {
  auto h = HistoryHarness::make();
  h->app.view = View::Discover;
  feed_discover(h->app, {card_show(623, 63, "Cast Page")});
  tick(h->app, Event{special_key(KeyEvent::Special::Enter)});
  REQUIRE(h->app.view == View::Detail);
  h->app.character.open = true;
  h->app.character.id = 1;
  h->app.character.show_id = 623;
  h->app.character.name = "Someone";
  const std::size_t toasts = h->app.toasts.size();
  tick(h->app, Event{press(U'P')});
  CHECK_FALSE(h->store.get_show(623)->has_value());
  CHECK(h->app.toasts.size() == toasts);
  CHECK(h->app.character.open);
}

// --- A show's page states where the show stands ---------------------------------

TEST_CASE("a show's page opened from a catalog view carries the list state") {
  auto h = HistoryHarness::make();
  CatalogRow card = card_show(630, 63, "Paged");
  card.meta.status = "RELEASING";
  card.meta.year = 2026;
  h->app.view = View::Discover;
  feed_discover(h->app, {card});
  h->app.detail_origin = View::Discover;
  h->app.view = View::Detail;
  const int chips_y = kContentY0 + 2;
  const int score_y = kContentY0 + 3;

  CellBuffer plain(100, 24);
  draw(h->app, plain);
  CHECK(cells_utf8(plain, 2, chips_y, 96) == "RELEASING  2026");
  CHECK(cells_utf8(plain, 2, score_y, 96).find("you:") == std::string::npos);

  // Another show on the list changes nothing on this page.
  set_history(h->app, {history_show(900, "Elsewhere", ListStatus::Watching, 3)});
  CellBuffer other(100, 24);
  draw(h->app, other);
  for (int x = 0; x < 100; ++x) {
    CHECK(other.at(x, chips_y) == plain.at(x, chips_y));
    CHECK(other.at(x, score_y) == plain.at(x, score_y));
  }

  Show listed = history_show(630, "Paged", ListStatus::Watching, 5);
  listed.user_score = 75;
  set_history(h->app, {listed});
  CellBuffer buf(100, 24);
  draw(h->app, buf);
  CHECK(cells_utf8(buf, 2, chips_y, 96) == "RELEASING  2026  \xC2\xB7 \xE2\x96\xB8 watching 5/12");
  CHECK(buf.at(21, chips_y).glyph == U'▸');
  CHECK(buf.at(21, chips_y).fg == theme::focus);
  CHECK(buf.at(23, chips_y).fg == theme::fg);
  CHECK(cells_utf8(buf, 2, score_y, 96).find("you: 7.5") != std::string::npos);

  // The same from Browse.
  h->app.catalog.push_back(card);
  h->app.list_cursor = 0;
  h->app.detail_origin = View::Browse;
  draw(h->app, buf);
  CHECK(cells_utf8(buf, 2, chips_y, 96) == "RELEASING  2026  \xC2\xB7 \xE2\x96\xB8 watching 5/12");
  CHECK(cells_utf8(buf, 2, score_y, 96).find("you: 7.5") != std::string::npos);
}

TEST_CASE("a show's page opened from History has no list-state chip") {
  auto h = HistoryHarness::make();
  Show row = history_show(631, "Mine", ListStatus::Watching, 5);
  row.enrichment.status = "RELEASING";
  row.enrichment.year = 2026;
  row.user_score = 75;
  set_history(h->app, {row});
  h->app.detail_origin = View::History;
  h->app.view = View::Detail;
  CellBuffer buf(100, 24);
  draw(h->app, buf);
  CHECK(cells_utf8(buf, 2, kContentY0 + 2, 96) == "RELEASING  2026");
  CHECK(cells_utf8(buf, 2, kContentY0 + 3, 96).find("you: 7.5") != std::string::npos);
}

// --- Twins folded after an import ---------------------------------------------

TEST_CASE("sync flushed: an import folds a show held under two ids into the real one") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(synthetic_show(560), 50).has_value());
  REQUIRE(h->store.restore_list_status(-560, ListStatus::Watching, 5, 60).has_value());
  REQUIRE(h->store.add_to_library(real_show(560, 9560), 55).has_value());
  REQUIRE(h->store.restore_list_status(9560, ListStatus::Watching, 2, 60).has_value());
  h->reload();
  REQUIRE(h->app.history.rows.size() == 2);
  h->app.auth.mal.access_token = "live-mal-token-value";

  SyncFlushed s;
  s.outcome = SyncOutcome::Completed;
  s.mal_imported = 1;
  tick(h->app, Event{s});
  CHECK_FALSE(h->store.get_show(-560)->has_value());
  auto g = h->store.get_show(9560);
  REQUIRE(g->has_value());
  CHECK((*g)->list_status == ListStatus::Watching);
  CHECK((*g)->progress == 5);  // the higher of the two.
  CHECK((*g)->enrichment.mal_id == std::optional<std::int64_t>(560));
  auto all = h->store.list_history();
  REQUIRE(all.has_value());
  CHECK(all->size() == 1);
  REQUIRE(h->app.history.rows.size() == 1);
  CHECK(h->app.history.rows[0].enrichment.anilist_id == 9560);
  CHECK(h->app.sync_flush_deadline != 0);
}

TEST_CASE("sync flushed: a twin pair mid-play is left for later") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(synthetic_show(561), 50).has_value());
  REQUIRE(h->store.add_to_library(real_show(561, 9561), 55).has_value());
  h->reload();
  h->app.auth.mal.access_token = "live-mal-token-value";
  h->app.play.active = true;
  h->app.play.for_id = -561;

  SyncFlushed s;
  s.outcome = SyncOutcome::Completed;
  s.mal_imported = 1;
  tick(h->app, Event{s});
  CHECK(h->store.get_show(-561)->has_value());
  CHECK(h->store.get_show(9561)->has_value());
  CHECK(h->app.history.rows.size() == 2);
  CHECK(h->app.sync_flush_deadline == 0);
}

TEST_CASE("sync flushed: an import with no twins changes nothing and arms nothing") {
  auto h = HistoryHarness::make();
  REQUIRE(h->store.add_to_library(real_show(562, 9562), 55).has_value());
  REQUIRE(h->store.add_to_library(synthetic_show(563), 50).has_value());  // another show.
  h->reload();
  h->app.auth.mal.access_token = "live-mal-token-value";
  const auto real_before = h->store.get_show(9562);
  const auto syn_before = h->store.get_show(-563);
  REQUIRE(real_before->has_value());
  REQUIRE(syn_before->has_value());

  SyncFlushed s;
  s.outcome = SyncOutcome::Completed;
  s.imported = 1;
  tick(h->app, Event{s});
  CHECK(**h->store.get_show(9562) == **real_before);
  CHECK(**h->store.get_show(-563) == **syn_before);
  CHECK(h->app.history.rows.size() == 2);
  CHECK(h->app.sync_flush_deadline == 0);
}

// --- History's resume markers -------------------------------------------------

TEST_CASE("History's resume markers: a partial watch has one, the other rows none") {
  auto h = HistoryHarness::make();
  h->add(1, "Partial", 12);
  h->add(2, "Untouched", 12);
  h->add(3, "Special", 12);
  h->add(4, "Dubbed", 12);
  REQUIRE(h->store.save_progress(1, Translation::Sub, "3", 300.0, 1400.0, "senshi", 70)
              .has_value());
  REQUIRE(h->store.save_progress(3, Translation::Sub, "SP1", 300.0, 1400.0, "senshi", 70)
              .has_value());
  REQUIRE(h->store.save_progress(4, Translation::Dub, "5", 300.0, 1400.0, "senshi", 70)
              .has_value());
  h->reload();
  REQUIRE(h->app.history.rows.size() == 4);
  REQUIRE(h->app.history.resume.size() == 4);
  constexpr std::uint32_t kMissing = 999;
  auto marker = [&](std::int64_t aid) -> std::optional<std::uint32_t> {
    for (std::size_t i = 0; i < h->app.history.rows.size(); ++i) {
      if (h->app.history.rows[i].enrichment.anilist_id == aid) return h->app.history.resume[i];
    }
    return kMissing;
  };
  CHECK(marker(1) == std::optional<std::uint32_t>(3));
  CHECK(marker(2) == std::nullopt);
  CHECK(marker(3) == std::nullopt);  // a label that is no number carries none.
  CHECK(marker(4) == std::nullopt);  // the list reads the subbed track.
}

TEST_CASE("idle_help: History's list line names the order key") {
  const std::string help = detail::idle_help(View::History, Pane::List);
  CHECK(help.find("f status \xC2\xB7 o order \xC2\xB7 ") != std::string::npos);
}
