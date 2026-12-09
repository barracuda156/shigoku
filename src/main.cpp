// main.cpp — CLI dispatch, then, for the no-subcommand path, the TUI
// bootstrap (paths -> config -> http client -> provider registry -> store ->
// tui::run). Ported from sabigoku src/main.rs.
//
// Dispatch (cli::parse) runs before any bootstrap; Version and Usage never
// touch disk. Exit law: login/sync/update/usage/version exit 0
// unconditionally; the play path is the one command whose failure exits 1.
// Boot failures (no HOME, tui::run error) are a separate pre-existing 1.
// Headless commands never touch the terminal layer (no tui::run, no term
// init) — the tty-less contract for headless mode.

#include <langinfo.h>
#include <unistd.h>

#include <algorithm>
#include <clocale>
#include <cstdlib>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "anibd.hpp"
#include "anidbapp.hpp"
#include "anilibria.hpp"
#include "animehub.hpp"
#include "anilist.hpp"
#include "catalog.hpp"
#include "mal_catalog.hpp"
#include "auth.hpp"
#include "cli.hpp"
#include "config.hpp"
#include "debug_log.hpp"
#include "domain.hpp"
#include "hianime.hpp"
#include "http.hpp"
#include "login.hpp"
#include "loopback.hpp"
#include "mal_mirror.hpp"
#include "mal_refresh.hpp"
#include "megaplay.hpp"
#include "miruro.hpp"
#include "paths.hpp"
#include "picker.hpp"
#include "play_cli.hpp"
#include "provider.hpp"
#include "reanime.hpp"
#include "semver.hpp"
#include "senshi.hpp"
#include "store.hpp"
#include "sync.hpp"
#include "sync_cycle.hpp"
#include "updatecheck.hpp"
#if SHIGOKU_WITH_TUI
#include "tui/app.hpp"
#include "tui/covers.hpp"
#endif

namespace {

using namespace shigoku;

// Wall-clock seconds; the CLI paths pass this to every `now`-taking seam
// (matches main.rs unix_now, and app.cpp's now_epoch_secs).
std::int64_t unix_now() { return static_cast<std::int64_t>(::time(nullptr)); }

void flush_stdout() { std::fflush(stdout); }

// $HOME-collapse for display rows; a plain display helper.
std::string tilde_path(const std::string& path) {
  const char* home = std::getenv("HOME");
  if (home != nullptr && home[0] != '\0' && path.rfind(home, 0) == 0) {
    return "~" + path.substr(std::string(home).size());
  }
  return path;
}

// Paste line cap: an implicit-grant JWT is ~1 KB; past 8 KB it is not one.
constexpr std::uint64_t kPasteCap = 8192;
// Numbered-pick read cap: a pick is a short number or `q`.
constexpr std::uint64_t kPickCap = 256;
// Reprompt ceiling: a human never fumbles this many times, but a stdin flood
// would otherwise reprompt without end. Bounds the loop to abort instead.
constexpr int kMaxPickAttempts = 1000;

// Build the live provider registry (same lineup as run_tui below, N=9). The
// CLI play path and the TUI boot build from the same list so the lineup never
// forks. Returns nullopt if any provider client fails to init.
//
// Position is priority: the resolve walk's tiers and the CLI's search walk
// both try sources in this order (after any configured preference).
// megaplay (id-keyed, cannot search, so the CLI walks past it), hianime
// (English-catalogued, MAL-keyed at resolve), Miruro (found by search, ids
// on every hit, its own episode listing, several stream hosts tried in
// turn), Re:ANIME (AniList-keyed, cannot search, fansub releases with soft
// subs and the dub as an audio track), senshi (English-catalogued, keyed by
// MAL id, its stream hop needs Node), AnimeHub (English-catalogued,
// hard-subbed, at most 720p, on a CDN none of the others share), then
// AniLibria (a Russian-dub catalogue), anibd and anidb.app. senshi,
// AnimeHub, anibd and anidb.app are down upstream and are left out unless
// enabled_providers names them.
std::optional<ProviderRegistry> build_registry(const Config& config) {
  auto megaplay_provider = megaplay::MegaPlay::create();
  auto anibd_provider = anibd::AniBd::create();
  auto senshi = senshi::Senshi::create(config.senshi_node);
  auto hianime_provider = hianime::Hianime::create();
  auto miruro_provider = miruro::Miruro::create();
  auto reanime_provider = reanime::ReAnime::create();
  auto animehub_provider = animehub::AnimeHub::create();
  auto anilibria_provider = anilibria::AniLibria::create();
  auto anidbapp_provider = anidbapp::AniDbApp::create();
  if (!megaplay_provider || !anibd_provider || !senshi || !hianime_provider ||
      !miruro_provider || !reanime_provider || !animehub_provider || !anilibria_provider ||
      !anidbapp_provider) {
    return std::nullopt;
  }
  std::vector<std::unique_ptr<StreamProvider>> providers;
  providers.push_back(std::make_unique<megaplay::MegaPlay>(std::move(*megaplay_provider)));
  providers.push_back(std::make_unique<hianime::Hianime>(std::move(*hianime_provider)));
  providers.push_back(std::make_unique<miruro::Miruro>(std::move(*miruro_provider)));
  providers.push_back(std::make_unique<reanime::ReAnime>(std::move(*reanime_provider)));
  providers.push_back(std::make_unique<senshi::Senshi>(std::move(*senshi)));
  providers.push_back(std::make_unique<animehub::AnimeHub>(std::move(*animehub_provider)));
  providers.push_back(std::make_unique<anilibria::AniLibria>(std::move(*anilibria_provider)));
  providers.push_back(std::make_unique<anibd::AniBd>(std::move(*anibd_provider)));
  providers.push_back(std::make_unique<anidbapp::AniDbApp>(std::move(*anidbapp_provider)));
  return ProviderRegistry(drop_disabled(
      std::move(providers),
      providers_off(down_providers(), config.enabled_providers, config.disabled_providers)));
}

// ── login ─────────────────────────────────────────────────────────────────

// One stdin line, capped. None on EOF, read error, or an overlong paste;
// cli::paste_line_usable owns the accept/abort rule.
std::optional<std::string> read_paste_line() {
  std::string line;
  line.reserve(128);
  std::uint64_t read = 0;
  int c;
  while (read < kPasteCap && (c = std::getchar()) != EOF) {
    ++read;
    line.push_back(static_cast<char>(c));
    if (c == '\n') break;
  }
  const std::size_t n = line.size();
  if (!cli::paste_line_usable(n, line, kPasteCap)) return std::nullopt;
  return line;
}

// Trim trailing/leading ASCII whitespace (paste uses login::normalize_paste on
// the trimmed value, like main.rs `line.trim()`).
std::string trim(std::string_view s) {
  std::size_t b = 0, e = s.size();
  auto ws = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
  while (b < e && ws(s[b])) ++b;
  while (e > b && ws(s[e - 1])) --e;
  return std::string(s.substr(b, e - b));
}

bool paste_login(const login::Verifier& verifier, const std::string& auth_path, std::int64_t now) {
  std::printf("Connect your AniList account (OAuth Implicit Grant).\n\n");
  std::printf("1. Open this URL in a browser and approve:\n\n");
  std::printf("   %s\n\n", login::authorize_url_bare().c_str());
  std::printf(
      "2. You land on http://localhost:%u/%s; paste that whole URL below. If nothing\n",
      static_cast<unsigned>(login::kLoopbackPort), std::string(cli::glyphs().ellipsis).c_str());
  std::printf("   is listening there the page won't load; that's fine, the token is in\n");
  std::printf("   the address bar. Select the ENTIRE URL (the token has three dot-\n");
  std::printf("   separated parts; a double-click grabs only the first).\n\n");
  std::printf("redirect URL> ");
  flush_stdout();

  auto line = read_paste_line();
  if (!line.has_value()) {
    std::printf("\n  no input (or a paste past 8 KB); aborted.\n");
    return false;
  }

  std::printf("\nverifying%s\n", std::string(cli::glyphs().ellipsis).c_str());
  flush_stdout();
  const std::string raw = login::normalize_paste(trim(*line));
  const login::ConnectResult result = login::complete_login(raw, verifier, auth_path, now);
  std::printf("%s", cli::render_connect_result(result, auth_path, /*paste=*/true).c_str());
  return result.kind == login::ConnectResult::Kind::Ok;
}

bool loopback_login(loopback::Loopback& lp, const login::Verifier& verifier,
                    const std::string& auth_path, std::int64_t now) {
  const std::string url = lp.authorize_url();
  std::printf("Opening your browser to approve AniList access%s\n",
              std::string(cli::glyphs().ellipsis).c_str());
  std::printf("  If it doesn't open, visit this URL yourself:\n");
  std::printf("  %s\n\n", url.c_str());
  std::printf("Waiting for the redirect on http://localhost:%u/ %s\n",
              static_cast<unsigned>(lp.port()), std::string(cli::glyphs().ellipsis).c_str());
  std::printf("  (Ctrl-C to cancel, or re-run `shigoku login --paste` for manual entry.)\n\n");
  flush_stdout();
  login::open_browser(url);

  bool warned = false;
  const login::ConnectResult result = lp.serve(verifier, auth_path, now, [&warned] {
    if (!warned) {
      std::printf("  %s ignoring callback(s) with a bad state (stray or forged requests).\n",
                  std::string(cli::glyphs().warn).c_str());
      flush_stdout();
      warned = true;
    }
  });
  std::printf("%s", cli::render_connect_result(result, auth_path, /*paste=*/false).c_str());
  return result.kind == login::ConnectResult::Kind::Ok;
}

int run_sync_cli();  // fwd: a successful login chains a bootstrap sync.

// `shigoku login`: loopback OAuth by default, `--paste` or a bind failure
// falls back to manual paste. A persisted token (and only that) chains the
// bootstrap sync. Exits 0 on every branch.
int run_login_cli(bool paste) {
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::printf("  login: couldn't locate a config directory\n");
    return 0;
  }
  ensure_dirs(*paths);
  const std::string auth_path = auth_file_path(*paths);

  auto client = http::Client::create();
  if (!client.has_value()) {
    std::printf("  login: couldn't set up the AniList client\n");
    return 0;
  }
  const login::Verifier verifier = login::make_anilist_verifier(*client);

  const Auth existing = Auth::load(auth_path);
  if (existing.anilist.bearer().has_value()) {
    std::printf("Already signed in as %s; re-running replaces it.\n\n",
                existing.anilist.user_name.c_str());
  }

  const std::int64_t now = unix_now();
  bool signed_in;
  if (paste) {
    signed_in = paste_login(verifier, auth_path, now);
  } else {
    auto lp = loopback::Loopback::start();
    if (lp.has_value()) {
      signed_in = loopback_login(*lp, verifier, auth_path, now);
    } else {
      std::printf("  (couldn't start the loopback listener; falling back to paste)\n\n");
      signed_in = paste_login(verifier, auth_path, now);
    }
  }

  if (signed_in) {
    std::printf("\n");
    return run_sync_cli();
  }
  return 0;
}

// ── sync ──────────────────────────────────────────────────────────────────

// `shigoku sync`: pull then push, gated on token present + unexpired only.
// Ignores anilist_sync_enabled on purpose. Exits 0 on every path, setup
// failures included.
int run_sync_cli() {
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::printf("  sync: no local library to sync\n");
    return 0;
  }
  ensure_dirs(*paths);
  const std::string db_path = paths->data + "/shigoku.db";
  auto store = Store::open(db_path);
  if (!store.has_value()) {
    std::printf("  sync: couldn't open the local library (%s)\n", store.error().detail.c_str());
    return 0;
  }
  const std::string auth_path = auth_file_path(*paths);
  Auth auth = Auth::load(auth_path);
  const Config config = Config::load(config_file_path(*paths));
  auto client = http::Client::create();
  if (!client.has_value()) {
    std::printf("  sync: couldn't set up the AniList client\n");
    return 0;
  }

  const std::int64_t now = unix_now();
  const bool mal_on = auth.mal.bearer().has_value();
  if ((auth.anilist.bearer().has_value() && !auth.anilist.is_expired(now)) || mal_on) {
    // Announce before the paced push; flush so it lands pre-network.
    std::printf("  syncing, this can take a moment%s\n", std::string(cli::glyphs().ellipsis).c_str());
    flush_stdout();
  }

  // enabled=true: the CLI ignores the master switch. A MAL token past its
  // month is renewed inside the run (the same rollover the interface's worker
  // gets), under the registration the pair was issued for.
  sync::CycleOptions opt;
  opt.enabled = true;
  opt.pull_only = false;
  opt.now = now;
  opt.auth_path = auth_path;
  const std::string client_id =
      config.mal_client_id.empty() ? mal_catalog::kClientId : config.mal_client_id;
  const sync::CycleResult ran = sync::run_cycle(*client, client_id, *store, auth, opt);

  cli::MalPullCounts mal_pull;
  if (mal_on) {
    mal_pull.ran = true;
    if (!ran.mal_pull.has_value()) {
      mal_pull.failed = true;
    } else {
      const mal_mirror::MirrorPullSummary& pulled = *ran.mal_pull;
      if (pulled.rolled.has_value()) {
        mal_pull.renewed = true;
        mal_pull.renew_unsaved = ran.mal_token_unsaved;
      }
      using M = mal_mirror::MirrorOutcome;
      mal_pull.unauthorized = pulled.outcome == M::Unauthorized;
      mal_pull.failed = pulled.pull_failed || pulled.outcome == M::RateLimited;
      mal_pull.pulled = pulled.pulled.reconciled;
      mal_pull.imported = pulled.pulled.imported;
    }
  }

  cli::MalPushCounts mal_push;
  using M = mal_mirror::MirrorOutcome;
  if (mal_on && ran.mal_push.has_value() && ran.mal_push->outcome != M::Disabled) {
    const mal_mirror::MirrorSummary& pushed = *ran.mal_push;
    mal_push.ran = true;
    mal_push.dirty = pushed.dirty;
    mal_push.pushed = pushed.pushed;
    mal_push.settled = pushed.settled;
    mal_push.failed = pushed.push_failed;
    mal_push.skipped = pushed.push_skipped;
    mal_push.unauthorized = pushed.outcome == M::Unauthorized;
    mal_push.rate_limited = pushed.outcome == M::RateLimited;
    mal_push.unsent = pushed.unsent();
    mal_push.failures = pushed.failures;
  }

  if (ran.anilist.has_value()) {
    std::printf("%s", cli::render_sync_summary(*ran.anilist, mal_push, mal_pull,
                                               ran.airing_refreshed)
                          .c_str());
  } else {
    std::printf(
        "  sync failed: couldn't update the local library; re-run with --debug for details.\n");
  }
  return 0;
}

// ── update ──────────────────────────────────────────────────────────────────

// `shigoku update`: check-only, never self-updating. The legacy target's
// binary is package-owned (MacPorts) and shigoku ships no standalone-install
// path to self-update into — every install method's real answer is "use
// your package manager", so there is nothing left for a run() to *do*
// beyond reporting. Bypasses the 1h cache (updatecheck::latest_fresh):
// acting on an hour-old answer risks reporting "up to date" right after a
// release. Exits 0 on every path per the exit law.
int run_update_cli() {
  auto paths = resolve_paths();
  const std::string cache_dir = paths.has_value() ? paths->cache : std::string();
  if (paths.has_value()) ensure_dirs(*paths);

  auto client = http::Client::create();
  if (!client.has_value()) {
    std::printf("  couldn't set up the network client to check for updates.\n");
  } else {
    auto latest = updatecheck::latest_fresh(*client, cache_dir, unix_now());
    if (!latest.has_value()) {
      std::printf("  couldn't reach GitHub to check the latest release.\n");
    } else if (semver::is_newer(*latest, SHIGOKU_VERSION)) {
      std::printf("update available: v%s -> %s\n", SHIGOKU_VERSION, latest->c_str());
    } else {
      std::printf("shigoku v%s is already the latest release.\n", SHIGOKU_VERSION);
      return 0;
    }
  }
  std::printf(
      "\nshigoku doesn't self-update; it's installed via your package manager.\n"
      "  MacPorts:  sudo port upgrade shigoku\n"
      "  otherwise: rebuild from https://github.com/vantroy/shigoku\n");
  return 0;
}

// ── play ────────────────────────────────────────────────────────────────────

// Numbered stdin pick loop: prints the numbered rows and the prompt, reads
// one capped line, and lets cli::classify_pick own the accept/reprompt/abort
// rule. nullopt on `q`, EOF, or an overlong line.
std::optional<std::size_t> prompt_pick(std::string_view prompt,
                                       const std::vector<std::string>& rows) {
  const std::size_t max = rows.size();
  std::printf("%s", cli::numbered_rows(rows, max >= 100 ? 3 : 2).c_str());
  const std::string line_prompt = "\n  " + std::string(prompt) + " # (q to quit): ";
  for (int attempt = 0; attempt < kMaxPickAttempts; ++attempt) {
    std::printf("%s", line_prompt.c_str());
    flush_stdout();
    std::string line;
    line.reserve(16);
    std::uint64_t read = 0;
    int c;
    bool eof = true;
    while (read < kPickCap && (c = std::getchar()) != EOF) {
      eof = false;
      ++read;
      line.push_back(static_cast<char>(c));
      if (c == '\n') break;
    }
    // EOF with nothing read: same as an explicit `q`.
    if (eof) return std::nullopt;
    // A cap-length read with no newline is a truncated flood, not a pick.
    if (read == kPickCap && (line.empty() || line.back() != '\n')) return std::nullopt;
    const cli::PickResult r = cli::classify_pick(line, max);
    switch (r.kind) {
      case cli::PickInput::Pick:
        return r.index;
      case cli::PickInput::Abort:
        return std::nullopt;
      case cli::PickInput::Reprompt:
        break;
      case cli::PickInput::NotNumber:
        std::printf("  ? enter a number 1-%zu (or q)\n", max);
        break;
      case cli::PickInput::OutOfRange:
        std::printf("  ? out of range: pick 1-%zu\n", max);
        break;
    }
  }
  // Ran out of patience: a flood, not a user. Abort like EOF.
  return std::nullopt;
}

// Whether a pick from this process would land at a terminal: stdin for the
// prompt's answer, stdout for its rows. A piped stdin keeps the prompt under
// `auto`, so scripts keep working.
bool pick_at_terminal() {
  return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
}

// The pick seam for both flows: the numbered prompt, or an fzf-compatible
// picker (fzf / fzf++) as picker::choose decides from the config and the
// terminal. A picker the config asked for by mode or by path and that isn't
// there is said once; `auto` with plainly no fzf around stays quiet, the
// prompt being the default rather than a degradation. A picker that fails
// mid-run (no spawn, an error exit, a crash) hands that pick and the rest
// of the run to the prompt with the reason, never a silent "bye".
cli_play::PickFn make_picker(const Config& config) {
  const picker::Mode mode = picker::parse_mode(config.cli_picker);
  const auto prompt = [](std::string_view p, const std::vector<std::string>& rows) {
    return prompt_pick(p, rows);
  };
  const picker::Choice choice = picker::choose(mode, config.picker_path, pick_at_terminal());
  if (!choice.binary.has_value()) {
    debug_log("picker: numbered prompt (" + choice.why + ")");
    if (choice.binary_missing && (mode == picker::Mode::Fzf || !config.picker_path.empty())) {
      std::printf("  (note: %s; using the numbered prompt.)\n", choice.why.c_str());
    }
    return prompt;
  }
  debug_log("picker: " + *choice.binary);
  auto fallen = std::make_shared<bool>(false);
  return [binary = *choice.binary, fallen, prompt](
             std::string_view p, const std::vector<std::string>& rows) -> std::optional<std::size_t> {
    if (!*fallen) {
      const picker::Pick r = picker::fzf_pick(binary, p, rows);
      switch (r.kind) {
        case picker::Pick::Kind::Picked:
          return r.index;
        case picker::Pick::Kind::Declined:
          return std::nullopt;
        case picker::Pick::Kind::Failed:
          break;
      }
      *fallen = true;
      std::printf("  (note: %s; using the numbered prompt.)\n", r.detail.c_str());
    }
    return prompt(p, rows);
  };
}

// Effective download root: the config value, or <data>/downloads when blank
// — resolved here once so the TUI and both subcommands agree.
std::string resolve_download_dir(const Config& config, const Paths& paths) {
  if (!config.download_dir.empty()) return config.download_dir;
  return paths.data + "/downloads";
}

// The search-capable sources for one command-line run, led by `-p`'s source
// when given (else the config's preference) — every one that can search,
// preferred first when it can (ROD-491), the flow walking past a failing or
// empty one to the next. Says what it changed: a `-p` the registry has not
// got (the run walks as if unset), a preference that cannot search. nullopt
// = nothing can search at all (said; the caller's exit 1).
std::optional<cli_play::Sources> cli_sources(const ProviderRegistry& registry,
                                             const Config& config,
                                             const std::optional<std::string>& flag) {
  const std::string pref = flag.has_value() ? *flag : config.preferred_provider;
  const cli_play::Sources sources = registry.searchable(pref);
  if (sources.empty()) {
    std::printf("  %s no configured source can search.\n",
                std::string(cli::glyphs().fail).c_str());
    return std::nullopt;
  }
  const StreamProvider* asked = registry.by_name(pref);
  if (flag.has_value() && asked == nullptr) {
    std::vector<std::string_view> names;
    for (const StreamProvider* p : sources) names.push_back(p->name());
    std::printf("%s\n", cli::unknown_source_note(*flag, names).c_str());
  }
  auto note = cli::provider_override_note(
      asked != nullptr
          ? std::optional<std::pair<std::string_view, std::string_view>>({asked->name(),
                                                                          asked->display_name()})
          : std::nullopt,
      {sources.front()->name(), sources.front()->display_name()});
  if (note.has_value()) std::printf("%s\n", note->c_str());
  return sources;
}

// Where an episode that failed at its source goes next: every source, the
// run's preference first (`-p`, else the config's), then registry order — the
// interface's fallback walk's order.
cli_play::Sources fallback_order(const ProviderRegistry& registry, const Config& config,
                                 const std::optional<std::string>& flag) {
  const std::string pref = flag.has_value() ? *flag : config.preferred_provider;
  return registry.ordered(pref);
}

// The `-q` heads-up: a spelling parse_quality does not know plays best.
void say_quality_note(const std::optional<std::string>& quality) {
  auto note = cli::quality_note(quality.has_value() ? std::optional<std::string_view>(*quality)
                                                    : std::nullopt);
  if (note.has_value()) std::printf("%s\n", note->c_str());
}

// The library, best-effort: one that won't open degrades the run to
// play-only and never blocks playback.
std::optional<Store> open_store_best_effort(const Paths& paths) {
  auto store_r = Store::open(paths.data + "/shigoku.db");
  if (store_r.has_value()) return std::move(*store_r);
  std::printf("  (couldn't open your library; continuing without history.)\n");
  return std::nullopt;
}

// The catalogue a command-line run looks a hit with no id up in: the
// interface's dispatcher (AniList, MAL when AniList can't answer) over a
// client of its own. A client that won't set up leaves the run without one,
// and such hits play-only.
class CliCatalog {
 public:
  explicit CliCatalog(const Config& config) {
    auto client = http::Client::create();
    if (!client.has_value()) return;
    client_.emplace(std::move(*client));
    const std::string mal_client_id = mal_catalog::effective_client_id(config.mal_client_id);
    std::optional<catalog::Backend> mal_backend;
    if (!mal_client_id.empty()) mal_backend = catalog::mal_backend(*client_, mal_client_id);
    catalog_.emplace(catalog::parse_mode(config.catalog), catalog::anilist_backend(*client_),
                     std::move(mal_backend));
  }

  // The flows' lookup; empty when there is no catalogue. Borrows this object.
  [[nodiscard]] cli_play::CatalogSearch search() {
    if (!catalog_.has_value()) return {};
    return [this](std::string_view title) -> Result<std::vector<Enrichment>, ProviderError> {
      auto page = catalog_->search(title, 1);
      if (!page.has_value()) return err(page.error());
      return std::move(page->entries);
    };
  }

 private:
  std::optional<http::Client> client_;  // the backends hold it by reference.
  std::optional<catalog::Catalog> catalog_;
};

// `shigoku <query>`: the one command whose failure exits nonzero. One
// provider for the whole run, chosen for search capability (ROD-491);
// interactive stdin picks; store is best-effort and degrades.
int run_play_cli(const cli::PlayArgs& args) {
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::fprintf(stderr, "shigoku: could not resolve HOME/XDG dirs\n");
    return 1;
  }
  ensure_dirs(*paths);
  const Config config = Config::load(config_file_path(*paths));

  // Translation is flag-only (parity): --dub/--sub decide it, config's
  // translation never reaches the query path. Not a bug — don't "fix" it.
  const Translation translation = args.dub ? Translation::Dub : Translation::Sub;
  say_quality_note(args.quality);

  std::optional<Store> store_holder = open_store_best_effort(*paths);
  Store* store = store_holder.has_value() ? &*store_holder : nullptr;

  auto registry = build_registry(config);
  if (!registry.has_value()) {
    std::printf("  %s couldn't set up a provider client.\n", std::string(cli::glyphs().fail).c_str());
    return 1;
  }
  auto sources = cli_sources(*registry, config, args.provider);
  if (!sources.has_value()) return 1;

  const cli_play::PickFn pick = make_picker(config);
  CliCatalog catalog(config);
  cli_play::Reach reach;
  reach.catalog = catalog.search();
  reach.fallbacks = fallback_order(*registry, config, args.provider);
  return cli_play::play_flow(*sources, pick, translation, config, paths->cache, paths->runtime,
                             resolve_download_dir(config, *paths), store, args, reach);
}

// `shigoku download <query> [<ep>]`: the play CLI's spine with download_link
// at the end. Same bootstrap as run_play_cli.
int run_download_cli(const cli::DownloadArgs& args) {
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::fprintf(stderr, "shigoku: could not resolve HOME/XDG dirs\n");
    return 1;
  }
  ensure_dirs(*paths);
  const Config config = Config::load(config_file_path(*paths));
  const Translation translation = args.dub ? Translation::Dub : Translation::Sub;
  say_quality_note(args.quality);

  std::optional<Store> store_holder = open_store_best_effort(*paths);
  Store* store = store_holder.has_value() ? &*store_holder : nullptr;

  auto registry = build_registry(config);
  if (!registry.has_value()) {
    std::printf("  %s couldn't set up a provider client.\n", std::string(cli::glyphs().fail).c_str());
    return 1;
  }
  auto sources = cli_sources(*registry, config, args.provider);
  if (!sources.has_value()) return 1;

  const cli_play::PickFn pick = make_picker(config);
  CliCatalog catalog(config);
  cli_play::Reach reach;
  reach.catalog = catalog.search();
  return cli_play::download_flow(*sources, pick, translation, config,
                                 resolve_download_dir(config, *paths), store, args, reach,
                                 /*ask_quality=*/pick_at_terminal());
}

// `shigoku continue [<query>]`: a library show picked back up where it was
// left. The library is the point here, so a store that won't open is the
// run's failure (1), not a degrade.
int run_continue_cli(const cli::ContinueArgs& args) {
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::fprintf(stderr, "shigoku: could not resolve HOME/XDG dirs\n");
    return 1;
  }
  ensure_dirs(*paths);
  const Config config = Config::load(config_file_path(*paths));
  const Translation translation = args.dub ? Translation::Dub : Translation::Sub;
  say_quality_note(args.quality);

  auto store = Store::open(paths->data + "/shigoku.db");
  if (!store.has_value()) {
    std::printf("  %s couldn't open your library (%s); nothing to continue.\n",
                std::string(cli::glyphs().fail).c_str(), store.error().detail.c_str());
    return 1;
  }

  auto registry = build_registry(config);
  if (!registry.has_value()) {
    std::printf("  %s couldn't set up a provider client.\n", std::string(cli::glyphs().fail).c_str());
    return 1;
  }
  auto sources = cli_sources(*registry, config, args.provider);
  if (!sources.has_value()) return 1;

  const cli_play::PickFn pick = make_picker(config);
  cli_play::Reach reach;
  reach.fallbacks = fallback_order(*registry, config, args.provider);
  return cli_play::continue_flow(*registry, *sources, pick, translation, config, paths->cache,
                                 paths->runtime, resolve_download_dir(config, *paths), *store,
                                 args, reach);
}

// Whether the environment's locale is UTF-8: its codeset (nl_langinfo after
// setlocale from the environment — an unknown locale name leaves "C", an
// ASCII codeset), else the LC_* variables' own names. LC_CTYPE is put back
// as it was: the command line's own text handling is byte-wise and stays so.
bool locale_is_utf8() {
  const char* prev = std::setlocale(LC_CTYPE, nullptr);
  const std::string saved = prev != nullptr ? prev : "C";
  bool utf8 = false;
  bool decided = false;
  if (std::setlocale(LC_CTYPE, "") != nullptr) {
    const char* codeset = nl_langinfo(CODESET);
    if (codeset != nullptr && codeset[0] != '\0') {
      utf8 = cli::utf8_locale_name(codeset);
      decided = true;
    }
  }
  std::setlocale(LC_CTYPE, saved.c_str());
  if (decided) return utf8;
  for (const char* var : {"LC_ALL", "LC_CTYPE", "LANG"}) {
    const char* v = std::getenv(var);
    if (v != nullptr && v[0] != '\0') return cli::utf8_locale_name(v);
  }
  return false;
}

// ── paths / tui ─────────────────────────────────────────────────────────────

int print_paths(const std::vector<std::string>& args) {
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::fprintf(stderr, "shigoku: could not resolve HOME/XDG dirs\n");
    return 1;
  }
  ensure_dirs(*paths);
  const Config config = Config::load(config_file_path(*paths));
  std::printf("shigoku paths\n");
  std::printf("  config   %s\n", tilde_path(config_file_path(*paths)).c_str());
  std::printf("  db       %s\n", tilde_path(paths->data + "/shigoku.db").c_str());
  std::printf("  cache    %s\n", tilde_path(paths->cache).c_str());
  std::printf("  runtime  %s\n", tilde_path(paths->runtime).c_str());
  std::printf("  mpv      %s\n", config.mpv_path.c_str());
  std::printf("  palette  %s\n", config.palette.c_str());
  // The command line's pick, as this very invocation would resolve it — the
  // same choose() the play flow acts on, so a surprising prompt on some box
  // names its reason here.
  const picker::Choice choice = picker::choose(picker::parse_mode(config.cli_picker),
                                               config.picker_path, pick_at_terminal());
  if (choice.binary.has_value()) {
    std::printf("  picker   %s\n", choice.binary->c_str());
  } else {
    std::printf("  picker   numbered prompt (%s)\n", choice.why.c_str());
  }
  // The glyph set this invocation prints with, and why it is ASCII when it is.
  if (!cli::ascii_glyphs()) {
    std::printf("  glyphs   utf-8\n");
  } else {
    std::printf("  glyphs   ascii (%s)\n",
                cli::ascii_flag(args) ? "--ascii" : "the locale isn't UTF-8");
  }
  // The sources a command-line search walks, in order (`-p` takes any name).
  if (auto registry = build_registry(config); registry.has_value()) {
    std::string walk;
    for (const StreamProvider* p : registry->searchable(config.preferred_provider)) {
      if (!walk.empty()) walk += ", ";
      walk += std::string(p->name());
    }
    std::printf("  sources  %s\n", walk.c_str());
  }
  if (!config.disabled_providers.empty()) {
    std::string off;
    for (const std::string& name : config.disabled_providers) {
      if (!off.empty()) off += ", ";
      off += name;
    }
    std::printf("  disabled %s\n", off.c_str());
  }
  {
    std::string down;
    for (const std::string_view name : down_providers()) {
      if (std::find(config.enabled_providers.begin(), config.enabled_providers.end(), name) !=
          config.enabled_providers.end()) {
        continue;
      }
      if (!down.empty()) down += ", ";
      down += name;
    }
    if (!down.empty()) {
      std::printf("  down     %s (left out; name one in enabled_providers to try it)\n",
                  down.c_str());
    }
  }
  return 0;
}

// The TUI bootstrap. Only the no-subcommand path reaches here.
int run_tui() {
#if !SHIGOKU_WITH_TUI
  // A command-line-only build (SHIGOKU_WITH_TUI=OFF): the bare invocation
  // has no interface to open, so it reads as a usage request (exit 0, like
  // --help).
  std::printf("shigoku was built without the terminal interface; the command line is all "
              "there is.\n\n%s",
              cli::kUsage);
  return 0;
#else
  auto paths = resolve_paths();
  if (!paths.has_value()) {
    std::fprintf(stderr, "shigoku: could not resolve HOME/XDG dirs\n");
    return 1;
  }
  ensure_dirs(*paths);

  const std::string config_path = config_file_path(*paths);
  Config config = Config::load(config_path);
  const std::string auth_path = auth_file_path(*paths);  // loaded in run().

  auto client = http::Client::create();
  if (!client.has_value()) {
    std::fprintf(stderr, "shigoku: http client init failed\n");
    return 1;
  }

  auto registry = build_registry(config);
  if (!registry.has_value()) {
    std::fprintf(stderr, "shigoku: provider init failed\n");
    return 1;
  }

  tui::AppDeps deps;
  deps.registry = &*registry;
  deps.http = &*client;
  // The catalog: AniList first, MyAnimeList when AniList cannot answer
  // (catalog.hpp). Every browse closure below calls through the dispatcher
  // so the app keeps seeing one catalog; the indirection also lets an offline
  // test inject canned rows. Outlives deps (same stack frame).
  const std::string mal_client_id = mal_catalog::effective_client_id(config.mal_client_id);
  std::optional<catalog::Backend> mal_backend;
  if (!mal_client_id.empty()) mal_backend = catalog::mal_backend(*client, mal_client_id);
  catalog::Catalog cat(catalog::parse_mode(config.catalog), catalog::anilist_backend(*client),
                       std::move(mal_backend));

  deps.search = [&cat](std::string_view query, std::uint32_t page)
      -> Result<tui::SearchPage, ProviderError> {
    auto p = cat.search(query, page);
    if (!p.has_value()) return err(p.error());
    std::vector<CatalogRow> rows;
    rows.reserve(p->entries.size());
    for (auto& e : p->entries) rows.push_back(CatalogRow{std::move(e)});
    return tui::SearchPage{std::move(rows), p->has_next};
  };
  deps.discover = [&cat](DiscoverAxis axis, std::uint32_t page,
                         const DiscoverFilters& filters)
      -> Result<tui::DiscoverPage, ProviderError> {
    auto p = cat.discover(axis, page, filters);
    if (!p.has_value()) return err(p.error());
    std::vector<CatalogRow> rows;
    rows.reserve(p->entries.size());
    for (auto& e : p->entries) rows.push_back(CatalogRow{std::move(e)});
    return tui::DiscoverPage{std::move(rows), p->has_next};
  };
  deps.similar = [&cat](std::int64_t anilist_id, std::optional<std::int64_t> mal_id,
                        std::uint32_t page, const DiscoverFilters& filters)
      -> Result<tui::DiscoverPage, ProviderError> {
    auto p = cat.similar(anilist_id, mal_id, page, filters);
    if (!p.has_value()) return err(p.error());
    std::vector<CatalogRow> rows;
    rows.reserve(p->entries.size());
    for (auto& e : p->entries) rows.push_back(CatalogRow{std::move(e)});
    return tui::DiscoverPage{std::move(rows), p->has_next};
  };
  deps.enrich = [&cat](std::int64_t anilist_id, std::optional<std::int64_t> mal_id)
      -> Result<std::optional<Enrichment>, ProviderError> {
    return cat.enrich(anilist_id, mal_id);
  };
  deps.heal = [&cat](std::int64_t mal_id) -> Result<std::optional<Enrichment>, ProviderError> {
    return cat.heal(mal_id);
  };
  deps.char_recs = [&cat](std::int64_t anilist_id, std::optional<std::int64_t> mal_id)
      -> Result<std::optional<CharactersAndRecommendations>, ProviderError> {
    return cat.char_recs(anilist_id, mal_id);
  };
  deps.character = [&cat](std::int64_t character_id)
      -> Result<std::optional<CharacterDetail>, ProviderError> {
    return cat.character(character_id);
  };
  deps.genre_collection = [&cat]() -> Result<std::vector<std::string>, ProviderError> {
    return cat.genres();
  };
  deps.catalog_badge = [&cat]() -> std::string {
    return cat.status().serving_from_mal() ? "MAL" : "";
  };
  deps.mpv_path = config.mpv_path;
  deps.socket_dir = paths->runtime;
  deps.covers_dir_display = tilde_path(paths->cache + "/covers");
  deps.aniskip_cache_dir = paths->cache + "/aniskip";
  deps.update_cache_dir = paths->cache;
  deps.download_dir = resolve_download_dir(config, *paths);
  deps.ffmpeg_path = config.ffmpeg_path;

  // Cover pipeline.
  tui::Covers covers(tui::make_http_fetch(*client), paths->cache + "/covers");
  deps.covers = &covers;

  // Store (A7): an open failure is not fatal to browsing — degrade to the
  // no-persistence path with a stderr note.
  const std::string db_path = paths->data + "/shigoku.db";
  auto store = Store::open(db_path);
  if (store.has_value()) {
    deps.store = &*store;
  } else {
    std::fprintf(stderr, "shigoku: store open failed (%s); running without resume\n",
                 store.error().detail.c_str());
  }

  return tui::run(/*demo_mode=*/false, &deps, &config, config_path, auth_path, db_path,
                  SHIGOKU_VERSION);
#endif
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
  args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

  // --debug is read but shigoku's diagnostic sink is SHIGOKU_DEBUG_LOG-gated
  // (debug_log.hpp), not a runtime-armed logger, so the flag is consumed by the
  // parser and otherwise inert here. Kept in the parse contract for parity and
  // for a future stderr sink.
  const cli::Command cmd = cli::parse(args);
  using K = cli::Command::Kind;
  // The command line's glyphs: plain ASCII under --ascii or a locale that is
  // not UTF-8. The interface draws through its own cell layer and is not
  // touched by this.
  if (cmd.kind != K::Tui) cli::set_ascii_glyphs(cli::ascii_flag(args) || !locale_is_utf8());
  switch (cmd.kind) {
    case K::Version:
      std::printf("shigoku v%s\n", SHIGOKU_VERSION);
      return 0;
    case K::Paths:
      return print_paths(args);
    case K::Login:
      return run_login_cli(cmd.paste);
    case K::Sync:
      return run_sync_cli();
    case K::Update:
      return run_update_cli();
    case K::Usage:
      std::printf("%s", cli::kUsage);
      return 0;
    case K::Play:
      return run_play_cli(cmd.play_args);
    case K::Download:
      return run_download_cli(cmd.download_args);
    case K::Continue:
      return run_continue_cli(cmd.continue_args);
    case K::Tui:
      return run_tui();
  }
  return 0;
}
