// app.cpp — App state machine + pure render + event loop (P6/P7, A1/A2/A3).

#include "app.hpp"

#include "app_workers.hpp"

#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>

// Real deps (app.hpp only forward-declares these — see its file comment on
// why views/app.hpp must not reach http/provider). app.cpp is the one P7 TU
// allowed to include them: it implements the worker spawns, not the render.
#include "../anilist.hpp"
#include "../aniskip.hpp"
#include "../clipboard.hpp"
#include "../debug_log.hpp"
#include "../download.hpp"
#include "../download_library.hpp"
#include "../login.hpp"
#include "../loopback.hpp"
#include "../mal_loopback.hpp"
#include "../mal_login.hpp"
#include "../mal_catalog.hpp"
#include "../mal_mirror.hpp"
#include "../mal_refresh.hpp"
#include "../player.hpp"
#include "../provider.hpp"
#include "../store.hpp"
#include "../sync.hpp"
#include "../sync_cycle.hpp"
#include "../updatecheck.hpp"
#include "cover_probe.hpp"
#include "covers.hpp"
#include "input.hpp"
#include "iterm.hpp"
#include "kitty.hpp"
#include "prewarm.hpp"
#include "resolve_transport.hpp"
#include "sixel.hpp"
#include "character_page.hpp"
#include "views.hpp"

#include <ctime>

namespace shigoku::tui {

namespace {

// Forward decls (definitions later in this anonymous namespace).
void recompute_loading(App& app);
void load_history(App& app);
void load_schedule(App& app);  // P37.
void flush_sync(App& app, bool pull_only);  // P20; on_connect_result fires it post-bootstrap.
bool fold_twins(App& app);

// Wall-clock seconds for store timestamps (updated_at / last_watched_at). The
// store only compares these for ordering (latest_resume, History sort), so a
// coarse epoch second is enough; keep it in one place so every writer agrees.
std::int64_t now_epoch_secs() { return static_cast<std::int64_t>(::time(nullptr)); }

// The local zone's UTC offset at `unix_secs`, daylight saving included — the
// Calendar's dates and times. A failed conversion reads as UTC.
std::int64_t local_utc_offset(std::int64_t unix_secs) {
  const time_t t = static_cast<time_t>(unix_secs);
  struct tm local {};
  if (::localtime_r(&t, &local) == nullptr) return 0;
  return static_cast<std::int64_t>(local.tm_gmtoff);
}

// Persistent-toast topic for AniList reachability (app.rs ANILIST_TOPIC, §8.5):
// an enrich transport failure raises it; any AniList success (enrich hit or
// confirmed-null) clears it. One singleton across the session.
inline constexpr std::string_view kAnilistTopic = "anilist";

// The provider name to stamp on the in-flight play's store rows (P15): the
// serving provider the grid was fetched under. Falls back to primary()'s name
// only on the degraded P7 path (play.provider unset), where primary() IS the
// one provider that served the grid. Returns a view into play.provider / the
// registry (both outlive the write). "" when there is no provider at all.
std::string_view play_provider_name(const App& app) {
  if (app.play.from_disk) return {};
  if (!app.play.provider.empty()) return app.play.provider;
  if (app.deps != nullptr && app.deps->registry != nullptr &&
      app.deps->registry->primary() != nullptr) {
    return app.deps->registry->primary()->name();
  }
  return {};
}

// Write app.config to its file. A missing config dir is reported rather than
// created — the parent dir is ensure_dirs()'s job at startup, not this call's.
enum class ConfigWrite { Saved, NoDir, Failed };

ConfigWrite write_config(const App& app) {
  const std::size_t slash = app.config_file.find_last_of('/');
  const std::string parent = slash == std::string::npos ? "" : app.config_file.substr(0, slash);
  struct stat st{};
  if (parent.empty() || ::stat(parent.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    return ConfigWrite::NoDir;
  }
  return app.config.save(app.config_file).has_value() ? ConfigWrite::Saved : ConfigWrite::Failed;
}

// The toast for a config write that did not land; nothing for a saved one.
void toast_config_unsaved(App& app, ConfigWrite w) {
  switch (w) {
    case ConfigWrite::Saved:
      return;
    case ConfigWrite::NoDir:
      app.toasts.push(ToastKind::Warning, "no config dir \xC2\xB7 not saved", app.tick_count);
      return;
    case ConfigWrite::Failed:
      app.toasts.push(ToastKind::Error, "settings save failed", app.tick_count);
      return;
  }
}

// Save on leave/quit only, never per-keystroke (P18, settings.rs
// persist_settings): a no-op unless a Settings key actually mutated config
// this session. A missing config dir warns rather than erroring.
void persist_settings(App& app) {
  if (!app.settings.dirty()) return;
  app.settings.clear_dirty();
  const ConfigWrite w = write_config(app);
  if (w == ConfigWrite::Saved) {
    app.toasts.push(ToastKind::Success, "settings saved", app.tick_count);
  } else {
    toast_config_unsaved(app, w);
  }
}

// Settings "account" row display (P19, DESIGN §5.5): the signed-in name, or
// the fixed "not connected" copy. bearer() (not a raw access_token check) so
// a control-byte-poisoned token still reads as signed-out here too.
std::string account_display(const Auth& auth) {
  if (!auth.anilist.bearer().has_value()) return "not connected";
  return auth.anilist.user_name.empty() ? "connected" : auth.anilist.user_name;
}

// Refresh EpisodeState::watched from the store for the currently-open grid
// (05 §10.5). No-op (leaves marks empty) when no store is wired or the grid is
// empty — the render then draws every cell unmarked, the P7 behavior.
void refresh_watched_marks(App& app) {
  app.episode.watched.clear();
  if (app.deps == nullptr || app.deps->store == nullptr) return;
  if (app.episode.episodes.empty()) return;
  // v0 plays Sub only (spawn_play hardcodes it); mark against that track.
  auto marks = app.deps->store->watched_marks(app.episode.for_id, Translation::Sub,
                                              app.episode.episodes);
  if (marks.has_value()) {
    app.episode.watched.assign(marks->begin(), marks->end());
  }
}

// History load (P16, 05 §2): a SYNCHRONOUS local read, not a worker —
// deliberate deviation from the async-event pattern (History never touches
// the network, only the local store). A failure keeps the previous rows (a
// reload must never wipe the list on a soft fail). Anchors the cursor on the
// OUTGOING rows before replacing them (`order` indexes the old set, and the
// incoming one may be shorter — a delete).
void load_history(App& app) {
  if (app.deps == nullptr || app.deps->store == nullptr) return;
  auto rows = app.deps->store->list_history();
  if (!rows.has_value()) {
    app.history.load_failed = true;
    return;
  }
  const std::optional<std::int64_t> anchor = [&]() -> std::optional<std::int64_t> {
    if (app.history.cursor >= app.history.order.size()) return std::nullopt;
    return app.history.rows[app.history.order[app.history.cursor]].enrichment.anilist_id;
  }();
  app.history.load_failed = false;
  app.history.resume.clear();
  app.history.resume.reserve(rows->size());
  // Only the shows with a partial watch are asked for their resume point; if
  // that list cannot be read, every row is asked.
  const auto resumable = app.deps->store->shows_with_resume(Translation::Sub);
  const std::unordered_set<std::int64_t> with_resume =
      resumable.has_value()
          ? std::unordered_set<std::int64_t>(resumable->begin(), resumable->end())
          : std::unordered_set<std::int64_t>{};
  for (const Show& s : *rows) {
    std::optional<std::uint32_t> ep;
    const bool ask = !resumable.has_value() || with_resume.contains(s.enrichment.anilist_id);
    auto r = ask ? app.deps->store->latest_resume(s.enrichment.anilist_id, Translation::Sub)
                 : Result<std::optional<std::pair<std::string, Resume>>, StoreError>(
                       std::optional<std::pair<std::string, Resume>>{});
    if (r.has_value() && r->has_value()) {
      // The label is the raw episode string; only a numeric label carries the
      // ◐ marker (non-numeric "SP1"-shaped labels carry none — history.rs).
      try {
        ep = static_cast<std::uint32_t>(std::stoul((*r)->first));
      } catch (...) {
        ep = std::nullopt;
      }
    }
    app.history.resume.push_back(ep);
  }
  app.history.rows = std::move(*rows);
  app.history.now_secs = now_epoch_secs();
  app.history.title_language = parse_title_language(app.config.title_language);
  app.history.sort = parse_history_sort(app.config.history_sort);
  app.history.rebuild(anchor);
  // The reload can move the cursor's show (a play lifts it in Recent order):
  // the scroll follows it.
  if (const Show* sel = app.history.selected(); sel != nullptr) {
    (void)app.history.select_aid(sel->enrichment.anilist_id, content_height(app.win.rows));
  }
}

// Schedule load (P37): a SYNCHRONOUS local read, same store call as
// load_history — Schedule keeps its own copy of the library rows rather than
// sharing History's (the two views' cursors/filters are independent). No
// resume-marker lookup (Schedule doesn't render one). rebuild() consumes
// app.clock_epoch_secs, the boot/tick stamp — never a fresh clock read here.
void load_schedule(App& app) {
  if (app.deps == nullptr || app.deps->store == nullptr) return;
  auto rows = app.deps->store->list_history();
  if (!rows.has_value()) {
    app.schedule.load_failed = true;
    return;
  }
  app.schedule.load_failed = false;
  app.schedule.rows = std::move(*rows);
  app.schedule.rebuild(app.clock_epoch_secs);
}

// P37 slice 3: clear the History NEW marker for one show, both in the
// persisted store and in whichever in-memory row copies are currently
// loaded (History and Schedule each keep their own `vector<Show>`, per
// load_history/load_schedule above) — a store-only clear would leave a
// stale marker on screen until the next full reload. Store-less callers
// (demo mode, store-less tests) only touch the in-memory copies.
void clear_notice_pending(App& app, std::int64_t anilist_id) {
  if (app.deps != nullptr && app.deps->store != nullptr) {
    (void)app.deps->store->clear_notice_pending(anilist_id);
  }
  for (Show& row : app.history.rows) {
    if (row.enrichment.anilist_id == anilist_id) row.notice_pending = false;
  }
  for (Show& row : app.schedule.rows) {
    if (row.enrichment.anilist_id == anilist_id) row.notice_pending = false;
  }
}

// P37 slice 3: scan the watchlist for episodes that aired since the last
// check, raise ONE aggregate toast, and persist both the dedup high-water
// mark and the History NEW marker per affected show. Called at boot and
// after every completed sync pull (on_sync_flushed below) — a plain
// synchronous store read + writes, same shape as load_history (no worker:
// this is local-only, no network). A store-less app (demo/tests) is a
// silent no-op, matching load_history's own degrade.
void check_schedule_notices(App& app) {
  if (app.deps == nullptr || app.deps->store == nullptr) return;
  auto rows = app.deps->store->list_history();
  if (!rows.has_value()) return;
  const std::int64_t now = now_epoch_secs();
  const std::vector<ScheduleNotice> notices = detect_schedule_notices(*rows, now);
  if (notices.empty()) return;
  std::size_t raised = 0;
  for (const ScheduleNotice& n : notices) {
    const Show& row = (*rows)[n.show_index];
    const std::int64_t aid = row.enrichment.anilist_id;
    if (!row.notice_last_episode.has_value()) {
      // First-ever look at this row (fresh v6 migration or a new library
      // add): seed the mark QUIETLY — the plan's "last-run stamp" duty. A
      // mature library is full of long-past next_airing_* rows (ROD-261
      // keeps them when a refresh omits the field), and raising for those
      // would storm the first boot with months-old notices (P37 review).
      (void)app.deps->store->seed_schedule_notice(aid, n.episode);
      continue;
    }
    (void)app.deps->store->set_schedule_notice(aid, n.episode);
    ++raised;
  }
  if (raised > 0) {
    app.toasts.push(ToastKind::Info,
                    std::to_string(raised) + " new episode" + (raised == 1 ? "" : "s") + " aired",
                    app.tick_count);
  }
  // Re-sync whichever in-memory row copies are already loaded, same
  // reasoning as clear_notice_pending — a toast with no visible marker (or a
  // seeded mark the next check would re-derive) until the next manual reload
  // would be a confusing half-update.
  if (!app.history.rows.empty()) load_history(app);
  if (!app.schedule.rows.empty()) load_schedule(app);
}

// --- P15 resolve-walk transport bridge -------------------------------------

// Build the per-call borrows the EpisodeSession / PrewarmState need.
// global_pref/translation are config-live (P18): "" preferred_provider means
// follow the registry's construction leader (03 §3.2), same as an unset
// Settings row.
EpisodeDeps build_episode_deps(App& app) {
  EpisodeDeps d;
  if (app.deps != nullptr) {
    d.store = app.deps->store;
    d.registry = app.deps->registry;
  }
  d.queue = app.queue;
  d.global_pref = app.config.preferred_provider;
  d.translation = parse_translation(app.config.translation).value_or(Translation::Sub);
  d.unix_now = now_epoch_secs();
  return d;
}

// Mirror the transport's grid state into App.episode so the pure grid render
// (views.cpp) reads only App, never the session. Called after every transport
// step. Repaints the watched marks from the store for the landed grid.
void mirror_session_to_episode(App& app) {
  if (!app.episode_session) return;
  const EpisodeSession& s = *app.episode_session;
  app.episode.for_id = s.for_id();
  app.episode.episodes = s.episodes();
  app.episode.provider_id = s.serving_id();
  app.episode.cursor = s.cursor();
  app.episode.loading = s.loading();
  app.episode.no_source = s.no_source();
  app.episode.fetched = !s.loading() && (!s.episodes().empty() || s.no_source());
  // Provider caption (05 §15): serving provider + pin + availability markers.
  app.episode.serving = s.serving().has_value() ? *s.serving() : std::string{};
  app.episode.pinned = s.pin().has_value() ? *s.pin() : std::string{};
  app.episode.avail.clear();
  for (const auto& [name, a] : s.avail()) {
    AvailMark m = AvailMark::Unchecked;
    switch (a) {
      case ProviderAvailability::Bound:     m = AvailMark::Bound; break;
      case ProviderAvailability::Absent:    m = AvailMark::Absent; break;
      case ProviderAvailability::Unchecked: m = AvailMark::Unchecked; break;
    }
    app.episode.avail.emplace_back(name, m);
  }
  refresh_watched_marks(app);
  recompute_loading(app);
  app.dirty = true;
}

// Turn one transport Feedback into a toast (04 §6: the session never toasts).
// The provider display name is looked up for the copy; a retired name falls
// back to the stored key.
void toast_feedback(App& app, const Feedback& fb) {
  auto disp = [&](const std::string& key) -> std::string {
    if (app.deps != nullptr && app.deps->registry != nullptr) {
      if (const StreamProvider* p = app.deps->registry->by_name(key); p != nullptr) {
        return std::string(p->display_name());
      }
    }
    return key;
  };
  switch (fb.kind) {
    case Feedback::Kind::Hop:
      app.toasts.push(ToastKind::Info, "trying " + disp(fb.provider), app.tick_count);
      return;
    case Feedback::Kind::NoMatch:
      app.toasts.push(ToastKind::Warning, "no match on " + disp(fb.provider) + " · trying others",
                      app.tick_count);
      return;
    case Feedback::Kind::PinKept:
      app.toasts.push(ToastKind::Warning, "no match on " + disp(fb.provider) + " · pin kept",
                      app.tick_count);
      return;
    case Feedback::Kind::PinUnreachable:
      app.toasts.push(ToastKind::Error, disp(fb.provider) + " unreachable · pin kept",
                      app.tick_count);
      return;
    case Feedback::Kind::DeadEnd:
      app.toasts.push(ToastKind::Warning, "no source for this show", app.tick_count);
      return;
    case Feedback::Kind::Fail: {
      const auto [kind, copy] = detail::provider_error_toast(fb.cause, disp(fb.provider));
      app.toasts.push(kind, copy, app.tick_count);
      return;
    }
    case Feedback::Kind::PinSet:
      app.toasts.push(ToastKind::Success, "pinned " + disp(fb.provider), app.tick_count);
      return;
    case Feedback::Kind::PinCleared:
      app.toasts.push(ToastKind::Info, "pin cleared", app.tick_count);
      return;
    case Feedback::Kind::PinNothing:
      app.toasts.push(ToastKind::Info, "nothing to pin", app.tick_count);
      return;
    case Feedback::Kind::PinPending:
      app.toasts.push(ToastKind::Info, "resolving · try again", app.tick_count);
      return;
    case Feedback::Kind::PinSaveFailed:
      app.toasts.push(ToastKind::Error,
                      fb.clearing ? "couldn't clear pin" : "couldn't save pin", app.tick_count);
      return;
  }
}

// Apply a batch of transport feedback + mirror the grid state.
void apply_feedback(App& app, const std::vector<Feedback>& fbs) {
  for (const Feedback& fb : fbs) toast_feedback(app, fb);
  mirror_session_to_episode(app);
}

}  // namespace

// ===========================================================================
// P7 pure helpers: A8 tier classifier + error->toast mapping (DESIGN §4.10).
// Exposed via detail:: (app.hpp) so tests can exercise them without a worker.
// ===========================================================================

namespace detail {

Tier classify_tier(const Enrichment& show, const StreamProvider& provider) {
  return provider.canonical_key(show).has_value() ? Tier::AKey : Tier::CSearch;
}

std::pair<ToastKind, std::string> provider_error_toast(const ProviderError& e,
                                                        std::string_view provider) {
  switch (e.kind) {
    case ProviderError::Kind::Network:
      return {ToastKind::Error, "network unreachable"};
    case ProviderError::Kind::Forbidden:
      return {ToastKind::Error, std::string(provider) + " blocked us"};
    case ProviderError::Kind::Server:
      return {ToastKind::Error, std::string(provider) + " is down"};
    case ProviderError::Kind::Http:
      return {ToastKind::Error, std::string(provider) + " returned an error"};
    case ProviderError::Kind::Decode:
      return {ToastKind::Error, "couldn't load episodes"};
    case ProviderError::Kind::Unsupported:
      return {ToastKind::Error, std::string(provider) + " returned an error"};
    case ProviderError::Kind::RateLimited:
      return {ToastKind::Error, std::string(provider) + " is rate-limiting us"};
  }
  return {ToastKind::Error, "playback failed"};  // unreachable.
}

std::pair<ToastKind, std::string> play_error_toast(const PlayError& e,
                                                    std::string_view provider) {
  (void)provider;  // no PlayError kind splices a provider name (DESIGN §4.10).
  switch (e.kind) {
    case PlayError::Kind::MpvNotFound:
      return {ToastKind::Error, "mpv not found · install mpv"};
    case PlayError::Kind::Spawn:
      return {ToastKind::Error, "mpv exited with error"};
    case PlayError::Kind::Wait:
      return {ToastKind::Error, "mpv exited with error"};
    case PlayError::Kind::Exit:
      return {ToastKind::Error, "mpv exited with error"};
    case PlayError::Kind::OpenFailed:
      return {ToastKind::Error, "stream didn't open · try again"};
    case PlayError::Kind::Resolve:
      return {ToastKind::Error, "playback failed"};
    case PlayError::Kind::UnsafeUrl:
    case PlayError::Kind::UnsafeArg:
      return {ToastKind::Error, "playback failed"};
  }
  return {ToastKind::Error, "playback failed"};  // unreachable.
}

}  // namespace detail

// ===========================================================================
// tick(App, Event) — mutate state. std::visit + overloaded{}, NO catch-all: a
// new Event alternative must fail to compile until handled here (A2).
// ===========================================================================

namespace {

// Bump the spinner phase and slow-color derivation is a draw concern; here we
// only advance the animation frame while something is loading.
void advance_spinner(App& app) {
  // The picker's probe and a transfer on the Transfers view have spinners of
  // their own, outside the bottom bar's loading state.
  const bool transfers_busy =
      (app.download_picker.open && app.download_picker.loading) ||
      (app.view == View::Transfers && app.downloads.in_flight() > 0);
  if (app.any_loading || transfers_busy) {
    app.spinner_phase = (app.spinner_phase + 1) % kSpinnerFrameCount;
    app.dirty = true;
  }
}

// Re-derive any_loading from the per-subsystem in-flight state. Called from
// every handler that changes that state — a stale (gen-dropped or query-
// mismatched) worker result must never kill the spinner a DIFFERENT in-flight
// worker still owns, so no handler writes any_loading directly. Stamps
// loading_since_tick on the false->true edge (the slow-spinner clock).
// demo_mode bypasses this (sets any_loading directly; no handler below ever
// fires there, so the demo spinner survives).
void recompute_loading(App& app) {
  // The active Discover axis slot's loading arm feeds the bottom-bar spinner
  // while a feed page is in flight (P17, 04 §8).
  const bool discover_loading = app.view == View::Discover && app.discover.slot().loading;
  const bool now =
      !app.search_inflight_query.empty() || app.episode.loading || discover_loading;
  if (now && !app.any_loading) app.loading_since_tick = app.tick_count;
  app.any_loading = now;
}

// Settings' Connect row (SettingsOutcome::ConnectRequested): bind the
// loopback synchronously so a bind failure is a toast, not a half-open modal
// (fast, local — never blocks the UI thread); open the browser; then run the
// accept loop off the render path (spawn_connect, A1). No AppDeps::http / no
// auth_file wired (demo_mode, most tests) degrades to a toast, same shape as
// a bind failure — there is nowhere to save a token to.
void open_connect(App& app) {
  if (app.queue == nullptr || app.deps == nullptr || app.deps->http == nullptr ||
      app.auth_file.empty()) {
    app.toasts.push(ToastKind::Error, "connect unavailable", app.tick_count);
    return;
  }
  auto started = loopback::Loopback::start();
  if (!started.has_value()) {
    app.toasts.push(ToastKind::Error, "could not start login server", app.tick_count);
    return;
  }
  loopback::Loopback lp = std::move(*started);
  const std::string url = lp.authorize_url();
  login::open_browser(url);
  loopback::Canceler canceler = lp.canceler();
  spawn_connect(*app.queue, *app.deps->http, std::move(lp), app.auth_file, now_epoch_secs());

  App::ConnectSession session;
  session.url = url;
  session.started = app.tick_count;
  session.copy = clipboard::copy;
  session.cancel = [canceler]() mutable { canceler.cancel(); };
  app.connect = std::move(session);
}

// MAL connect (P31 §9.1 slice 2). Structurally like spawn_connect but for
// Authorization Code + PKCE: no verifier callback, the Exchanger POSTs the
// token endpoint itself; the loopback binds /mal/callback instead of
// /callback and carries its own minted PKCE pair.
std::string account_display_mal(const Auth& auth, std::int64_t now) {
  if (!auth.mal.bearer().has_value()) return "not connected";
  // A dated token past its date. The next sync run renews it off the
  // refresh_token, so this reads "expired" only until that has happened —
  // or for good when MAL refused the refresh, and the connect row is the
  // way back.
  if (auth.mal.is_expired(now)) return "expired";
  // MAL's token exchange carries no display name (unlike AniList's Viewer
  // query) — slice 3's REST client fills mal.user_name-equivalent via a
  // follow-up /users/@me call; until then "connected" is what disk truth
  // actually holds.
  return "connected";
}

// The registration MAL calls are made under: the user's own when set, else
// the app's baked one; empty only with neither, when there is nothing to
// authorize (or refresh) against.
std::string mal_registration(const App& app) {
  return app.config.mal_client_id.empty() ? mal_catalog::kClientId : app.config.mal_client_id;
}

// Settings' MyAnimeList "connect" row (SettingsOutcome::MalConnectRequested).
// Same bind-synchronously-then-worker shape as open_connect; additionally
// refuses up front (a toast, not a half-open modal) when Config::
// mal_client_id is empty — the user has not registered a MAL app yet, so
// there is nothing to authorize against.
void open_mal_connect(App& app) {
  if (app.queue == nullptr || app.deps == nullptr || app.deps->http == nullptr ||
      app.auth_file.empty()) {
    app.toasts.push(ToastKind::Error, "connect unavailable", app.tick_count);
    return;
  }
  const std::string client_id = mal_registration(app);
  if (client_id.empty()) {
    app.toasts.push(ToastKind::Error, "set a mal client id first", app.tick_count);
    return;
  }
  auto started = mal_loopback::Loopback::start(client_id);
  if (!started.has_value()) {
    app.toasts.push(ToastKind::Error, "could not start login server", app.tick_count);
    return;
  }
  mal_loopback::Loopback lp = std::move(*started);
  const std::string url = lp.authorize_url();
  login::open_browser(url);
  mal_loopback::Canceler canceler = lp.canceler();
  spawn_mal_connect(*app.queue, *app.deps->http, std::move(lp), app.auth_file, now_epoch_secs());

  App::ConnectSession session;
  session.url = url;
  session.started = app.tick_count;
  session.copy = clipboard::copy;
  session.cancel = [canceler]() mutable { canceler.cancel(); };
  app.connect = std::move(session);
}

// Terminal MAL connect outcome -> UI. Same reload-then-toast shape as
// on_connect_result; no flush_sync call (P31's mirror push is slice 4 and
// rides the AniList sync flush's cadence, not its own worker).
void on_mal_connect_result(App& app, const MalConnectDone& done) {
  app.connect = std::nullopt;
  if (!app.auth_file.empty()) app.auth = Auth::load(app.auth_file);
  app.settings_mal_account = account_display_mal(app.auth, now_epoch_secs());

  switch (done.outcome) {
    case MalConnectOutcome::Ok:
      app.toasts.push(ToastKind::Success, "signed in to MyAnimeList", app.tick_count);
      // The account's list is the first thing worth seeing: pull it now
      // (the same post-connect bootstrap AniList's connect fires).
      flush_sync(app, /*pull_only=*/true);
      return;
    case MalConnectOutcome::NoClientId:
      app.toasts.push(ToastKind::Error, "set a mal client id first", app.tick_count);
      return;
    case MalConnectOutcome::NoCode:
      app.toasts.push(ToastKind::Error, "no code received", app.tick_count);
      return;
    case MalConnectOutcome::Rejected:
      app.toasts.push(ToastKind::Error, "MyAnimeList rejected the token", app.tick_count);
      return;
    case MalConnectOutcome::NetworkError:
      app.toasts.push(ToastKind::Error, "could not reach MyAnimeList", app.tick_count);
      return;
    case MalConnectOutcome::SaveFailed:
      app.toasts.push(ToastKind::Error, "signed in, but saving the token failed", app.tick_count);
      return;
    case MalConnectOutcome::BadState:
      app.toasts.push(ToastKind::Error, "login state mismatch", app.tick_count);
      return;
    case MalConnectOutcome::Canceled:
      return;  // never posted by the worker; unreachable in practice.
  }
}

// Terminal connect outcome -> UI (mirrors login.rs's on_connect_result):
// close the modal unconditionally, reload auth so the account row reflects
// disk truth after ANY outcome (06 §9 "token survives reloadAuth"), then
// toast. Canceled never reaches here (the worker doesn't post it).
void on_connect_result(App& app, const ConnectDone& done) {
  app.connect = std::nullopt;
  if (!app.auth_file.empty()) app.auth = Auth::load(app.auth_file);
  app.settings_account = account_display(app.auth);

  switch (done.outcome) {
    case ConnectOutcome::Ok:
      flush_sync(app, /*pull_only=*/false);
      app.toasts.push(ToastKind::Success, "signed in as " + done.user_name, app.tick_count);
      return;
    case ConnectOutcome::NoToken:
      app.toasts.push(ToastKind::Error, "no token received", app.tick_count);
      return;
    case ConnectOutcome::Rejected:
      app.toasts.push(ToastKind::Error, "AniList rejected the token", app.tick_count);
      return;
    case ConnectOutcome::NetworkError:
      app.toasts.push(ToastKind::Error, "could not reach AniList", app.tick_count);
      return;
    case ConnectOutcome::SaveFailed:
      app.toasts.push(ToastKind::Error, "signed in, but saving the token failed", app.tick_count);
      return;
    case ConnectOutcome::BadState:
      app.toasts.push(ToastKind::Error, "login state mismatch", app.tick_count);
      return;
    case ConnectOutcome::Canceled:
      return;  // never posted by the worker; unreachable in practice.
  }
}

// --- AniList sync (P20, 06 §5) ----------------------------------------------

// A live, unexpired token (06 §5.5 anilist_connected).
bool anilist_connected(const App& app) {
  return app.auth.anilist.bearer().has_value() && !app.auth.anilist.is_expired(now_epoch_secs());
}

bool mal_connected(const App& app) {
  return app.auth.mal.bearer().has_value() && !app.auth.mal.is_expired(now_epoch_secs());
}

// The master switch ANDed with the connection (06 §5.5 sync_enabled): the
// gate on whether to spawn any sync at all.
bool sync_enabled(const App& app) {
  return app.config.anilist_sync_enabled && anilist_connected(app);
}

// A MyAnimeList sign-in a sync run can still use: a live token, or one past
// its date that holds a refresh_token — the run's pull renews it before the
// push. Only a reconnect mends one with neither.
bool mal_renewable(const App& app) {
  return mal_connected(app) ||
         (app.auth.mal.bearer().has_value() && !app.auth.mal.refresh_token.empty());
}

// Whether a sync run has any tracker to talk to: AniList under its master
// switch, or the MAL mirror (which pulls the account's list and pushes edits
// whenever it is signed in — a MAL-only account syncs too).
bool any_tracker(const App& app) { return sync_enabled(app) || mal_renewable(app); }

// Arm the action-flush debounce after a status/play edit (ROD-291). A no-op
// when no tracker is connected.
void arm_sync(App& app) {
  if (any_tracker(app)) app.sync_flush_deadline = app.tick_count + kSyncFlushTicks;
}

// Spawn a sync run, unless one is already inflight (re-arm to retry) or the
// gate is closed. `pull_only` is the launch-refresh path (06 §5.2).
void flush_sync(App& app, bool pull_only) {
  // The launch refresh (pull_only) runs with no account too: the airing
  // stamps it carries are public data, and the account halves go quiet on
  // their own (NoToken / Disabled outcomes toast nothing).
  if (!any_tracker(app) && !pull_only) return;
  if (app.syncing) {
    // A run is going; retry after another period rather than overlap.
    app.sync_flush_deadline = app.tick_count + kSyncFlushTicks;
    return;
  }
  if (app.queue == nullptr || app.deps == nullptr || app.deps->http == nullptr ||
      app.db_file.empty()) {
    return;  // nothing to Store::open / no client (demo_mode, no-persist tests).
  }
  spawn_sync(*app.queue, *app.deps->http, app.db_file, app.auth_file, mal_registration(app),
             app.auth, app.config.anilist_sync_enabled, pull_only, now_epoch_secs());
  app.syncing = true;
}

// A sync run finished: clear the inflight flag and toast what moved (DESIGN
// 4.10 up/down rows). Failures and no-ops are silent by design.
void on_sync_flushed(App& app, const SyncFlushed& s) {
  app.syncing = false;
  if (s.mal_token_rolled) {
    if (s.mal_token_unsaved) {
      app.toasts.push(ToastKind::Error, "renewed MyAnimeList sign-in, but saving it failed",
                      app.tick_count);
    } else {
      // The worker saved the renewed pair: follow it, so the account row and
      // mal_connected() read the new date rather than the old one's.
      if (!app.auth_file.empty()) app.auth = Auth::load(app.auth_file);
      app.settings_mal_account = account_display_mal(app.auth, now_epoch_secs());
      app.toasts.push(ToastKind::Info, "renewed MyAnimeList sign-in", app.tick_count);
    }
  }
  if (s.imported > 0) {
    app.toasts.push(ToastKind::Info, "+ " + std::to_string(s.imported) + " added from AniList",
                     app.tick_count);
  }
  if (s.reconciled > 0) {
    app.toasts.push(ToastKind::Info, "↓ " + std::to_string(s.reconciled) + " from AniList",
                     app.tick_count);
  }
  if (s.pushed > 0) {
    app.toasts.push(ToastKind::Info, "↑ " + std::to_string(s.pushed) + " to AniList",
                     app.tick_count);
  }
  if (s.mal_pushed > 0) {
    app.toasts.push(ToastKind::Info, "↑ " + std::to_string(s.mal_pushed) + " to MyAnimeList",
                     app.tick_count);
  }
  if (s.mal_imported > 0) {
    app.toasts.push(ToastKind::Info,
                    "+ " + std::to_string(s.mal_imported) + " added from MyAnimeList",
                    app.tick_count);
  }
  if (s.mal_pulled > 0) {
    app.toasts.push(ToastKind::Info, "\xE2\x86\x93 " + std::to_string(s.mal_pulled) + " from MyAnimeList",
                    app.tick_count);
  }
  if (s.mal_unauthorized) {
    // Whatever the stored date says, MAL is done with this sign-in.
    app.settings_mal_account = "expired";
    app.toasts.push(ToastKind::Warning, "MyAnimeList sign-in expired; reconnect under Settings",
                    app.tick_count);
  } else if (s.mal_pull_failed) {
    app.toasts.push(ToastKind::Warning, "couldn't pull your MyAnimeList list", app.tick_count);
  }
  if (s.mal_unsent > 0 && !s.mal_unauthorized) {
    app.toasts.push(ToastKind::Warning,
                    std::to_string(s.mal_unsent) +
                        (s.mal_unsent == 1 ? " change" : " changes") + " not sent to MyAnimeList",
                    app.tick_count);
  }
  // History follows every run: a pull stamps list edit times (its Recent
  // order) and the mirror's merges adopt MAL's values, and neither shows in
  // the counts above. A first import lands in an empty History that
  // check_schedule_notices (below) would not reload either. A run can also
  // leave a show under two ids (an import, a MAL id filled in): folded first,
  // which reloads by itself.
  if (!fold_twins(app)) load_history(app);
  if (s.imported + s.mal_imported + s.reconciled + s.mal_pulled + s.airing_refreshed > 0) {
    load_schedule(app);
  }
  // P37 slice 3: "after each sync pull" re-check. NOTE the honest premise
  // (P37 review): the pull reconciles status/progress/score only — the ONLY
  // writer of next_airing_* is P21's refresh-on-view of the selected show.
  // This hook therefore catches (a) clock passage since boot over rows whose
  // stored airing time just elapsed, and (b) marks against rows P21 healed
  // earlier in the session — not pull-delivered airing data. A bulk airing
  // refresh (the plan's optional season-wide AiringSchedule arm) is the
  // recorded gap for shows the user never opens.
  check_schedule_notices(app);
}

// --- Update check (P28, 06 §6.1) --------------------------------------------

// The boot-time worker (spawn_update_check below) found a strictly-newer
// release: a low-key Info whisper (05 §14 update_available), fired at most
// once since the worker itself runs at most once per session.
void on_update_available(App& app, const UpdateAvailable& u) {
  app.toasts.push(ToastKind::Info, "update available: v" + u.latest, app.tick_count);
}

// Default cell pixel geometry when the terminal reports none but still speaks
// kitty (A4 fallback): a typical 8×16 monospace cell keeps the transmitted box
// well-proportioned. Real geometry (cover_caps.cell) overrides this.
inline constexpr std::uint32_t kFallbackCellW = 8;
inline constexpr std::uint32_t kFallbackCellH = 16;

// The cover-art setting, applied. Off reads as a terminal without graphics:
// nothing is fetched and every slot shows its placeholder. What the detail
// slot held or had in flight is dropped (a fetch landing later finds its
// generation superseded), so turning the setting back on starts from the
// selection as it stands then. The grid's decoded covers stay in their store;
// they are simply not placed.
void reconcile_cover_art(App& app) {
  if (app.cover_caps.enabled == app.config.cover_art) return;
  app.cover_caps.enabled = app.config.cover_art;
  if (!app.cover_caps.enabled) {
    app.cover.clear();
    app.cover_gen.bump();
    app.cover_render.have_pixels = false;
    app.cover_render.pixels = CoverPixels{};
  }
  app.dirty = true;
}

// Reconcile the held CoverState against the current selection (05 §12 decision
// table) and act: Fetch spawns the worker; Clear/Suppress drop or hold the
// render store; UpToDate/None do nothing. Called from every transition that can
// change which show's cover should be on screen (selection move, detail entry,
// results landing, view change). Pure-decision + at-most-one spawn.
void reconcile_cover(App& app) {
  if (app.deps == nullptr || app.deps->covers == nullptr || app.queue == nullptr) {
    return;  // no cover pipeline wired (demo / fixture test without covers).
  }
  if (!app.cover_caps.images()) {
    // Placeholder mode: no fetch (nothing would be transmitted). The view draws
    // a dim box; keep the state machine idle so no spinner strands.
    return;
  }
  const std::optional<detail::CoverTarget> target = detail::cover_target(app);
  const std::optional<std::int64_t> tid =
      target.has_value() ? std::optional<std::int64_t>(target->id) : std::nullopt;
  const std::optional<std::string_view> turl =
      target.has_value() ? std::optional<std::string_view>(target->url) : std::nullopt;

  // The box the art must be sized for is part of "up to date": the same
  // show zoomed from a preview pane wants a bigger fetch, not the small
  // pixels stretched into the poster rect.
  const Rect r = detail::cover_rect(app);
  const std::uint32_t cw =
      app.cover_caps.cell.known() ? app.cover_caps.cell.width : kFallbackCellW;
  const std::uint32_t ch =
      app.cover_caps.cell.known() ? app.cover_caps.cell.height : kFallbackCellH;
  const std::uint32_t box_w = r.empty() ? 0 : static_cast<std::uint32_t>(r.w) * cw;
  const std::uint32_t box_h = r.empty() ? 0 : static_cast<std::uint32_t>(r.h) * ch;

  switch (app.cover.decide(tid, turl, app.tick_count, kCoverCooldownTicks, box_w, box_h)) {
    case CoverAction::None:
      return;
    case CoverAction::UpToDate:
      return;
    case CoverAction::Suppress:
      return;  // inside the 10s cooldown; the placeholder box stands.
    case CoverAction::Clear:
      app.cover.clear();
      app.cover_render.have_pixels = false;
      app.cover_render.pixels = CoverPixels{};
      app.dirty = true;
      return;
    case CoverAction::Fetch: {
      if (r.empty()) return;  // no room to place a cover this frame.
      const bool same_show =
          app.cover_render.have_pixels && app.cover_render.for_id == target->id;
      app.cover.begin_fetch(target->id, target->url, box_w, box_h);
      // A fresh cover supersedes any held pixels for a different show; a
      // re-size of the same show keeps the old pixels up until the new ones
      // land (a stretched frame beats a blank one).
      if (!same_show) app.cover_render.have_pixels = false;
      const Generation gen = app.cover_gen.bump();
      spawn_cover(*app.queue, *app.deps->covers, target->url, target->id, box_w,
                  box_h, gen);
      app.dirty = true;
      return;
    }
  }
}

// Refresh-on-view (P21, detail.rs maybe_enrich / 04 §10): freshness is judged
// locally, the network is spent only on miss/stale. Rides the same post-event
// reconcile as the cover, but independent of cover_art — metadata heals with
// covers off. Single-flight; a spawn refusal (no store / no seam / inflight)
// retries on the next reconcile. Keyed off selected_enrichment (the show the
// shared detail pane renders, 05 §15), NOT cover_target — a coverless import
// seed is exactly the row that most needs enriching.
void reconcile_enrich(App& app) {
  if (app.deps == nullptr || app.deps->store == nullptr || !app.deps->enrich ||
      app.queue == nullptr) {
    return;  // no enrich pipeline wired (demo / fixture test).
  }
  const Enrichment* shown = detail::selected_enrichment(app);
  if (shown == nullptr) {
    // No detail surface: the next selection re-arms the single-flight.
    app.enrich_checked = std::nullopt;
    return;
  }
  const std::int64_t id = shown->anilist_id;
  // Selection moved to a different show: re-arm (a stale answer for the old id
  // simply no longer matches in the handler).
  if (app.enrich_checked.has_value() && *app.enrich_checked != id) {
    app.enrich_checked = std::nullopt;
  }
  if (app.heal_checked.has_value() && *app.heal_checked != id) app.heal_checked = std::nullopt;
  if (app.enrich_checked == id || app.enrich_inflight) return;

  // A synthetic MAL-only row asks for its real AniList id first, however
  // fresh its metadata is; a miss leaves the freshness check below to the
  // next pass.
  if (id < 0 && app.deps->heal && app.heal_checked != id) {
    app.heal_checked = id;
    spawn_heal(*app.queue, app.deps->heal, id, shown->mal_id.value_or(-id));
    app.enrich_inflight = true;
    return;
  }

  const std::int64_t now = now_epoch_secs();
  auto stale = app.deps->store->enrichment_stale(id, now);
  // A store read error counts as fresh: no basis to spend network (detail.rs).
  if (!stale.has_value() || !*stale) {
    app.enrich_checked = id;
    return;
  }
  spawn_enrich(*app.queue, app.deps->enrich, id, shown->mal_id);
  app.enrich_checked = id;
  app.enrich_inflight = true;
}

// Reconcile the detail zoom's `c` section against the current selection
// (P36). Unlike reconcile_enrich this never fetches on its own — the section
// is on-demand, so the network is only spent while `visible` is true (armed
// by the `c` keypress). A selection move while visible re-arms: for_id/
// fetched/failed reset so the next reconcile spawns fresh, but `visible`
// itself survives (a standing per-session preference, matching app.pane).
void reconcile_char_recs(App& app) {
  if (app.deps == nullptr || !app.deps->char_recs || app.queue == nullptr) {
    return;  // no char_recs pipeline wired (demo / fixture test).
  }
  // Zoom-only (the state struct's own doc): `visible` survives demote as a
  // standing preference, but the section neither renders nor spends network
  // outside the Detail zoom — without this gate every Browse/History/Discover
  // cursor move under a surviving `visible` fired one GraphQL POST per
  // hovered show (P36 review).
  if (app.view != View::Detail) return;
  if (!app.char_recs.visible) return;
  const Enrichment* shown = detail::selected_enrichment(app);
  if (shown == nullptr) return;
  const std::int64_t id = shown->anilist_id;
  if (app.char_recs.for_id != id) {
    app.char_recs = CharactersRecsState{};
    app.char_recs.visible = true;
    app.char_recs.for_id = id;
  }
  // `failed` is terminal here (P36 review): draw renders "can't reach
  // AniList" and retry is MANUAL — a selection move or a `c` close/re-open
  // re-arms — the same never-refire shape as reconcile_enrich's
  // enrich_checked stamp. Without it a transport error respawned the fetch
  // every tick: a detached-thread + network busy-loop while offline.
  if (app.char_recs.fetched || app.char_recs.loading || app.char_recs.failed) return;
  app.char_recs.loading = true;
  spawn_char_recs(*app.queue, app.deps->char_recs, id, shown->mal_id);
}

// Keep the character page honest against the selection: it belongs to the
// show whose cast list opened it, so leaving the zoom or landing on another
// show closes it. While it stands open and unanswered, fetch — once; a failed
// fetch rests until the page is reopened.
void reconcile_character(App& app) {
  CharacterPageState& page = app.character;
  if (!page.open) return;
  const Enrichment* shown = detail::selected_enrichment(app);
  if (app.view != View::Detail || shown == nullptr || shown->anilist_id != page.show_id) {
    page = CharacterPageState{};
    app.dirty = true;
    return;
  }
  if (page.fetched || page.loading || page.failed) return;
  if (app.deps == nullptr || !app.deps->character || app.queue == nullptr) return;
  page.loading = true;
  spawn_character(*app.queue, app.deps->character, page.id);
}

// Character* handlers: session-only like the cast section, and a stale answer
// (the page closed or moved to another character meanwhile) is dropped first.

void on_character_done(App& app, const CharacterDone& ev) {
  CharacterPageState& page = app.character;
  if (!page.open || page.id != ev.for_id) return;
  page.loading = false;
  page.fetched = true;
  page.failed = false;
  page.missing = false;
  page.data = ev.data;
  app.toasts.clear_topic(kAnilistTopic);
  app.dirty = true;
}

void on_character_null(App& app, const CharacterNull& ev) {
  CharacterPageState& page = app.character;
  if (!page.open || page.id != ev.for_id) return;
  page.loading = false;
  page.fetched = true;
  page.failed = false;
  page.missing = true;
  page.data = CharacterDetail{};
  app.toasts.clear_topic(kAnilistTopic);
  app.dirty = true;
}

void on_character_failed(App& app, const CharacterFailed& ev) {
  CharacterPageState& page = app.character;
  if (!page.open || page.id != ev.for_id) return;
  page.loading = false;
  page.failed = true;
  app.dirty = true;
}

// Whether the `c` section actually RENDERS at the current geometry (P36
// review): draw_detail_zoom skips the split on a cramped frame
// (char_recs_section_height == 0), and key routing/Tab-focus must never
// target a section that isn't on screen.
bool char_recs_section_shown(const App& app) {
  return app.char_recs.visible &&
         detail::char_recs_section_height(content_height(app.win.rows)) > 0;
}

// A healed answer replaces the shown snapshot in place (detail.rs on_enrichment):
// shigoku's detail pane renders LIVE from selected_enrichment (no held `shown`
// copy), so "replace the snapshot" means patch the row the active source list
// serves — but only while the selection still names `for_id`. History reloads
// from the store (its merged row lands via load_history); Browse/Discover carry
// transient result rows the store never re-serves, so their selected row is
// patched directly with the merged enrichment.
void apply_enrichment_to_selection(App& app, std::int64_t for_id, const Enrichment& merged) {
  const Enrichment* shown = detail::selected_enrichment(app);
  if (shown == nullptr || shown->anilist_id != for_id) return;  // stale/scrolled away.
  if (detail::page_on_top(app) != nullptr) {
    app.pages.back().show = merged;
    return;
  }
  const View source = (app.view == View::Detail) ? app.detail_origin : app.view;
  if (source == View::History) return;  // load_history already refreshed the row.
  // Schedule is store-backed like History (P37; the caller reloads its rows
  // on a patch) — falling through to the Browse arm here wrote the schedule
  // show's enrichment into an unrelated catalog row (P36/P37 review).
  if (source == View::Schedule) return;
  if (source == View::Discover) {
    if (Enrichment* e = app.discover.selected_entry_mut(); e != nullptr) *e = merged;
    return;
  }
  // Transfers: the page's own copy, and the on-disk show it was opened over.
  if (source == View::Transfers) {
    if (app.transfers.zoomed.has_value() && app.transfers.zoomed->anilist_id == for_id) {
      app.transfers.zoomed = merged;
    }
    for (DiskShow& ds : app.transfers.disk) {
      if (ds.entry.has_value() && ds.entry->anilist_id == for_id) ds.entry = merged;
    }
    return;
  }
  // Browse (and the Detail zoom's Browse origin): the catalog cursor row.
  if (app.list_cursor >= 0 &&
      static_cast<std::size_t>(app.list_cursor) < app.catalog.size()) {
    app.catalog[static_cast<std::size_t>(app.list_cursor)].meta = merged;
  }
}

// --- Heal: a synthetic MAL-only row takes its real AniList id ---------------

// What the re-key changed, for the follow-up once the healed metadata landed.
struct HealedRow {
  std::int64_t old_id = 0;
  std::int64_t new_id = 0;
  bool grid_reset = false;  // the episode grid was open on the old id.
};

// Something in flight still writes under `id` with its own copy of the show
// (a play, a download, an armed play continuation, a resolve walk, a prewarm
// probe) and would mint the old row straight back.
bool writes_in_flight(const App& app, std::int64_t id) {
  if (app.play.active && app.play.for_id == id) return true;
  for (const DownloadJob& job : app.downloads.jobs) {
    if (job.active() && job.show_id == id) return true;
  }
  if (app.play_continuation.has_value() && app.play_continuation->for_id == id) return true;
  if (app.episode_session && app.episode_session->has_for_id() &&
      app.episode_session->for_id() == id &&
      (app.episode_session->loading() || app.episode_session->walk_active())) {
    return true;
  }
  return app.prewarm && app.prewarm->warming(id);
}

// The row, its children and its downloads move to the real id
// (Store::rekey_show), and the in-memory copies naming the old id follow:
// History's rows are renamed before the reload so its cursor stays on the
// row. nullopt = not now (busy, or the store refused); the row stays
// synthetic and a later view asks again.
std::optional<HealedRow> rekey_row(App& app, std::int64_t old_id, std::int64_t new_id) {
  if (writes_in_flight(app, old_id)) {
    debug_log("heal: " + std::to_string(old_id) + " busy, deferred");
    return std::nullopt;
  }
  auto moved = app.deps->store->rekey_show(old_id, new_id);
  if (!moved.has_value()) {
    debug_log("heal: rekey " + std::to_string(old_id) + " failed: " + moved.error().detail);
    return std::nullopt;
  }
  download::move_show_downloads(app.deps->download_dir, old_id, new_id);
  // A job that rests (failed, cancelled) follows the row: a retry lands in
  // the folder the files moved to.
  for (DownloadJob& job : app.downloads.jobs) {
    if (job.show_id == old_id) job.show_id = new_id;
  }
  for (Show& row : app.history.rows) {
    if (row.enrichment.anilist_id == old_id) row.enrichment.anilist_id = new_id;
  }
  for (Show& row : app.schedule.rows) {
    if (row.enrichment.anilist_id == old_id) row.enrichment.anilist_id = new_id;
  }
  for (ShowPage& page : app.pages) {
    if (page.show.anilist_id == old_id) page.show.anilist_id = new_id;
    if (page.below_id == old_id) page.below_id = new_id;
  }
  if (app.resume_demote == old_id) app.resume_demote = new_id;
  if (app.confirm_delete == old_id) app.confirm_delete = new_id;
  if (app.undo.has_value() && std::get<0>(*app.undo) == old_id) std::get<0>(*app.undo) = new_id;
  HealedRow out{old_id, new_id, false};
  if (app.episode_session && app.episode_session->has_for_id() &&
      app.episode_session->for_id() == old_id) {
    app.episode_session->reset();
    mirror_session_to_episode(app);
    out.grid_reset = true;
  }
  debug_log("heal: " + std::to_string(old_id) + " -> " + std::to_string(new_id));
  return out;
}

// After the healed metadata landed: Browse and Discover rows still naming the
// old id take the merged row, and a grid that was open on the old id reopens
// under the new one (bindings and episode cache moved with the row).
void finish_heal(App& app, const HealedRow& h, const Enrichment& merged) {
  for (CatalogRow& row : app.catalog) {
    if (row.meta.anilist_id == h.old_id) row.meta = merged;
  }
  app.discover.replace_show(h.old_id, merged);
  for (ShowPage& page : app.pages) {
    if (page.show.anilist_id == h.new_id) page.show = merged;
  }
  if (!h.grid_reset || !app.episode_session || app.deps->registry == nullptr ||
      app.queue == nullptr) {
    return;
  }
  const bool grid_open = app.pane == Pane::Detail || app.view == View::Detail;
  const Enrichment* shown = detail::selected_enrichment(app);
  if (!grid_open || shown == nullptr || shown->anilist_id != h.new_id) return;
  EpisodeDeps ed = build_episode_deps(app);
  apply_feedback(app, app.episode_session->engage(*shown, ed));
}

enum class TwinAdoption {
  None,      // no synthetic row holds the show under another id.
  Adopted,   // that row now lives under the show's id.
  Deferred,  // it does, but the re-key could not run now (busy or refused).
};

// A show met in Discover or Browse under its AniList id that the library
// holds as a synthetic MyAnimeList row (found by its MAL id): the row takes
// the show's id and metadata, so a later play or add lands on that one row
// instead of minting a second. Membership and list state stay the row's own.
// The caller opens a grid itself, so a grid the re-key reset stays closed.
TwinAdoption adopt_twin(App& app, Enrichment show) {
  if (show.anilist_id <= 0 || app.deps == nullptr || app.deps->store == nullptr) {
    return TwinAdoption::None;
  }
  const Show* listed = app.history.find(show);
  if (listed == nullptr || listed->enrichment.anilist_id >= 0) return TwinAdoption::None;
  std::optional<HealedRow> healed = rekey_row(app, listed->enrichment.anilist_id, show.anilist_id);
  if (!healed.has_value()) return TwinAdoption::Deferred;
  (void)app.deps->store->add_to_library(show, now_epoch_secs());
  load_history(app);
  if (!app.schedule.rows.empty()) load_schedule(app);
  healed->grid_reset = false;
  finish_heal(app, *healed, show);
  arm_sync(app);
  return TwinAdoption::Adopted;
}

// Shows the library holds twice — a synthetic MyAnimeList row and the same
// show under its AniList id — become one row under the real id. Left as two,
// both mirror the one MyAnimeList entry. A pair that is busy stays for the
// next call. True when anything was folded: History is then already reloaded.
bool fold_twins(App& app) {
  if (app.deps == nullptr || app.deps->store == nullptr) return false;
  Store& store = *app.deps->store;
  const auto twins = store.list_twin_rows();
  if (!twins.has_value() || twins->empty()) return false;
  std::vector<HealedRow> healed;
  for (const auto& [synthetic, real] : *twins) {
    if (const auto h = rekey_row(app, synthetic, real); h.has_value()) healed.push_back(*h);
  }
  if (healed.empty()) return false;
  // The reload first: a grid reopening below reads the selection from it.
  load_history(app);
  if (!app.schedule.rows.empty()) load_schedule(app);
  for (const HealedRow& h : healed) {
    if (auto merged = store.get_show(h.new_id); merged.has_value() && merged->has_value()) {
      finish_heal(app, h, (*merged)->enrichment);
    }
  }
  arm_sync(app);
  return true;
}

// --- Enrichment* handlers (P21, 05 §8 three-state law / app.rs) ------------

// A metadata answer overwrites drift fields but preserves user state (the store
// merge never clobbers list_status/progress), catalog_cache always refreshes,
// and a success doubles as the AniList recovery signal (§8.5). Renders from the
// canonical MERGED row, never the raw answer: the store merge can keep fields
// the fetch dropped (the read-back IS the merge).
void on_enrichment_refreshed(App& app, const EnrichmentRefreshed& ev) {
  app.enrich_inflight = false;
  if (app.deps == nullptr || app.deps->store == nullptr) return;
  Store& store = *app.deps->store;
  // A heal answer names the real id; from here on the row lives under it.
  const bool healed = ev.for_id < 0 && ev.enrichment.anilist_id > 0;
  std::optional<HealedRow> heal;
  if (healed) {
    heal = rekey_row(app, ev.for_id, ev.enrichment.anilist_id);
    if (!heal.has_value()) return;  // busy or failed: the next view asks again.
  }
  const std::int64_t row_id = healed ? ev.enrichment.anilist_id : ev.for_id;
  const std::int64_t now = now_epoch_secs();
  const std::int64_t ttl = enrichment_ttl_secs(
      ev.enrichment.status.has_value()
          ? std::optional<std::string_view>(*ev.enrichment.status)
          : std::nullopt);
  auto patched_res = store.patch_show_enrichment(ev.enrichment, /*stamp_fresh=*/true, now);
  const bool patched = patched_res.has_value() && *patched_res;
  (void)store.upsert_catalog_cache(ev.enrichment, now, now + ttl);
  if (patched || healed) {
    load_history(app);
    // Schedule holds its own store-row copies (P37): reload them too, or a
    // heal landed while browsing Schedule (fresh next_airing_*) stays
    // invisible until the next manual `C` (P37 review).
    if (!app.schedule.rows.empty()) load_schedule(app);
  }

  // Read the canonical merged row back (02 §3.5 forbids a read-time merge, so
  // the read-back IS the merge). Fall back to the raw answer if the read fails.
  std::optional<Enrichment> merged;
  if (patched) {
    if (auto sh = store.get_show(row_id); sh.has_value() && sh->has_value()) {
      merged = (*sh)->enrichment;
    }
  } else if (auto hit = store.get_catalog(row_id); hit.has_value() && hit->has_value()) {
    merged = (*hit)->enrichment;
  }
  apply_enrichment_to_selection(app, ev.for_id, merged.value_or(ev.enrichment));
  if (healed) finish_heal(app, *heal, merged.value_or(ev.enrichment));

  app.toasts.clear_topic(kAnilistTopic);
  app.dirty = true;
}

void on_enrichment_null(App& app, const EnrichmentNull& ev) {
  app.enrich_inflight = false;
  if (app.deps != nullptr && app.deps->store != nullptr) {
    (void)app.deps->store->stamp_enrichment_checked(ev.for_id, now_epoch_secs());
  }
  app.toasts.clear_topic(kAnilistTopic);
  app.dirty = true;
}

void on_enrichment_failed(App& app) {
  app.enrich_inflight = false;
  app.toasts.push_persistent(ToastKind::Error, std::string(kAnilistTopic),
                             "can't reach the catalog", app.tick_count);
  app.dirty = true;
}

// A heal that found nothing is silent: the row stays synthetic and the next
// reconcile runs the ordinary freshness check (heal_checked keeps it from
// asking again this selection).
void on_enrichment_heal_missed(App& app) {
  app.enrich_inflight = false;
  app.dirty = true;
}

// --- CharactersRecs* handlers (P36, 05 §8-style three-state) ----------------
//
// Session-cached only (no store write): the section exists to browse, not to
// persist, so unlike Enrichment* there is no catalog_cache/patch_show step
// here. A stale answer (the zoom moved to a different show while the fetch
// was out) is dropped by the for_id guard, same staleness idiom as apply_
// enrichment_to_selection.

void on_char_recs_done(App& app, const CharactersRecsDone& ev) {
  // The stale guard comes FIRST (P36 review): a stale answer must not clear
  // `loading` — when the selection moved on, `loading` belongs to the NEW
  // show's in-flight fetch, and clearing it here let the reconciler spawn a
  // duplicate.
  if (app.char_recs.for_id != ev.for_id) return;  // stale: zoom moved on.
  app.char_recs.loading = false;
  app.char_recs.data = ev.data;
  app.char_recs.fetched = true;
  app.char_recs.failed = false;
  app.char_recs.scroll = 0;
  app.toasts.clear_topic(kAnilistTopic);
  app.dirty = true;
}

void on_char_recs_null(App& app, const CharactersRecsNull& ev) {
  if (app.char_recs.for_id != ev.for_id) return;  // stale first, as above.
  app.char_recs.loading = false;
  app.char_recs.data = CharactersAndRecommendations{};
  app.char_recs.fetched = true;
  app.char_recs.failed = false;
  app.char_recs.scroll = 0;
  app.toasts.clear_topic(kAnilistTopic);
  app.dirty = true;
}

void on_char_recs_failed(App& app, const CharactersRecsFailed& ev) {
  if (app.char_recs.for_id != ev.for_id) return;  // stale first, as above.
  app.char_recs.loading = false;
  app.char_recs.failed = true;
  app.toasts.push_persistent(ToastKind::Error, std::string(kAnilistTopic),
                             "can't reach the catalog", app.tick_count);
  app.dirty = true;
}

// Discover filter overlay genre picker (P38, §9): no for_id staleness guard
// needed — the fetch is global/session-scoped, and it's only ever in flight
// while the overlay itself is open (spawned from the `f` open handler).
void on_genre_collection_done(App& app, const GenreCollectionDone& ev) {
  app.discover_filters.genres_loading = false;
  app.discover_filters.genres = ev.genres;
  app.discover_filters.genres_fetched = true;
  app.discover_filters.genres_failed = false;
  app.dirty = true;
}

void on_genre_collection_failed(App& app) {
  app.discover_filters.genres_loading = false;
  app.discover_filters.genres_failed = true;
  app.dirty = true;
}

std::string describe_key(const KeyEvent& k) {
  using S = KeyEvent::Special;
  if (k.ctrl && k.codepoint) {
    std::string s = "Ctrl-";
    s.push_back(static_cast<char>(k.codepoint));
    return s;
  }
  switch (k.special) {
    case S::None: break;
    case S::Enter: return "Enter";
    case S::Escape: return "Esc";
    case S::Backspace: return "Backspace";
    case S::Tab: return "Tab";
    case S::Up: return "Up";
    case S::Down: return "Down";
    case S::Left: return "Left";
    case S::Right: return "Right";
    case S::Home: return "Home";
    case S::End: return "End";
    case S::PageUp: return "PageUp";
    case S::PageDown: return "PageDown";
    case S::Delete: return "Delete";
  }
  if (k.codepoint) {
    // Encode the printable codepoint back to UTF-8 for the debug echo.
    std::string s;
    encode_utf8(k.codepoint, s);
    return s;
  }
  return "?";
}

// Registry display name for a provider key; a retired key falls back to
// itself (same rule as toast_feedback's local lambda).
std::string display_provider_name(const App& app, const std::string& key) {
  if (app.deps != nullptr && app.deps->registry != nullptr) {
    if (const StreamProvider* p = app.deps->registry->by_name(key); p != nullptr) {
      return std::string(p->display_name());
    }
  }
  return key;
}

// The play-continuation relaunch (03 §6.4, app.rs fire_play_at relaunch arm):
// launch the session's grid cell `idx` from the CONTINUATION's captured meta,
// keeping the continuation armed so a further failure grows `tried`.
void fire_play_at(App& app, std::size_t idx) {
  if (app.play.active || !app.play_continuation.has_value()) return;
  if (!app.episode_session || app.deps == nullptr || app.deps->registry == nullptr ||
      app.queue == nullptr)
    return;
  const App::PlayContinuation& cont = *app.play_continuation;
  const EpisodeSession& s = *app.episode_session;
  if (idx >= s.episodes().size() || !s.serving().has_value()) return;
  const std::string episode = s.episodes()[idx];
  double start_secs = 0.0;
  if (app.deps->store != nullptr) {
    auto r = app.deps->store->get_resume(cont.for_id, cont.translation, episode);
    if (r.has_value() && r->has_value()) {
      start_secs = (*r)->start_secs(app.config.resume_offset_sec);
    }
  }
  app.play.active = true;
  app.play.for_id = cont.for_id;
  app.play.episode = episode;
  app.play.translation = cont.translation;
  app.play.episode_index = static_cast<std::uint32_t>(idx) + 1;
  app.play.started_tick = app.tick_count;
  app.play.last_checkpoint_tick = app.tick_count;
  app.play.position = 0.0;
  app.play.duration = 0.0;
  app.play.provider = *s.serving();
  app.play.from_disk = false;
  app.play.disk_file.clear();
  app.play.mal_id = cont.mal_id;
  app.play.title_romaji = cont.title_romaji;
  spawn_play(*app.queue, *app.deps->registry, *app.deps, app.play.provider,
             s.serving_id(), episode, cont.for_id, start_secs, cont.translation,
             parse_quality(app.config.default_quality), cont.mal_id,
             cont.title_romaji, app.play.episode_index,
             aniskip::parse_skip_mode(app.config.skip_mode),
             player::parse_backend(app.config.player), app.config.player_path);
}

// The play-continuation consumer (03 §6.4, app.rs maybe_continue_play): once
// the walk lands a sibling grid, remap the in-progress episode (exact raw
// label, else 1-based ordinal) and relaunch. Runs after every episode event
// and after the synchronous hop path; a walk still in flight just waits.
void maybe_continue_play(App& app) {
  if (app.play.active || !app.play_continuation.has_value()) return;
  if (!app.episode_session) {
    app.play_continuation.reset();
    return;
  }
  const App::PlayContinuation& cont = *app.play_continuation;
  const EpisodeSession& s = *app.episode_session;
  const Translation translation =
      parse_translation(app.config.translation).value_or(Translation::Sub);
  if (!s.has_for_id() || s.for_id() != cont.for_id ||
      cont.translation != translation || s.no_source()) {
    app.play_continuation.reset();
    return;
  }
  if (s.loading()) return;  // walk still in flight: wait for its landing.
  if (!s.serving().has_value()) return;
  const std::string& serving = *s.serving();
  if (std::find(cont.tried.begin(), cont.tried.end(), serving) != cont.tried.end()) {
    // Nothing in flight and the grid still belongs to a burned provider: the
    // walk could not move, retire the continuation.
    app.play_continuation.reset();
    return;
  }
  const auto ix = map_episode_index(s.episodes(), cont.label, cont.ordinal);
  if (!ix.has_value()) {
    // Remap miss stops the continuation (03 §7); the label is provider text,
    // stripped before it touches a toast (ROD-435).
    const std::string raw = strip_controls(cont.label);
    app.toasts.push(ToastKind::Error,
                    "episode " + raw + " not found on " +
                        display_provider_name(app, serving),
                    app.tick_count);
    app.play_continuation.reset();
    return;
  }
  fire_play_at(app, *ix);
}

// The failed auto-open demotes to the History list (05 §10.6); the walk
// already toasted its failure classes on the way down (app.rs
// demote_resume_landing).
void demote_resume_landing(App& app) {
  app.resume_demote.reset();
  if (app.view == View::Detail) app.view = View::History;
  app.pane = Pane::List;
}

// Post-dispatch ride on the four episode events (app.rs tick's episode arm):
// the armed resume landing demotes on ITS show's dead end and clears on a
// successful load; the play continuation gets its consume chance.
void ride_episode_feedback(App& app, std::int64_t event_aid,
                           const std::vector<Feedback>& fbs) {
  bool dead_end = false;
  for (const Feedback& fb : fbs) {
    if (fb.kind == Feedback::Kind::DeadEnd) dead_end = true;
  }
  if (app.resume_demote.has_value() && *app.resume_demote == event_aid) {
    if (dead_end) {
      demote_resume_landing(app);
    } else if (app.episode.fetched && !app.episode.episodes.empty()) {
      app.resume_demote.reset();  // successful load clears the arm (05 §10.6).
    }
  }
  maybe_continue_play(app);
}

// Auto-open the most-recently-watched show parked on its resume episode
// (05 §10.6, app.rs open_resume_landing). Arms the demote: only THIS
// session's walk exhaust falls back to the list; user-driven opens never arm.
void open_resume_landing(App& app) {
  const auto aid = app.history.first_played();
  if (!aid.has_value()) return;
  const int visible = content_height(app.win.rows);
  app.history.select_aid(*aid, visible);
  const Show* sel = app.history.selected();
  if (sel == nullptr) return;
  if (app.win.cols >= kPaneSplitMin) {
    app.pane = Pane::Detail;
  } else {
    // Narrow History (DESIGN §5.4a): no pane exists, drill into the zoom.
    app.detail_origin = View::History;
    app.view = View::Detail;
  }
  if (app.episode_session && app.deps != nullptr && app.deps->registry != nullptr &&
      app.queue != nullptr) {
    app.resume_demote = *aid;
    if (app.prewarm) app.prewarm->cancel();
    EpisodeDeps ed = build_episode_deps(app);
    auto fb = app.episode_session->engage(sel->enrichment, ed);
    apply_feedback(app, fb);
    // A cached listing lands synchronously with no episode event to clear the
    // arm; a stranded arm would let a LATER same-show walk exhaust spuriously
    // demote (05 §10.6: only the auto-open's own walk may).
    if (app.episode.fetched && !app.episode.episodes.empty()) {
      app.resume_demote.reset();
    }
  }
}

// Handle a key. P6 wiring: q / Ctrl-C quit; view switch letters; `/` enters
// search; typing edits the query and (re)arms the debounce; Esc leaves search.
// The full bind set + worker fires are P7; here we only exercise the skeleton
// so the DoD demo can echo keys, animate, and quit.
// Keep the Browse cursor inside the visible band (browse.rs scroll rule; the
// History list has its own scroll_into_view — same contract, per-view state).
// File-scope, not an on_key local: P32's click-to-select shares it.
void browse_scroll_into_view(App& app) {
  const int list_visible = content_height(app.win.rows);
  if (list_visible <= 0) {
    app.browse_scroll = 0;
    return;
  }
  if (app.list_cursor < app.browse_scroll) {
    app.browse_scroll = app.list_cursor;
  } else if (app.list_cursor >= app.browse_scroll + list_visible) {
    app.browse_scroll = app.list_cursor - list_visible + 1;
  }
}

// Keep the `c` section's recommendation cursor inside its visible line band
// (P36 slice 3), same contract as browse_scroll_into_view. The section's
// height is content-dependent (views.hpp's char_recs_section_height), so this
// replays that geometry rather than assume a fixed viewport.
void char_recs_scroll_into_view(App& app) {
  const int content_rows = content_height(app.win.rows);
  const int section_h = detail::char_recs_section_height(content_rows);
  if (section_h <= 0) return;
  const std::size_t line =
      detail::char_recs_item_line(app.char_recs.data, app.char_recs.cursor);
  if (line < app.char_recs.scroll) {
    app.char_recs.scroll = line;
  } else if (line >= app.char_recs.scroll + static_cast<std::size_t>(section_h)) {
    app.char_recs.scroll = line - static_cast<std::size_t>(section_h) + 1;
  }
}

// Downward motion onto the last result fires the next page (05 §16,
// ROD-156 parity; browse.rs maybe_load_more). Gated on hasNextPage, the
// in-flight guard, and the results actually answering the live buffer.
// File-scope for the same P32 sharing reason.
void maybe_load_more(App& app) {
  if (app.catalog.empty()) return;
  if (static_cast<std::size_t>(app.list_cursor) + 1 != app.catalog.size()) return;
  if (!app.search_has_next) return;
  if (!app.search_inflight_query.empty()) return;
  if (app.search_answered != app.search_query) return;
  if (app.deps == nullptr || !app.deps->search || app.queue == nullptr) return;
  app.search_inflight_query = app.search_query;
  spawn_search(*app.queue, app.deps->search, app.search_query, app.search_page + 1);
  recompute_loading(app);
}

// What Esc should return to if the user switches views right now: the view
// itself, or — from inside the Detail zoom — the view the zoom sits over
// (Detail has no view letter to synthesize back through).
View back_target(const App& app) {
  return app.view == View::Detail ? app.detail_origin : app.view;
}

// Arm Esc before switching to `to`. Leaving a show's page for the view it was
// opened over keeps the trail as it is: a step naming `to` itself would leave
// Esc nothing to do there.
void arm_back(App& app, View to) {
  const View from = back_target(app);
  if (from == to) return;
  std::erase_if(app.view_trail, [&](View v) { return v == from || v == to; });
  app.view_trail.push_back(from);
}

// Put the list a show's page was opened from back on that show: the list may
// have been reloaded or reordered while other pages lay over it. False when it
// no longer holds the show.
bool reselect_in_origin(App& app, std::int64_t id) {
  const Enrichment* now = detail::selected_enrichment(app);
  if (now != nullptr && now->anilist_id == id) return true;
  const int visible = content_height(app.win.rows);
  if (app.detail_origin == View::History) return app.history.select_aid(id, visible);
  if (app.detail_origin == View::Schedule) return app.schedule.select_aid(id, visible);
  if (app.detail_origin == View::Browse) {
    for (std::size_t i = 0; i < app.catalog.size(); ++i) {
      if (app.catalog[i].meta.anilist_id != id) continue;
      app.list_cursor = static_cast<int>(i);
      browse_scroll_into_view(app);
      return true;
    }
  }
  return false;
}

// Move the episode grid's focus. The session owns the cursor and App.episode
// mirrors it, so navigation writes both: a later transport step (a finished
// play, a pin flip) must see the cell the user is on, not the one the grid
// landed on.
void set_grid_cursor(App& app, int ix) {
  app.episode.cursor = ix;
  if (app.episode_session && ix >= 0) {
    app.episode_session->set_cursor(static_cast<std::size_t>(ix));
  }
}

// --- downloads ----------------------------------------------------------------

// Start what the queue has room for.
void pump_downloads(App& app) {
  if (app.deps == nullptr || app.deps->registry == nullptr || app.queue == nullptr) return;
  const std::uint32_t parallel = app.config.effective_download_parallel();
  while (DownloadJob* next = app.downloads.next_to_start(parallel)) {
    const std::uint64_t id = next->id;
    if (!app.downloads.begin(id, app.tick_count)) break;
    spawn_download(*app.queue, *app.deps->registry, app.deps->http, *app.downloads.find(id),
                   app.deps->download_dir, app.deps->ffmpeg_path);
  }
  app.dirty = true;
}

// Stop a job. One that was only waiting leaves the queue's line at once; one
// in flight has its flag set and its ffmpeg signalled, and reports back
// itself.
void cancel_download(App& app, std::uint64_t id) {
  if (!app.downloads.cancel(id)) return;
  if (const DownloadJob* job = app.downloads.find(id); job != nullptr && job->child_pid) {
    const long pid = job->child_pid->load(std::memory_order_acquire);
    if (pid > 0) ::kill(static_cast<pid_t>(pid), SIGTERM);
  }
  app.dirty = true;
}

// "Frieren ep 7", for a toast.
std::string download_name(const DownloadJob& job) {
  const std::string ep = "ep " + strip_controls(job.episode);
  return job.title.empty() ? ep : job.title + " " + ep;
}

// What the Transfers cursor rests on, by identity rather than position: a
// job's id, a show's folder, a file's path. The list regroups whenever a job
// changes state and reindexes whenever the disk is read again, so whatever
// changes either takes the anchor first and puts the cursor back after.
struct TransfersAnchor {
  std::optional<std::uint64_t> job;
  std::string folder;
  std::string path;
};

TransfersAnchor transfers_anchor(const App& app) {
  TransfersAnchor anchor;
  const auto item = app.transfers.selected(app.downloads);
  if (!item.has_value()) return anchor;
  if (item->kind == TransfersState::Item::Kind::Job) {
    anchor.job = item->job;
    return anchor;
  }
  const DiskShow& ds = app.transfers.disk[item->show];
  anchor.folder = ds.folder;
  if (item->kind == TransfersState::Item::Kind::File) anchor.path = ds.files[item->file].path;
  return anchor;
}

// The cursor back on what it was on: the same job, the same file, else that
// file's show; when none of it is listed any more, the nearest row in range.
void restore_transfers_anchor(App& app, const TransfersAnchor& anchor) {
  const int visible = content_height(app.win.rows);
  bool placed = false;
  if (anchor.job.has_value()) {
    TransfersState::Item item;
    item.kind = TransfersState::Item::Kind::Job;
    item.job = *anchor.job;
    placed = app.transfers.select(item, visible, app.downloads);
  } else if (!anchor.folder.empty()) {
    for (std::size_t si = 0; si < app.transfers.disk.size() && !placed; ++si) {
      const DiskShow& ds = app.transfers.disk[si];
      if (ds.folder != anchor.folder) continue;
      TransfersState::Item item;
      item.kind = TransfersState::Item::Kind::Show;
      item.show = si;
      for (std::size_t fi = 0; fi < ds.files.size(); ++fi) {
        if (!anchor.path.empty() && ds.files[fi].path == anchor.path) {
          item.kind = TransfersState::Item::Kind::File;
          item.file = fi;
        }
      }
      placed = app.transfers.select(item, visible, app.downloads);
    }
  }
  if (!placed) app.transfers.clamp(visible, app.downloads);
}

// The library row for a show, else the catalog's cached card.
std::optional<Enrichment> stored_entry(const App& app, std::int64_t id) {
  if (app.deps == nullptr || app.deps->store == nullptr) return std::nullopt;
  if (auto row = app.deps->store->get_show(id); row.has_value() && row->has_value()) {
    return (*row)->enrichment;
  }
  if (auto hit = app.deps->store->get_catalog(id); hit.has_value() && hit->has_value()) {
    return (*hit)->enrichment;
  }
  return std::nullopt;
}

// Read the download root again: every show folder, named from the library
// where the library knows it. A .part some transfer in flight is writing is
// left out — the queue section already shows it.
void rescan_transfers(App& app, const TransfersAnchor& anchor) {
  app.transfers.disk.clear();
  app.transfers.confirm_delete = std::nullopt;
  if (app.deps != nullptr && !app.deps->download_dir.empty()) {
    std::vector<std::string> writing;
    for (const DownloadJob& job : app.downloads.jobs) {
      if (job.in_flight() && !job.dest.empty()) writing.push_back(download::part_path(job.dest));
    }
    const TitleLanguage pref = parse_title_language(app.config.title_language);
    for (download::LocalShow& local : download::scan_library(app.deps->download_dir)) {
      DiskShow ds;
      ds.folder = local.folder;
      ds.show_id = local.anilist_id;
      ds.title = local.folder;
      if (local.anilist_id.has_value()) ds.entry = stored_entry(app, *local.anilist_id);
      if (ds.entry.has_value()) {
        const Enrichment& e = *ds.entry;
        const std::string_view title = preferred_title(
            e.title_romaji,
            e.title_english ? std::optional<std::string_view>(*e.title_english) : std::nullopt,
            e.title_native ? std::optional<std::string_view>(*e.title_native) : std::nullopt,
            pref);
        if (!title.empty()) ds.title = std::string(title);
      }
      for (download::LocalEpisode& ep : local.episodes) {
        if (ep.partial &&
            std::find(writing.begin(), writing.end(), ep.path) != writing.end()) {
          continue;
        }
        ds.files.push_back(
            DiskFile{std::move(ep.label), ep.translation, std::move(ep.path), ep.bytes, ep.partial});
      }
      if (!ds.files.empty()) app.transfers.disk.push_back(std::move(ds));
    }
    std::stable_sort(app.transfers.disk.begin(), app.transfers.disk.end(),
                     [](const DiskShow& a, const DiskShow& b) { return a.title < b.title; });
  }
  restore_transfers_anchor(app, anchor);
  app.dirty = true;
}

// After the queue changed: the cursor goes back on what `anchor` named, and
// with the Transfers view up the disk is read again too — a finished file
// belongs in its on-disk section, a stopped one may have left a .part there.
void refresh_transfers_view(App& app, const TransfersAnchor& anchor) {
  if (app.view == View::Transfers) {
    rescan_transfers(app, anchor);
  } else {
    restore_transfers_anchor(app, anchor);
  }
}

// The size of a finished file on disk, when there is one.
std::optional<std::uint64_t> file_size(const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
  return static_cast<std::uint64_t>(st.st_size);
}

// The grid position a saved label stands for, for the progress ratchet: the
// label itself when it is a plain episode number the show can have, else 0
// (the play is then checkpointed but moves no progress).
std::uint32_t ordinal_of_label(std::string_view label, std::optional<std::uint32_t> total) {
  if (label.empty() || label.size() > 5) return 0;
  std::uint32_t n = 0;
  for (const char c : label) {
    if (c < '0' || c > '9') return 0;
    n = n * 10 + static_cast<std::uint32_t>(c - '0');
  }
  if (n == 0 || (total.has_value() && n > *total)) return 0;
  return n;
}

// Play a finished file from the Transfers view: the file itself, no source
// asked. A show the catalogue knows is checkpointed and counted like any
// play; one only its source names (no id) just plays.
void play_disk_file(App& app, const DiskShow& show, const DiskFile& file) {
  if (app.play.active) {
    app.toasts.push(ToastKind::Info, "something is already playing", app.tick_count);
    return;
  }
  if (app.deps == nullptr || app.deps->registry == nullptr || app.queue == nullptr) return;
  const std::int64_t for_id = show.show_id.value_or(0);
  const std::optional<std::uint32_t> total =
      show.entry.has_value() ? show.entry->total_episodes : std::nullopt;
  double start_secs = 0.0;
  if (for_id != 0 && app.deps->store != nullptr) {
    auto r = app.deps->store->get_resume(for_id, file.translation, file.label);
    if (r.has_value() && r->has_value()) {
      start_secs = (*r)->start_secs(app.config.resume_offset_sec);
    }
  }
  app.play_continuation.reset();
  app.play.active = true;
  app.play.for_id = for_id;
  app.play.episode = file.label;
  app.play.translation = file.translation;
  app.play.episode_index = for_id != 0 ? ordinal_of_label(file.label, total) : 0;
  app.play.started_tick = app.tick_count;
  app.play.last_checkpoint_tick = app.tick_count;
  app.play.position = 0.0;
  app.play.duration = 0.0;
  app.play.mal_id = show.entry.has_value() ? show.entry->mal_id : std::nullopt;
  app.play.title_romaji = show.entry.has_value() ? show.entry->title_romaji : show.title;
  app.play.provider.clear();
  app.play.from_disk = true;
  app.play.disk_file = file.path;
  spawn_play(*app.queue, *app.deps->registry, *app.deps, /*provider_name=*/{},
             /*provider_id=*/{}, file.label, for_id, start_secs, file.translation,
             parse_quality(app.config.default_quality), app.play.mal_id,
             app.play.title_romaji, app.play.episode_index,
             aniskip::parse_skip_mode(app.config.skip_mode),
             player::parse_backend(app.config.player), app.config.player_path, file.path);
  app.toasts.push(ToastKind::Info, "playing " + show.title + " ep " + strip_controls(file.label),
                  app.tick_count);
}

void on_key(App& app, const KeyEvent& k) {
  app.last_key_debug = describe_key(k);
  debug_log("ui key: " + app.last_key_debug);
  app.dirty = true;

  if (k.ctrl && k.codepoint == U'c') {
    app.quit = true;
    return;
  }

  if (app.bar == BarMode::Search) {
    using S = KeyEvent::Special;
    // History's `/` is a LOCAL filter over the already-loaded rows (05 §2):
    // synchronous, no debounce, no network — Browse's own query buffer and
    // async search worker are untouched. `on_filter_edited`/`on_filter_cleared`
    // rebuild the nav order + reset scroll every edit (cheap: an in-memory
    // watchlist, never AniList-sized).
    const bool in_history = app.view == View::History;
    std::string& query = in_history ? app.history.filter : app.search_query;
    if (k.special == S::Escape) {
      app.bar = BarMode::Idle;
      if (in_history) {
        app.history.on_filter_cleared();
      } else {
        app.search_query.clear();
        app.search_debounce_deadline = 0;
      }
      return;
    }
    if (k.special == S::Enter) {
      app.bar = BarMode::Idle;  // lock the search; focus moves to list (P7).
      app.pane = Pane::List;
      return;
    }
    if (k.special == S::Backspace) {
      if (!query.empty()) {
        // Drop one UTF-8 codepoint (trailing continuation bytes then the lead).
        while (!query.empty() && (static_cast<unsigned char>(query.back()) & 0xC0) == 0x80) {
          query.pop_back();
        }
        if (!query.empty()) query.pop_back();
      }
      if (in_history) {
        app.history.on_filter_edited();
      } else {
        app.search_debounce_deadline = app.tick_count + kSearchDebounceTicks;
      }
      return;
    }
    if (k.special == S::None && k.codepoint >= 0x20) {
      encode_utf8(k.codepoint, query);
      if (in_history) {
        app.history.on_filter_edited();
      } else {
        app.search_debounce_deadline = app.tick_count + kSearchDebounceTicks;
      }
      return;
    }
    return;  // other keys inert in search mode.
  }

  if (app.bar == BarMode::Score) {
    using S = KeyEvent::Special;
    // P34: a single-commit numeric prompt (unlike Search, nothing re-arms per
    // keystroke) over History's selected row. The prompt only opens with a
    // valid selection (the `s` keybind below checks), so app.history.selected()
    // returning nullptr here would mean the row vanished mid-edit (e.g. a
    // filter race) — treat that as a silent cancel, matching the store
    // writers' own unknown-show no-op law.
    if (k.special == S::Escape) {
      app.bar = BarMode::Idle;
      app.score_input.clear();
      return;
    }
    if (k.special == S::Enter) {
      app.bar = BarMode::Idle;
      const std::string input = std::move(app.score_input);
      app.score_input.clear();
      const Show* show = app.history.selected();
      if (show == nullptr || app.deps == nullptr || app.deps->store == nullptr) return;
      const ParsedScore parsed = parse_user_score(input);
      if (parsed.kind == ScoreParse::Invalid) return;  // junk: inert, no write.
      const std::int64_t aid = show->enrichment.anilist_id;
      const std::optional<std::uint32_t> score =
          parsed.kind == ScoreParse::Clear ? std::nullopt
                                            : std::optional<std::uint32_t>(parsed.value);
      if (!app.deps->store->set_user_score(aid, score).has_value()) {
        app.toasts.push(ToastKind::Error, "couldn't update score", app.tick_count);
        return;
      }
      load_history(app);
      arm_sync(app);
      return;
    }
    if (k.special == S::Backspace) {
      if (!app.score_input.empty()) app.score_input.pop_back();
      return;
    }
    // Only digits and one '.' are meaningful to parse_user_score; reject
    // anything else per keystroke so the buffer never needs its own
    // full-string validation while the user is still typing.
    if (k.special == S::None && k.codepoint < 0x80) {
      const char c = static_cast<char>(k.codepoint);
      const bool is_digit = c >= '0' && c <= '9';
      const bool is_dot = c == '.' && app.score_input.find('.') == std::string::npos;
      if (is_digit || is_dot) app.score_input.push_back(c);
    }
    return;  // other keys inert in score mode.
  }

  // --- P7 helpers, local to on_key (need app + the worker spawns above) ----

  // The currently selected show's Enrichment, or nullptr (empty list / OOB).
  // The same answer the detail renderer draws: the open/play/download
  // machinery below must act on the show the user is looking at, and inside
  // the Detail zoom that is the origin view's selection.
  auto selected_show = [&]() -> const Enrichment* {
    return detail::selected_enrichment(app);
  };

  // The Discover grid geometry for the current window (the same helper draw
  // uses — one geometry source for nav and render, discover.rs's GridGeo rule).
  auto discover_geo = [&]() {
    return grid_geo(app.win.cols, content_height(app.win.rows), app.cover_caps.cell);
  };

  // `P` in Discover: add the selected show to the watchlist (mints/merges the
  // show row, 02 §3.7) and fire the eager sibling-provider prewarm walk so a
  // later play is tier-0 (05 §10.4). A no-store build (demo / no-persist) just
  // toasts the add optimistically. The prewarm fire mirrors the PositionUpdate
  // site's gates/deps construction.
  // A show already on the list (under its own id, or as the synthetic row
  // a MyAnimeList import left: that row takes the show's id) is not added
  // again; the toast says where it stands.
  auto add_selected_to_library = [&]() {
    const Enrichment* show = selected_show();
    if (show == nullptr) return;
    if (app.history.find(*show) != nullptr) {
      const Enrichment target = *show;
      (void)adopt_twin(app, target);
      if (const Show* listed = app.history.find(target); listed != nullptr) {
        app.toasts.push(ToastKind::Info, "already on your list \xC2\xB7 " + list_state_text(*listed),
                        app.tick_count);
      }
      return;
    }
    if (app.deps != nullptr && app.deps->store != nullptr) {
      const auto res = app.deps->store->add_to_library(*show, now_epoch_secs());
      if (!res.has_value()) {
        app.toasts.push(ToastKind::Error, "couldn't add to your list", app.tick_count);
        return;
      }
      if (app.prewarm != nullptr) {
        // Live gates (app.rs on_plan): a user-facing resolve/launch or an
        // advancing fallback walk owns the CDN budget — the warm yields.
        PrewarmGates gates;
        gates.play_resolving =
            (app.play.active && app.play.duration == 0.0) ||
            (app.episode_session != nullptr && app.episode_session->loading());
        gates.fallback_active =
            app.episode_session != nullptr && app.episode_session->walk_active();
        PrewarmDeps pd;
        pd.store = app.deps->store;
        pd.registry = app.deps->registry;
        pd.queue = app.queue;
        pd.translation = Translation::Sub;
        pd.unix_now = now_epoch_secs();
        pd.now_tick = app.tick_count;
        app.prewarm->fire(*show, gates, pd);
      }
      arm_sync(app);
      load_history(app);
    }
    app.toasts.push(ToastKind::Success, "added to your list \xC2\xB7 planned", app.tick_count);
  };

  // Enter the detail pane for the selected row: fires the episode fetch if
  // this show isn't the one already loaded/loading (DESIGN §7.1/§7.2 — fetch
  // on detail entry, never on list hover; 03 §6.1 step 1: clear stale
  // in-flight want first — a fresh id bump always supersedes any prior worker
  // via the generation, even if the old one hasn't posted yet).
  auto open_detail = [&]() {
    const Enrichment* show = selected_show();
    if (show == nullptr) return;
    // A catalog show the library holds as a synthetic MyAnimeList row:
    // the row takes the show's id first, so the session engages (and a play
    // lands) on that row rather than minting a second.
    if (const View source = app.view == View::Detail ? app.detail_origin : app.view;
        detail::page_on_top(app) != nullptr || source == View::Discover ||
        source == View::Browse) {
      if (adopt_twin(app, *show) == TwinAdoption::Adopted) show = selected_show();
      if (show == nullptr) return;
    }
    // P37 slice 3: clear-on-open, regardless of which view opened it (05 §2-
    // style "cleared when the show is opened" — no view-specific branch, the
    // funnel here covers History/Schedule/Discover/Browse uniformly). Both
    // the in-memory copies (so the marker vanishes on the very next draw
    // without a reload) and the persisted row are cleared; a stale marker
    // reappearing after restart would violate clear-on-open.
    clear_notice_pending(app, show->anilist_id);
    app.pane = Pane::Detail;
    // P15: the resolve walk transport owns the open (tiers B/C, pins, absences,
    // routes, scoring). Its held-guard no-ops a re-entry on the same show+track,
    // so we no longer branch on episode.fetched here.
    if (app.episode_session && app.deps != nullptr && app.deps->registry != nullptr &&
        app.queue != nullptr) {
      // A user-facing resolve owns the CDN budget (03 §6.4): yield any prewarm
      // warm-walk so a background probe never races the user's resolve.
      if (app.prewarm) app.prewarm->cancel();
      EpisodeDeps ed = build_episode_deps(app);
      auto fb = app.episode_session->engage(*show, ed);
      apply_feedback(app, fb);
      return;
    }
    // Degraded path (no session/store — demo or a store-less test): keep the P7
    // first-hit resolve so the pty/demo harness still walks search→grid→play.
    if (app.episode.for_id == show->anilist_id && app.episode.fetched) return;
    app.episode = EpisodeState{};
    app.episode.for_id = show->anilist_id;
    if (app.deps != nullptr && app.deps->registry != nullptr && app.queue != nullptr) {
      app.episode.loading = true;
      recompute_loading(app);
      const Generation gen = app.episode_gen.bump();
      spawn_resolve_episodes(*app.queue, *app.deps->registry, *show, gen);
    }
  };

  // Open a show from a show's page (a recommendation, a character's
  // appearance): upsert catalog_cache (02 L2), then lay a page over the one it
  // was opened from, which stays as it is for Esc to return to. The char_recs
  // section and the character page belong to that show and go into the new
  // page's keeping, so it opens clean and a `c` there fetches its own answer.
  auto promote_show = [&](const Enrichment target) {
    if (app.deps != nullptr && app.deps->store != nullptr) {
      const std::int64_t now = now_epoch_secs();
      const std::int64_t ttl = enrichment_ttl_secs(
          target.status.has_value() ? std::optional<std::string_view>(*target.status)
                                    : std::nullopt);
      (void)app.deps->store->upsert_catalog_cache(target, now, now + ttl);
    }
    const Enrichment* below = selected_show();
    if (below == nullptr) return;
    ShowPage page;
    page.show = target;
    page.below_id = below->anilist_id;
    page.char_recs = std::exchange(app.char_recs, CharactersRecsState{});
    page.character = std::exchange(app.character, CharacterPageState{});
    app.pages.push_back(std::move(page));
    open_detail();
  };

  // Open the character page for a cast row. The row's own name, portrait and
  // voice seed the page; the rest arrives with the fetch (reconcile_character
  // spawns it). A row without an id has no page to open.
  auto open_character_page = [&](const CharacterEntry& c) {
    if (c.id == 0 || app.deps == nullptr || !app.deps->character) {
      app.toasts.push(ToastKind::Info, "no page for this character", app.tick_count);
      return;
    }
    app.character = CharacterPageState{};
    app.character.open = true;
    app.character.id = c.id;
    app.character.show_id = app.char_recs.for_id;
    app.character.name = c.name;
    app.character.image_url = c.image_url;
    app.character.show_voice = c.va_name;
  };

  // Enter on the `c` section: a character opens its page, a recommendation
  // opens that show.
  auto activate_char_recs_item = [&]() {
    const CharactersAndRecommendations& data = app.char_recs.data;
    const std::size_t nc = data.characters.size();
    if (app.char_recs.cursor < nc) {
      open_character_page(data.characters[app.char_recs.cursor]);
      return;
    }
    const std::size_t rec = app.char_recs.cursor - nc;
    if (rec < data.recommendations.size()) promote_show(data.recommendations[rec]);
  };

  // The character page's keys. It scrolls and selects on its own and hides
  // the grid, so every key but quit and the view switches stops here (true =
  // consumed).
  auto on_character_key = [&](const KeyEvent& key) -> bool {
    using S = KeyEvent::Special;
    CharacterPageState& page = app.character;
    const detail::CharacterPageBox box = detail::character_page_box(app);
    const std::vector<detail::CharacterLine> lines =
        detail::character_page_lines(page, box.w);
    auto close = [&]() { page = CharacterPageState{}; };
    if (key.ctrl) return true;
    switch (key.special) {
      case S::None:
        break;
      case S::Escape:
        close();
        return true;
      case S::Enter:
        if (page.selected.has_value() && *page.selected < page.data.appearances.size()) {
          promote_show(page.data.appearances[*page.selected].media);
        }
        return true;
      case S::PageDown:
        page.scroll += static_cast<std::size_t>(std::max(1, box.rows - 1));
        detail::character_page_clamp(page, lines, box.rows);
        return true;
      case S::PageUp: {
        const std::size_t by = static_cast<std::size_t>(std::max(1, box.rows - 1));
        page.scroll = page.scroll > by ? page.scroll - by : 0;
        return true;
      }
      case S::Home:
        detail::character_page_jump(page, lines, box.rows, /*top=*/true);
        return true;
      case S::End:
        detail::character_page_jump(page, lines, box.rows, /*top=*/false);
        return true;
      case S::Backspace:
      case S::Tab:
      case S::Up:
      case S::Down:
      case S::Left:
      case S::Right:
      case S::Delete:
        return true;  // the arrows arrive as hjkl.
    }
    switch (key.codepoint) {
      case U'q':
      case U'/':
      case U'B':
      case U'H':
      case U'D':
      case U'C':
      case U'T':
      case U'S':
        return false;  // quit and the view switches work from here too.
      case U'j':
        detail::character_page_step(page, lines, box.rows, 1);
        return true;
      case U'k':
        detail::character_page_step(page, lines, box.rows, -1);
        return true;
      case U'g':
        detail::character_page_jump(page, lines, box.rows, /*top=*/true);
        return true;
      case U'G':
        detail::character_page_jump(page, lines, box.rows, /*top=*/false);
        return true;
      case U's':
        if (detail::has_spoilers(page.data)) {
          page.reveal_spoilers = !page.reveal_spoilers;
          // The text reflows under the toggle: keep the cursor and the
          // scroll inside the new line list.
          detail::character_page_clamp(
              page, detail::character_page_lines(page, box.w), box.rows);
        }
        return true;
      case U' ':
      case U'h':
      case U'c':
        close();
        return true;
      default:
        return true;
    }
  };

  // Play the grid cell at app.episode.cursor: resolve+play via P5.
  auto play_focused_episode = [&]() {
    if (app.play.active) return;  // ONE play in flight at a time (04 §7.7).
    if (app.episode.cursor < 0 ||
        static_cast<std::size_t>(app.episode.cursor) >= app.episode.episodes.size())
      return;
    const Enrichment* show = selected_show();
    if (show == nullptr || app.deps == nullptr || app.deps->registry == nullptr ||
        app.queue == nullptr)
      return;
    // The grid must belong to the selected row, and it must have landed with
    // the provider-side id it was fetched under (Tier-A canonical key or the
    // Tier-C search hit). NEVER re-derive the id here: a Tier-C show has no
    // canonical_key, and its anilist_id is not a provider key — resolving by
    // it would 404 or, on an id collision, play the wrong show.
    if (app.episode.for_id != show->anilist_id) return;
    if (app.episode.provider_id.empty()) return;
    const std::size_t idx = static_cast<std::size_t>(app.episode.cursor);
    const std::string episode = app.episode.episodes[idx];
    const Translation translation =
        parse_translation(app.config.translation).value_or(Translation::Sub);
    // Resume start (03 §6.3.1): read the saved point for this (show, track,
    // ep) and apply the start rule (restart-if-watched / natural-end /
    // unusable; else back up config.resume_offset_sec). No store or no row →
    // start at 0.
    double start_secs = 0.0;
    if (app.deps->store != nullptr) {
      auto r = app.deps->store->get_resume(show->anilist_id, translation, episode);
      if (r.has_value() && r->has_value()) {
        start_secs = (*r)->start_secs(app.config.resume_offset_sec);
      }
    }
    // A user-initiated fire outranks any armed walk continuation (03 §6.4,
    // playback.rs fire): drop it rather than let a stale relaunch race this.
    app.play_continuation.reset();
    app.play.active = true;
    app.play.for_id = show->anilist_id;
    app.play.episode = episode;
    app.play.translation = translation;
    app.play.episode_index = static_cast<std::uint32_t>(idx) + 1;  // 1-based ordinal.
    app.play.started_tick = app.tick_count;
    app.play.last_checkpoint_tick = app.tick_count;
    app.play.position = 0.0;
    app.play.duration = 0.0;
    app.play.mal_id = show->mal_id;          // captured for the continuation
    app.play.title_romaji = show->title_romaji;  // relaunch (fire_play_at).
    // The grid's serving provider (empty on the degraded P7 path → primary()).
    app.play.provider = app.episode.serving;
    app.play.from_disk = false;
    app.play.disk_file.clear();
    spawn_play(*app.queue, *app.deps->registry, *app.deps, app.play.provider,
              app.episode.provider_id, episode, show->anilist_id, start_secs,
              translation, parse_quality(app.config.default_quality),
              show->mal_id, show->title_romaji, app.play.episode_index,
              aniskip::parse_skip_mode(app.config.skip_mode),
              player::parse_backend(app.config.player), app.config.player_path);
  };

  // `d` on the grid cell at app.episode.cursor: open the download picker over
  // it. An episode that already has a job (waiting, in flight, or stopped)
  // opens that job instead; otherwise the episode's stream is asked what it
  // offers, and Enter in the picker queues the row taken. Mirrors
  // play_focused_episode's gates (grid ownership, provider_id trust).
  auto open_download_picker = [&]() {
    if (app.episode.cursor < 0 ||
        static_cast<std::size_t>(app.episode.cursor) >= app.episode.episodes.size())
      return;
    const Enrichment* show = selected_show();
    if (show == nullptr || app.deps == nullptr || app.deps->registry == nullptr ||
        app.queue == nullptr)
      return;
    if (app.episode.for_id != show->anilist_id) return;
    if (app.episode.provider_id.empty()) return;
    if (app.deps->download_dir.empty()) {
      app.toasts.push(ToastKind::Warning, "downloads need a data dir", app.tick_count);
      return;
    }
    const std::size_t idx = static_cast<std::size_t>(app.episode.cursor);
    const std::string episode = app.episode.episodes[idx];
    const Translation translation =
        parse_translation(app.config.translation).value_or(Translation::Sub);

    DownloadPicker& picker = app.download_picker;
    const std::uint64_t token = picker.token + 1;
    picker = DownloadPicker{};
    picker.token = token;
    picker.open = true;

    DownloadJob& draft = picker.draft;
    draft.show_id = show->anilist_id;
    draft.title = std::string(preferred_title(
        show->title_romaji,
        show->title_english ? std::optional<std::string_view>(*show->title_english)
                            : std::nullopt,
        show->title_native ? std::optional<std::string_view>(*show->title_native)
                           : std::nullopt,
        parse_title_language(app.config.title_language)));
    draft.episode = episode;
    draft.ordinal = static_cast<std::uint32_t>(idx) + 1;
    draft.translation = translation;
    draft.provider = app.episode.serving;
    draft.provider_label =
        app.episode.serving.empty() ? std::string() : display_provider_name(app, app.episode.serving);
    draft.provider_id = app.episode.provider_id;
    draft.quality = parse_quality(app.config.effective_download_quality());
    draft.duration_secs = show->duration_minutes.value_or(0) * 60u;

    if (const DownloadJob* job =
            app.downloads.for_episode(show->anilist_id, translation, episode);
        job != nullptr && job->state != DownloadJob::State::Done) {
      picker.job = job->id;
      return;
    }
    if (const auto local = download::find_local_episode(app.deps->download_dir,
                                                        show->anilist_id, translation, episode)) {
      picker.on_disk = file_size(*local);
    }
    picker.loading = true;
    spawn_download_probe(*app.queue, *app.deps->registry, app.deps->http, token,
                         draft.provider, draft.provider_id, episode, translation, draft.quality);
  };

  // The show page over the Transfers view's selection: the show row itself,
  // the show a file belongs to, or the show a job is fetching. Only a show
  // the library or the catalog cache can describe has a page.
  auto open_transfers_show = [&]() {
    const auto item = app.transfers.selected(app.downloads);
    if (!item.has_value()) return;
    std::optional<Enrichment> entry;
    if (item->kind == TransfersState::Item::Kind::Job) {
      if (const DownloadJob* job = app.downloads.find(item->job); job != nullptr) {
        entry = stored_entry(app, job->show_id);
      }
    } else {
      entry = app.transfers.disk[item->show].entry;
    }
    if (!entry.has_value()) {
      app.toasts.push(ToastKind::Info,
                      item->kind == TransfersState::Item::Kind::Job
                          ? "no catalogue entry for this show"
                          : "no catalogue entry for this folder",
                      app.tick_count);
      return;
    }
    // The page holds its own copy of the show: the list under it regroups
    // and is read again while the page is up.
    app.transfers.zoomed = std::move(entry);
    app.detail_origin = View::Transfers;
    app.view = View::Detail;
    open_detail();
  };

  // Demote out of the Detail zoom (DESIGN §7.4: Space/h/Esc all do this).
  // A Discover or Schedule origin lands on a list-only view with no detail
  // pane — pane resets to List (app.rs demote's Discover arm; Schedule joins
  // it at P37, same reasoning: no Pane::Detail mode to return into).
  auto demote_zoom = [&]() {
    app.view = app.detail_origin;
    app.pane = (app.detail_origin != View::Discover && app.detail_origin != View::Schedule &&
                app.detail_origin != View::Transfers && app.win.cols >= kPaneSplitMin)
                   ? Pane::Detail
                   : Pane::List;
    // Back on the Transfers list: what finished while the page was up shows.
    if (app.view == View::Transfers) {
      app.transfers.zoomed.reset();
      rescan_transfers(app, transfers_anchor(app));
    }
    // The section's Tab-focus is a zoom-local sub-focus: leaving the zoom
    // drops it so a re-zoom always lands on the grid (the documented
    // CharactersRecsState::focused invariant — P36 review).
    app.char_recs.focused = false;
  };

  // Esc and Space on a show's page: back to the page it was opened from, with
  // what was open there, or out of the zoom.
  auto leave_page = [&]() {
    if (app.pages.empty()) {
      demote_zoom();
      return;
    }
    ShowPage left = std::move(app.pages.back());
    app.pages.pop_back();
    if (app.pages.empty() && !reselect_in_origin(app, left.below_id)) {
      demote_zoom();
      return;
    }
    app.char_recs = std::move(left.char_recs);
    app.character = std::move(left.character);
    // An answer that came while the page was covered was dropped: ask again.
    app.char_recs.loading = false;
    app.character.loading = false;
    open_detail();
  };

  // Content-region row count (draw()'s y0=kContentY0..y1=height-1
  // convention): the History list's scroll_into_view budget.
  const int list_visible = content_height(app.win.rows);

  // Reload History from the store (05 §2): re-read, cancel any armed delete
  // confirm (DESIGN §6.5 — its row identity can no longer be trusted), refresh
  // the shared detail pane's selection.
  auto reload_history = [&]() {
    load_history(app);
    app.confirm_delete = std::nullopt;
  };

  // Reload Schedule from the store (P37): same local-read discipline as
  // History, re-grouped at the current clock stamp.
  auto reload_schedule = [&]() { load_schedule(app); };

  // History status transitions (05 §4): store + memory move together (the
  // reload re-groups and the cursor follows the show's identity). Captures
  // the pre-mutation (status, progress) into the single-level undo. Shared by
  // p/x/c/w AND History's `P` (re-plan), which is just the 5th status value.
  auto on_status_key = [&](ListStatus status) {
    if (app.view != View::History || app.pane != Pane::List) return;
    const Show* show = app.history.selected();
    if (show == nullptr || app.deps == nullptr || app.deps->store == nullptr) return;
    const std::int64_t aid = show->enrichment.anilist_id;
    const auto before = std::make_tuple(aid, show->list_status, show->progress);
    if (!app.deps->store->set_list_status(aid, status, now_epoch_secs()).has_value()) {
      app.toasts.push(ToastKind::Error, "couldn't update status", app.tick_count);
      return;
    }
    app.undo = before;
    reload_history();
    arm_sync(app);
  };

  // `u` undoes the last status mutation (05 §4), keyed off the captured row
  // id, never the cursor. Single-level: consuming via reset enforces a second
  // `u` press is a no-op.
  auto on_undo = [&]() {
    if (app.view != View::History || app.pane != Pane::List) return;
    if (!app.undo.has_value() || app.deps == nullptr || app.deps->store == nullptr) return;
    const auto [aid, status, progress] = *app.undo;
    app.undo = std::nullopt;
    if (app.deps->store->restore_list_status(aid, status, progress, now_epoch_secs())
            .has_value()) {
      app.toasts.push(ToastKind::Info, "undone", app.tick_count);
    }
    reload_history();
    arm_sync(app);
  };

  // `r` recomputes progress from episode_progress (05 §4). Survives a pending
  // undo by CLEARING it (recompute itself is not undoable via `u`): the
  // c-then-r-then-u law.
  auto on_recompute = [&]() {
    if (app.view != View::History || app.pane != Pane::List) return;
    const Show* show = app.history.selected();
    if (show == nullptr || app.deps == nullptr || app.deps->store == nullptr) return;
    const std::int64_t aid = show->enrichment.anilist_id;
    if (app.deps->store->recompute_progress(aid, Translation::Sub, now_epoch_secs())
            .has_value()) {
      app.undo = std::nullopt;
      reload_history();
      app.toasts.push(ToastKind::Success, "progress reset", app.tick_count);
      arm_sync(app);
    } else {
      app.toasts.push(ToastKind::Error, "couldn't reset progress", app.tick_count);
    }
  };

  // `X` arms the hard-delete confirm (DESIGN §6.5); a no-op off the History
  // list or with no entry under the cursor.
  auto on_arm_delete = [&]() {
    if (app.view != View::History || app.pane != Pane::List) return;
    const Show* show = app.history.selected();
    if (show != nullptr) app.confirm_delete = show->enrichment.anilist_id;
  };

  // Armed-confirm key table (DESIGN §6.5): only y/Y fires; a repeat X stays
  // armed (defeats a key-repeat self-confirm); anything else cancels.
  auto on_confirm_key = [&](const KeyEvent& ck) {
    if (ck.special == KeyEvent::Special::None && !ck.ctrl &&
        (ck.codepoint == U'y' || ck.codepoint == U'Y')) {
      const std::int64_t aid = *app.confirm_delete;
      app.confirm_delete = std::nullopt;
      // ROD-220: the currently-playing show refuses the cascade; the confirm
      // is already disarmed above (freeze parity — a repeat X is needed to
      // try again).
      if (app.play.active && app.play.for_id == aid) {
        app.toasts.push(ToastKind::Warning, "can't delete, currently playing", app.tick_count);
        return;
      }
      if (app.deps != nullptr && app.deps->store != nullptr) {
        (void)app.deps->store->delete_show(aid);
      }
      if (app.undo.has_value() && std::get<0>(*app.undo) == aid) app.undo = std::nullopt;
      reload_history();
      return;
    }
    if (ck.special == KeyEvent::Special::None && !ck.ctrl && ck.codepoint == U'X') {
      return;  // repeat X: no-op, stays armed.
    }
    app.confirm_delete = std::nullopt;  // anything else cancels.
  };

  // The connect modal captures every key except Ctrl-C (handled above): esc
  // cancels the wait, c copies the url, anything else is swallowed (06 §9 /
  // DESIGN 5.5a — checked before every other mode, including the armed
  // confirm below).
  if (app.connect.has_value()) {
    using S = KeyEvent::Special;
    if (k.special == S::Escape) {
      // "stop waiting", not "cancel": a callback already landing still
      // completes (login.rs's worker only skips posting on Canceled); esc
      // only stops waiting for the RESULT (ROD-448 review).
      app.connect->cancel();
      app.connect = std::nullopt;
      return;
    }
    if (k.special == S::None && !k.ctrl && k.codepoint == U'c') {
      App::ConnectSession& s = *app.connect;
      s.copied = s.copy && s.copy(s.url) ? LinkCopy::Done : LinkCopy::Failed;
      return;
    }
    return;  // everything else inert while connecting.
  }

  // The Discover filter overlay (P38, §9) captures every key, same tier as
  // the connect modal above (checked before the armed confirm / normal-mode
  // switch): jk move the row cursor, hl cycle the row's value (Genre's hl
  // instead walks the fetched vocabulary), space toggles genre membership,
  // c clears every filter, enter commits the draft, esc discards it.
  if (app.discover_filters.visible) {
    using S = KeyEvent::Special;
    DiscoverFilterOverlay& ov = app.discover_filters;
    if (k.special == S::Escape) {
      ov.visible = false;
      return;
    }
    if (k.special == S::Enter) {
      app.discover.set_filters(ov.draft);
      ov.visible = false;
      return;
    }
    if (k.special != S::None || k.ctrl) return;  // everything else inert.
    switch (k.codepoint) {
      case U'j':
        ov.row_cursor = (ov.row_cursor + 1) % kFilterRows.size();
        return;
      case U'k':
        ov.row_cursor = (ov.row_cursor + kFilterRows.size() - 1) % kFilterRows.size();
        return;
      case U'h':
      case U'l': {
        const std::int64_t delta = k.codepoint == U'l' ? 1 : -1;
        switch (kFilterRows[ov.row_cursor]) {
          case FilterRow::Genre:
            if (!ov.genres.empty()) {
              const std::int64_t n = static_cast<std::int64_t>(ov.genres.size());
              std::int64_t idx = static_cast<std::int64_t>(ov.genre_cursor) + delta;
              idx = ((idx % n) + n) % n;
              ov.genre_cursor = static_cast<std::size_t>(idx);
            }
            return;
          case FilterRow::Year:
            cycle_year(ov.draft.year, delta,
                      std::max<std::uint32_t>(app.discover_cour.year, 1960));
            return;
          case FilterRow::Status:
            cycle_status(ov.draft.status, delta);
            return;
          case FilterRow::MinScore:
            cycle_min_score(ov.draft.min_score, delta);
            return;
        }
        return;
      }
      case U' ':
        if (kFilterRows[ov.row_cursor] == FilterRow::Genre && !ov.genres.empty()) {
          toggle_genre(ov.draft.genres, ov.genres[ov.genre_cursor]);
        }
        return;
      case U'c':
        ov.draft = DiscoverFilters{};
        return;
      default:
        return;
    }
  }

  // The download picker captures every key, the same tier as the two modals
  // above. Offer face: jk/arrows move, g/G jump, enter queues the row under
  // the cursor, esc leaves (a probe still out answers into a closed picker
  // and is dropped). Job face: x cancels a job that is still wanted or takes
  // a stopped one off the list, r retries a stopped one.
  if (app.download_picker.open) {
    using S = KeyEvent::Special;
    DownloadPicker& picker = app.download_picker;
    if (k.special == S::Escape) {
      picker.open = false;
      return;
    }
    if (k.ctrl) return;
    if (picker.job.has_value()) {
      const DownloadJob* job = app.downloads.find(*picker.job);
      if (job == nullptr || k.special != S::None) return;
      const TransfersAnchor anchor = transfers_anchor(app);
      if (k.codepoint == U'x') {
        if (job->active()) {
          cancel_download(app, job->id);
        } else {
          (void)app.downloads.remove(job->id);
          picker.open = false;
        }
        refresh_transfers_view(app, anchor);
      } else if (k.codepoint == U'r') {
        if (app.downloads.retry(job->id)) pump_downloads(app);
        refresh_transfers_view(app, anchor);
      }
      return;
    }
    if (picker.loading || !picker.failed.empty() || picker.offer.rows.empty()) return;
    const std::size_t last = picker.offer.rows.size() - 1;
    if (k.special == S::Down || (k.special == S::None && k.codepoint == U'j')) {
      if (picker.cursor < last) ++picker.cursor;
    } else if (k.special == S::Up || (k.special == S::None && k.codepoint == U'k')) {
      if (picker.cursor > 0) --picker.cursor;
    } else if (k.special == S::None && k.codepoint == U'g') {
      picker.cursor = 0;
    } else if (k.special == S::None && k.codepoint == U'G') {
      picker.cursor = last;
    } else if (k.special == S::Enter) {
      const OfferRow& row = picker.offer.rows[std::min(picker.cursor, last)];
      DownloadJob job = picker.draft;
      // A stream with nothing to choose from still takes the quality: its
      // list may read when the job resolves it again.
      job.rung = picker.offer.shape == StreamOffer::Shape::Ladder ? row.rung
                                                                  : Rung(picker.draft.quality);
      std::string what = "queued " + download_name(job) + " \xC2\xB7 " + offer_row_size(row);
      if (!job.provider_label.empty()) what += " \xC2\xB7 " + job.provider_label;
      const TransfersAnchor anchor = transfers_anchor(app);
      (void)app.downloads.add(std::move(job));
      picker.open = false;
      app.toasts.push(ToastKind::Info, what, app.tick_count);
      pump_downloads(app);
      refresh_transfers_view(app, anchor);
    }
    return;
  }

  // The armed confirm freezes EVERY other key (DESIGN §6.5): q does not quit,
  // cursor keys do not move, view switches do not fire. Only Ctrl-C (handled
  // above, unconditionally) escapes this gate.
  if (app.confirm_delete.has_value()) {
    on_confirm_key(k);
    return;
  }

  // The Transfers view's armed file delete, the same law: y deletes, a repeat
  // X stays armed, anything else cancels.
  if (app.transfers.confirm_delete.has_value()) {
    const std::string path = *app.transfers.confirm_delete;
    const bool plain = k.special == KeyEvent::Special::None && !k.ctrl;
    if (plain && k.codepoint == U'X') return;
    app.transfers.confirm_delete = std::nullopt;
    if (!plain || (k.codepoint != U'y' && k.codepoint != U'Y')) return;
    const TransfersAnchor anchor = transfers_anchor(app);
    download::LocalEpisode gone;
    gone.path = path;
    if (download::remove_local_episode(gone)) {
      app.toasts.push(ToastKind::Info, "deleted", app.tick_count);
    } else {
      app.toasts.push(ToastKind::Error, "couldn't delete the file", app.tick_count);
    }
    rescan_transfers(app, anchor);
    return;
  }

  // Settings claims its own keys first, like the armed-confirm gate above,
  // but only Ignored falls through (q/B/H/D/etc. still work when the cursor
  // isn't on an editable row) — settings.rs's on_settings_key ordering (05
  // §13: "q/view letters fall through when not editing").
  if (app.view == View::Settings) {
    std::vector<std::string> names;
    if (app.deps != nullptr && app.deps->registry != nullptr) {
      for (std::size_t i = 0; i < app.deps->registry->size(); ++i) {
        names.emplace_back(app.deps->registry->at(i)->name());
      }
    }
    const std::string translation_before = app.config.translation;
    const std::string title_language_before = app.config.title_language;
    const SettingsOutcome outcome = app.settings.on_key(k, app.config, names);
    switch (outcome) {
      case SettingsOutcome::Ignored:
        break;  // fall through to the global chain below.
      case SettingsOutcome::Consumed:
        return;
      case SettingsOutcome::ConfigChanged: {
        // History's title order follows the titles it shows: re-sort it
        // under the new language, the cursor on its show.
        if (app.config.title_language != title_language_before) {
          const Show* sel = app.history.selected();
          const std::optional<std::int64_t> anchor =
              sel != nullptr ? std::optional<std::int64_t>(sel->enrichment.anilist_id)
                             : std::nullopt;
          app.history.title_language = parse_title_language(app.config.title_language);
          app.history.rebuild(anchor);
        }
        // translation is the one row with a live re-key effect (mirrors the
        // :dub command): re-engage an already-engaged grid so it reflects the
        // new track. palette/etc. need no callback — draw() reads app.config
        // fresh every frame (§1 scope table, P18_PLAN.md).
        if (app.config.translation != translation_before && app.episode_session &&
            app.episode_session->has_for_id()) {
          const Enrichment* show = selected_show();
          if (show != nullptr && show->anilist_id == app.episode_session->for_id()) {
            app.episode_session->reset();
            EpisodeDeps ed = build_episode_deps(app);
            auto fb = app.episode_session->engage(*show, ed);
            apply_feedback(app, fb);
          }
        }
        return;
      }
      case SettingsOutcome::ConnectRequested:
        open_connect(app);
        return;
      case SettingsOutcome::MalConnectRequested:
        open_mal_connect(app);
        return;
    }
  }

  // Arrow keys alias hjkl in normal mode (DESIGN §6.1 pairs them; the P6
  // decoder has emitted them all along — they were inert until this point).
  // Search mode already returned above, so query editing is unaffected.
  KeyEvent key = k;
  if (!key.ctrl) {
    using S = KeyEvent::Special;
    if (key.special == S::Up) { key.special = S::None; key.codepoint = U'k'; }
    else if (key.special == S::Down) { key.special = S::None; key.codepoint = U'j'; }
    else if (key.special == S::Left) { key.special = S::None; key.codepoint = U'h'; }
    else if (key.special == S::Right) { key.special = S::None; key.codepoint = U'l'; }
  }

  if (app.view == View::Detail && app.character.open && on_character_key(key)) return;

  // Normal mode.
  if (key.special == KeyEvent::Special::None && !key.ctrl) {
    switch (key.codepoint) {
      case U'q':
        if (app.view == View::Settings) persist_settings(app);
        app.quit = true;
        return;
      case U'/':
        // `/` is "search AniList" from ANYWHERE except History, whose `/` is
        // the local filter (KEYS_AUDIT F1, generalizing the old Discover-only
        // redirect; Discover's OWN narrowing stays `f`, P38). Before the
        // redirect covered every view, Detail/Schedule/Settings armed the bar
        // over a surface that never shows results — and the debounced search
        // kept firing, replacing app.catalog under a live Browse-origin zoom.
        // Settings persists on the way out, same as the view-letter arms.
        if (app.view != View::Browse && app.view != View::History) {
          if (app.view == View::Settings) persist_settings(app);
          arm_back(app, View::Browse);
          app.view = View::Browse;
          app.pane = Pane::List;
        }
        app.bar = BarMode::Search;
        if (app.view == View::History) {
          app.history.filter.clear();  // re-opening always starts fresh.
        } else {
          app.search_query.clear();
        }
        return;
      // Same-view switches are no-ops that preserve the pane (05 §6, app.rs
      // switch_view's early return); Settings persists on the way OUT only.
      case U'B':
        if (app.view == View::Browse) return;
        if (app.view == View::Settings) persist_settings(app);
        arm_back(app, View::Browse);
        app.view = View::Browse;
        app.pane = Pane::List;
        return;
      case U'H':
        if (app.view == View::History) return;  // goto, not toggle — but inert in place.
        if (app.view == View::Settings) persist_settings(app);
        arm_back(app, View::History);
        app.view = View::History;
        app.pane = Pane::List;
        reload_history();
        return;
      case U'D':
        if (app.view == View::Discover) return;
        if (app.view == View::Settings) persist_settings(app);
        arm_back(app, View::Discover);
        app.view = View::Discover;
        return;
      case U'C':
        if (app.view == View::Schedule) return;
        if (app.view == View::Settings) persist_settings(app);
        arm_back(app, View::Schedule);
        app.view = View::Schedule;
        reload_schedule();
        return;
      case U'S':
        if (app.view == View::Settings) return;
        arm_back(app, View::Settings);
        app.view = View::Settings;
        return;
      case U'T':
        if (app.view == View::Transfers) return;
        if (app.view == View::Settings) persist_settings(app);
        arm_back(app, View::Transfers);
        app.view = View::Transfers;
        app.pane = Pane::List;
        rescan_transfers(app, transfers_anchor(app));
        return;
      // Discover axis controls (04 §7.5): `[`/`]` cycle with wraparound (both
      // re-arm a failed slot); `1`-`4` direct select. Inert off Discover.
      case U'[': if (app.view == View::Discover) app.discover.cycle_axis(-1); return;
      case U']': if (app.view == View::Discover) app.discover.cycle_axis(1); return;
      case U'1': if (app.view == View::Discover) app.discover.select_axis(0); return;
      case U'2': if (app.view == View::Discover) app.discover.select_axis(1); return;
      case U'3': if (app.view == View::Discover) app.discover.select_axis(2); return;
      case U'4': if (app.view == View::Discover) app.discover.select_axis(3); return;
      case U'5': if (app.view == View::Discover) app.discover.show_similar(); return;
      // `~`: Discover's Similar feed for the selected show, from any view that
      // has one (a list, the grid, the show page).
      case U'~': {
        if (app.view != View::Browse && app.view != View::History &&
            app.view != View::Schedule && app.view != View::Discover &&
            app.view != View::Detail) {
          return;
        }
        const Enrichment* show = detail::selected_enrichment(app);
        if (show == nullptr) return;
        SimilarSeed seed;
        seed.anilist_id = show->anilist_id;
        seed.mal_id = show->mal_id;
        seed.title = std::string(preferred_title(
            show->title_romaji,
            show->title_english ? std::optional<std::string_view>(*show->title_english)
                                : std::nullopt,
            show->title_native ? std::optional<std::string_view>(*show->title_native)
                               : std::nullopt,
            parse_title_language(app.config.title_language)));
        arm_back(app, View::Discover);
        app.discover.open_similar(std::move(seed));
        app.view = View::Discover;
        return;
      }
      case U'f':
        // Discover filter overlay (P38, §9): opens with the current
        // committed filters as the starting draft (re-editing, not always a
        // fresh blank), and lazily fires the genre-vocabulary fetch on
        // first open per session (genres_fetched gates a re-fetch storm).
        if (app.view == View::Discover) {
          app.discover_filters.visible = true;
          app.discover_filters.draft = app.discover.filters();
          app.discover_filters.row_cursor = 0;
          app.discover_filters.genre_cursor = 0;
          if (!app.discover_filters.genres_fetched && !app.discover_filters.genres_loading &&
              app.deps != nullptr && app.deps->genre_collection && app.queue != nullptr) {
            app.discover_filters.genres_loading = true;
            spawn_genre_collection(*app.queue, app.deps->genre_collection);
          }
        } else if (app.view == View::History && app.pane == Pane::List) {
          // History: step the status filter (the list's one narrowing
          // besides `/`); `F` below clears it. The behind stop reads the
          // clock, so stamp it first.
          app.history.now_secs = now_epoch_secs();
          app.history.cycle_status_filter(1);
          app.dirty = true;
        }
        return;
      case U'F':
        if (app.view == View::History && app.pane == Pane::List) {
          app.history.clear_status_filter();
          app.dirty = true;
        }
        return;
      case U'o':
        // History: flip the order inside each group between latest activity
        // and title, remembered in the config at once.
        if (app.view == View::History && app.pane == Pane::List) {
          const HistorySort next = app.history.sort == HistorySort::Title ? HistorySort::Recent
                                                                          : HistorySort::Title;
          app.history.set_sort(next);
          if (const Show* sel = app.history.selected(); sel != nullptr) {
            (void)app.history.select_aid(sel->enrichment.anilist_id, list_visible);
          }
          app.config.history_sort = std::string(to_string(next));
          app.toasts.push(ToastKind::Info,
                          next == HistorySort::Title ? "sorted by title"
                                                     : "sorted by latest activity",
                          app.tick_count);
          if (!app.config_file.empty()) toast_config_unsaved(app, write_config(app));
          app.dirty = true;
        }
        return;
      case U'j':
        if (app.view == View::Discover) {
          app.discover.nav(0, 1, discover_geo());
        } else if (app.view == View::Browse && app.pane == Pane::List) {
          if (!app.catalog.empty() &&
              static_cast<std::size_t>(app.list_cursor) + 1 < app.catalog.size())
            ++app.list_cursor;
          browse_scroll_into_view(app);
          maybe_load_more(app);  // Down at the last result fires the next page.
        } else if (app.view == View::History && app.pane == Pane::List) {
          app.history.nav(1, list_visible);
        } else if (app.view == View::Schedule) {
          app.schedule.nav(1, list_visible);
        } else if (app.view == View::Transfers) {
          app.transfers.nav(1, list_visible, app.downloads);
        } else if (app.view == View::Detail && char_recs_section_shown(app) &&
                   app.char_recs.focused) {
          // The section owns j/k while Tab-focused AND actually rendered (a
          // cramped frame skips the split — keys must not move an invisible
          // cursor); its cursor is the Enter target, never the grid's.
          const std::size_t n = detail::char_recs_item_count(app.char_recs.data);
          if (n > 0 && app.char_recs.cursor + 1 < n) ++app.char_recs.cursor;
          char_recs_scroll_into_view(app);
        } else if ((app.view == View::Browse && app.pane == Pane::Detail) ||
                  (app.view == View::History && app.pane == Pane::Detail) ||
                  app.view == View::Detail) {
          // P33: one visual row down (grid geometry, not flat +1).
          if (!app.episode.episodes.empty()) {
            const int per_row = static_cast<int>(detail::episode_grid_per_row(app));
            const int last = static_cast<int>(app.episode.episodes.size()) - 1;
            set_grid_cursor(app, std::min(last, app.episode.cursor + per_row));
          }
        }
        return;
      case U'k':
        if (app.view == View::Discover) {
          app.discover.nav(0, -1, discover_geo());
        } else if (app.view == View::Browse && app.pane == Pane::List) {
          if (app.list_cursor > 0) --app.list_cursor;
          browse_scroll_into_view(app);
        } else if (app.view == View::History && app.pane == Pane::List) {
          app.history.nav(-1, list_visible);
        } else if (app.view == View::Schedule) {
          app.schedule.nav(-1, list_visible);
        } else if (app.view == View::Transfers) {
          app.transfers.nav(-1, list_visible, app.downloads);
        } else if (app.view == View::Detail && char_recs_section_shown(app) &&
                   app.char_recs.focused) {
          if (app.char_recs.cursor > 0) --app.char_recs.cursor;
          char_recs_scroll_into_view(app);
        } else if ((app.view == View::Browse && app.pane == Pane::Detail) ||
                  (app.view == View::History && app.pane == Pane::Detail) ||
                  app.view == View::Detail) {
          // P33: one visual row up (grid geometry, not flat -1).
          if (!app.episode.episodes.empty()) {
            const int per_row = static_cast<int>(detail::episode_grid_per_row(app));
            set_grid_cursor(app, std::max(0, app.episode.cursor - per_row));
          }
        }
        return;
      // g/G jump (05 §1.1, app.rs on_jump): a focused detail surface consumes
      // it for the grid; else the focused list jumps. No load-more on a jump.
      case U'g':
      case U'G': {
        const bool top = (key.codepoint == U'g');
        if (app.view == View::Discover) {
          // KEYS_AUDIT F3: first/last card of the active axis slot — every
          // other list surface jumped on g/G, the Discover grid was the gap.
          const auto& entries = app.discover.slot().entries;
          if (!entries.empty()) {
            app.discover.select(top ? 0 : entries.size() - 1, discover_geo());
          }
          return;
        }
        const bool on_detail_surface =
            app.view == View::Detail ||
            ((app.view == View::Browse || app.view == View::History) &&
             app.pane == Pane::Detail);
        if (on_detail_surface) {
          // KEYS_AUDIT F4: while the `c` section holds Tab focus, g/G jump
          // its cursor — the same ownership rule j/k follow.
          if (app.view == View::Detail && char_recs_section_shown(app) &&
              app.char_recs.focused) {
            const std::size_t n = detail::char_recs_item_count(app.char_recs.data);
            if (n > 0) {
              app.char_recs.cursor = top ? 0 : n - 1;
              char_recs_scroll_into_view(app);
            }
            return;
          }
          if (!app.episode.episodes.empty()) {
            set_grid_cursor(app,
                            top ? 0 : static_cast<int>(app.episode.episodes.size()) - 1);
          }
          return;
        }
        if (app.view == View::Browse && app.pane == Pane::List) {
          if (!app.catalog.empty()) {
            app.list_cursor = top ? 0 : static_cast<int>(app.catalog.size()) - 1;
            browse_scroll_into_view(app);
          }
          return;
        }
        if (app.view == View::History && app.pane == Pane::List) {
          app.history.jump(top, list_visible);
        }
        if (app.view == View::Schedule) {
          app.schedule.jump(top, list_visible);
        }
        if (app.view == View::Transfers) {
          app.transfers.jump(top, list_visible, app.downloads);
        }
        return;
      }
      case U'h':
        if (app.view == View::Discover) { app.discover.nav(-1, 0, discover_geo()); return; }
        // P33: inside the focused grid, h/Left steps the episode cursor back
        // one cell — it loses its "back to list"/demote meaning there (Esc/
        // space already cover back; DoD table: grid focused vs list pane).
        if ((app.view == View::Browse && app.pane == Pane::Detail) ||
            (app.view == View::History && app.pane == Pane::Detail) ||
            app.view == View::Detail) {
          if (app.episode.cursor > 0) set_grid_cursor(app, app.episode.cursor - 1);
          return;
        }
        app.pane = Pane::List;
        return;
      case U'l':
        if (app.view == View::Discover) { app.discover.nav(1, 0, discover_geo()); return; }
        // P33: inside the focused grid, l/Right steps the episode cursor
        // forward one cell.
        if ((app.view == View::Browse && app.pane == Pane::Detail) ||
            (app.view == View::History && app.pane == Pane::Detail) ||
            app.view == View::Detail) {
          if (!app.episode.episodes.empty() &&
              static_cast<std::size_t>(app.episode.cursor) + 1 < app.episode.episodes.size())
            set_grid_cursor(app, app.episode.cursor + 1);
          return;
        }
        if (((app.view == View::Browse) || (app.view == View::History)) &&
            app.pane == Pane::List && app.win.cols >= kPaneSplitMin) {
          open_detail();
        }
        return;
      case U' ':
        // §9 consistency (user-flagged): Space is ONE thing on every surface —
        // the zoom toggle over the current selection. In the zoom it demotes
        // (DESIGN §7.4); anywhere a selection shows it promotes into the zoom.
        // (Previously the promote needed a focused pane, narrow History
        // drilled, and everything else no-op'd — three behaviors for one key.)
        if (app.view == View::Detail) { leave_page(); return; }
        if ((app.view == View::Browse || app.view == View::History) &&
            app.pane == Pane::Detail) {
          app.detail_origin = app.view;
          app.view = View::Detail;
          return;
        }
        // From a list, wide or narrow: drill straight into the zoom (the
        // narrow-History §5.4a landing, now the rule for every list).
        if ((app.view == View::Browse || app.view == View::History) &&
            app.pane == Pane::List) {
          if (detail::selected_enrichment(app) == nullptr) return;
          app.detail_origin = app.view;
          app.view = View::Detail;
          open_detail();
          return;
        }
        // Discover / Schedule: the same landing as their Enter arms (the zoom
        // over the card / the row).
        if (app.view == View::Discover) {
          if (app.discover.selected_entry() != nullptr) {
            app.detail_origin = View::Discover;
            app.view = View::Detail;
            open_detail();
          }
          return;
        }
        if (app.view == View::Schedule) {
          if (app.schedule.selected() != nullptr) {
            open_detail();
            app.detail_origin = View::Schedule;
            app.view = View::Detail;
          }
          return;
        }
        if (app.view == View::Transfers) open_transfers_show();
        return;
      case U'v':
        // P15: cycle the per-show provider pin (unpinned → each provider →
        // unpinned), arming a pin_flip walk when the new pin isn't serving.
        // Only meaningful in a detail context with the transport wired.
        if (app.episode_session &&
            ((app.view == View::Browse && app.pane == Pane::Detail) ||
             (app.view == View::History && app.pane == Pane::Detail) ||
             app.view == View::Detail)) {
          if (app.prewarm) app.prewarm->cancel();  // a pin-flip owns the budget.
          EpisodeDeps ed = build_episode_deps(app);
          auto fb = app.episode_session->cycle_pin(ed);
          apply_feedback(app, fb);
        }
        return;
      case U'd':
        // The download picker over the focused grid cell. Same detail contexts
        // as Enter's play arm; inert anywhere else ('D' is the Discover tab).
        if ((app.view == View::Browse && app.pane == Pane::Detail) ||
            (app.view == View::History && app.pane == Pane::Detail) ||
            app.view == View::Detail) {
          if (app.episode.fetched && !app.episode.episodes.empty()) {
            open_download_picker();
          }
        }
        return;
      // --- History status/undo/recompute/delete (P16, 05 §3-§4) ------------
      case U'p': on_status_key(ListStatus::Paused); return;
      case U'x':
        // Transfers: stop the job under the cursor, or take a stopped one
        // off the list. History: the Dropped status.
        if (app.view == View::Transfers) {
          const auto item = app.transfers.selected(app.downloads);
          if (!item.has_value() || item->kind != TransfersState::Item::Kind::Job) return;
          const DownloadJob* job = app.downloads.find(item->job);
          if (job == nullptr) return;
          const TransfersAnchor anchor = transfers_anchor(app);
          if (job->active()) {
            cancel_download(app, job->id);
          } else {
            (void)app.downloads.remove(job->id);
          }
          refresh_transfers_view(app, anchor);
          return;
        }
        on_status_key(ListStatus::Dropped);
        return;
      case U'c':
        // P36: in the Detail zoom, `c` toggles the Characters/Recommendations
        // section (the fetch itself is armed by reconcile_char_recs, not
        // here — this key only flips visibility + resets scroll on open).
        // Disjoint from the History-list `c` below: the zoom and the History
        // list are never the same app.view.
        if (app.view == View::Detail) {
          app.char_recs.visible = !app.char_recs.visible;
          app.char_recs.scroll = 0;
          if (app.char_recs.visible) {
            // Re-opening is the MANUAL retry for a terminal `failed`
            // (reconcile_char_recs never refires on its own), and the
            // reopened section starts at its top — cursor re-homes with the
            // scroll (P36 review).
            app.char_recs.failed = false;
            app.char_recs.cursor = 0;
          } else {
            // Hiding always drops focus back to the grid (app.hpp's
            // CharactersRecsState::focused doc) so a later re-open never
            // starts Tab-focused on a section the user hasn't seen yet.
            app.char_recs.focused = false;
          }
          return;
        }
        on_status_key(ListStatus::Completed);
        return;
      case U'w': on_status_key(ListStatus::Watching); return;
      case U'P':
        // History-list: the 5th manual transition (re-plan). In Discover, in
        // Browse and on a show's page (05 §4, app.rs on_plan): add the
        // selected show to the watchlist (Store::add_to_library) + fire the
        // sibling-provider prewarm walk + a toast.
        if (app.view == View::History) {
          on_status_key(ListStatus::Planning);
        } else if (app.view == View::Discover || app.view == View::Browse ||
                   app.view == View::Detail) {
          add_selected_to_library();
        }
        return;
      case U'u': on_undo(); return;
      case U'r':
        // Transfers: a stopped job goes back in line.
        if (app.view == View::Transfers) {
          const auto item = app.transfers.selected(app.downloads);
          const TransfersAnchor anchor = transfers_anchor(app);
          if (item.has_value() && item->kind == TransfersState::Item::Kind::Job &&
              app.downloads.retry(item->job)) {
            pump_downloads(app);
            refresh_transfers_view(app, anchor);
          }
          return;
        }
        on_recompute();
        return;
      case U'X':
        // Transfers: arm the delete of the file under the cursor. A file a
        // play or a transfer still holds is refused.
        if (app.view == View::Transfers) {
          const auto item = app.transfers.selected(app.downloads);
          if (!item.has_value() || item->kind != TransfersState::Item::Kind::File) return;
          const DiskShow& ds = app.transfers.disk[item->show];
          const DiskFile& file = ds.files[item->file];
          const bool playing_it =
              app.play.from_disk ? app.play.disk_file == file.path
                                 : ds.show_id.has_value() && app.play.for_id == *ds.show_id &&
                                       app.play.episode == file.label &&
                                       app.play.translation == file.translation;
          if (app.play.active && playing_it) {
            app.toasts.push(ToastKind::Warning, "can't delete, currently playing",
                            app.tick_count);
            return;
          }
          app.transfers.confirm_delete = file.path;
          return;
        }
        on_arm_delete();
        return;
      case U's':
        // P34: opens the score prompt over the selected row. Pre-fills from
        // the show's current score (÷10, trailing .0 dropped) so re-editing
        // doesn't force retyping an unchanged value; unset starts blank.
        if (app.view == View::History && app.pane == Pane::List) {
          const Show* show = app.history.selected();
          if (show != nullptr) {
            app.bar = BarMode::Score;
            app.score_input.clear();
            if (show->user_score.has_value() && *show->user_score > 0) {
              const double v = static_cast<double>(*show->user_score) / 10.0;
              std::string s = std::to_string(v);
              // Trim trailing zeros then a trailing '.', std::to_string pads
              // to 6 decimals ("7.500000") which parse_user_score would also
              // accept, but the prefill should read like what the user typed.
              while (!s.empty() && s.back() == '0') s.pop_back();
              if (!s.empty() && s.back() == '.') s.pop_back();
              app.score_input = s;
            }
          }
        }
        return;
      default: break;
    }
  }

  if (key.special == KeyEvent::Special::Enter) {
    if (app.view == View::Discover) {
      // Enter → the full-canvas Detail zoom over the selected card (P17). The
      // zoom reuses the whole single-cover detail pane via detail_origin.
      if (app.discover.selected_entry() != nullptr) {
        app.detail_origin = View::Discover;
        app.view = View::Detail;
        open_detail();
      }
      return;
    }
    if (app.view == View::Browse && app.pane == Pane::List) {
      // Wide: into the pane. Narrow (KEYS_AUDIT F2 — deliberately diverges
      // from app.rs's no-op): drill into the zoom exactly like narrow
      // History below — after the Space rework made both narrow lists
      // zoomable, Enter matching was the remaining split. Guarded on a live
      // selection so an empty list can't open a blank zoom.
      if (app.win.cols >= kPaneSplitMin) {
        open_detail();
      } else if (detail::selected_enrichment(app) != nullptr) {
        app.detail_origin = View::Browse;
        app.view = View::Detail;
        open_detail();
      }
      return;
    }
    if (app.view == View::History && app.pane == Pane::List) {
      // Narrow History (DESIGN §5.4a): no pane exists below kPaneSplitMin, so
      // Enter drills straight into the full-screen zoom; at/above the split
      // it moves to the in-pane detail (matches Browse's `l`).
      if (app.win.cols < kPaneSplitMin) {
        app.detail_origin = View::History;
        app.view = View::Detail;
      }
      open_detail();
      return;
    }
    if (app.view == View::Schedule) {
      // Schedule is list-only (no two-pane mode, P37) — Enter always drills
      // straight into the full-screen zoom, matching Discover's Enter above.
      if (app.schedule.selected() != nullptr) {
        open_detail();
        app.detail_origin = View::Schedule;
        app.view = View::Detail;
      }
      return;
    }
    if (app.view == View::Transfers) {
      // A finished file plays; a show row, or an unfinished file, opens the
      // show's page (where d picks the transfer up again); a job opens in
      // the picker's job face.
      const auto item = app.transfers.selected(app.downloads);
      if (!item.has_value()) return;
      switch (item->kind) {
        case TransfersState::Item::Kind::Job:
          if (const DownloadJob* job = app.downloads.find(item->job); job != nullptr) {
            const std::uint64_t token = app.download_picker.token + 1;
            app.download_picker = DownloadPicker{};
            app.download_picker.token = token;
            app.download_picker.open = true;
            app.download_picker.draft = *job;
            app.download_picker.job = job->id;
          }
          return;
        case TransfersState::Item::Kind::Show:
          open_transfers_show();
          return;
        case TransfersState::Item::Kind::File: {
          const DiskShow& ds = app.transfers.disk[item->show];
          const DiskFile& file = ds.files[item->file];
          if (file.partial) {
            open_transfers_show();
          } else {
            play_disk_file(app, ds, file);
          }
          return;
        }
      }
      return;
    }
    if (app.view == View::Detail && char_recs_section_shown(app) && app.char_recs.focused) {
      // Enter on the section (not the grid) opens its focused row instead
      // of playing. Gated on the section actually rendering — a cramped
      // frame must not open a row the user cannot see.
      activate_char_recs_item();
      return;
    }
    if ((app.view == View::Browse && app.pane == Pane::Detail) ||
        (app.view == View::History && app.pane == Pane::Detail) || app.view == View::Detail) {
      if (app.episode.fetched && !app.episode.episodes.empty()) {
        play_focused_episode();
      } else if (app.episode.fetched && app.episode.no_source) {
        app.toasts.push(ToastKind::Warning, "no source has this show \xC2\xB7 v tries one by hand",
                        app.tick_count);
      }
      return;
    }
    return;
  }

  if (key.special == KeyEvent::Special::Tab) {
    // P36 slice 3: while the `c` section is visible, Tab swaps focus between
    // it and the episode grid — the zoom's only sub-focus, so there is no
    // Pane-style enum for it (app.hpp's CharactersRecsState::focused doc).
    // Only while the section actually renders: on a cramped frame Tab must
    // not focus (or strand focus on) an invisible section (P36 review).
    if (app.view == View::Detail) {
      if (char_recs_section_shown(app)) {
        app.char_recs.focused = !app.char_recs.focused;
      } else {
        app.char_recs.focused = false;
      }
    }
    return;
  }

  if (key.special == KeyEvent::Special::Escape) {
    if (app.view == View::Detail) { leave_page(); return; }
    if ((app.view == View::Browse || app.view == View::History) && app.pane == Pane::Detail) {
      app.pane = Pane::List;
      return;
    }
    // Esc = the previous page, once every inner
    // layer (modal/bar/zoom/pane, all handled above) has declined the key.
    // Ride the view's own letter through on_key so persist-on-leave and
    // reload-on-enter fire exactly as if the user had typed it, then drop
    // the step the letter case added: Esc walks back, never forward.
    if (!app.view_trail.empty()) {
      std::vector<View> rest = app.view_trail;
      const View to = rest.back();
      rest.pop_back();
      KeyEvent back;
      switch (to) {
        case View::Browse: back.codepoint = U'B'; break;
        case View::History: back.codepoint = U'H'; break;
        case View::Discover: back.codepoint = U'D'; break;
        case View::Schedule: back.codepoint = U'C'; break;
        case View::Settings: back.codepoint = U'S'; break;
        case View::Transfers: back.codepoint = U'T'; break;
        case View::Detail: return;  // never stored (back_target unwraps it).
      }
      on_key(app, back);
      app.view_trail = std::move(rest);
      return;
    }
    return;  // nothing to go back to: Esc no-op (q handles quit).
  }
}

// ===========================================================================
// on_mouse (P32, §9) — translate a decoded left press into the SAME state
// moves the keyboard makes: hit-test via the draw-side geometry helpers
// (views.hpp detail::), select directly (the cursor-move mirror), and
// synthesize the view's own key through on_key for anything richer (a top-bar
// tab is its view letter; double-click is Enter) so keyboard and mouse can
// never disagree on behavior. A wheel notch is the same aliasing one step
// further: it IS the view's Up/Down arrow (the P32 ledger's deferred wheel
// alias), synthesized through on_key wherever the pointer sits — so it moves
// whatever the arrows move, Settings rows included. A right press is Esc the
// same way, wherever the pointer sits. Motion never reaches here — the
// decoder drops it.
// ===========================================================================

bool dialog_open(const App& app) {
  return app.connect.has_value() || app.discover_filters.visible || app.download_picker.open;
}

// The key a left click at (x, y) presses: the one named by the hint drawn
// there, in the bottom bar or in an open dialog. Quitting and deleting take
// the keyboard, and so does text being typed.
std::optional<KeyEvent> clicked_hint(const App& app, int x, int y) {
  if (app.bar == BarMode::Search) return std::nullopt;
  const bool bottom = y == static_cast<int>(app.win.rows) - 1;
  const bool dialog = dialog_open(app);
  if (!bottom && !dialog) return std::nullopt;
  CellBuffer frame;
  draw(app, frame);
  const std::optional<KeyEvent> k = key_named(hint_key_at(frame, x, y));
  if (!k.has_value() || k->special == KeyEvent::Special::Escape) return k;
  // A dialog takes only its own hints: not the screen's behind it, and not
  // its heading, which may carry a title.
  if (dialog && (frame.at(x, y).bg != theme::elevated || frame.at(x, y).fg == theme::hot)) {
    return std::nullopt;
  }
  if (k->special != KeyEvent::Special::None) return k;
  if (app.bar == BarMode::Score || (app.view == View::Settings && app.settings.editing())) {
    return std::nullopt;
  }
  if (std::u32string_view(U"qXyY").find(k->codepoint) != std::u32string_view::npos) {
    return std::nullopt;
  }
  return k;
}

// One row of the frame, to tell whether a key changed what it says.
std::u32string row_text(const App& app, int y) {
  CellBuffer frame;
  draw(app, frame);
  std::u32string text;
  if (y < 0 || y >= frame.height()) return text;
  for (int x = 0; x < frame.width(); ++x) text.push_back(frame.at(x, y).glyph);
  return text;
}

// A press or a notch while a dialog is open, off its hints.
//
// Filters: a press picks a row, the arrows around its value step it, the
// genre between them goes in or out; the wheel steps the picked row's value.
// Download: a press picks a format, a second one on the same cell takes it;
// the wheel moves. Connect has nothing but its hints.
void on_dialog_mouse(App& app, const MouseEvent& m, bool wheel) {
  const Rect screen{0, 0, static_cast<int>(app.win.cols), static_cast<int>(app.win.rows)};
  const bool up = m.kind == MouseEvent::Kind::WheelUp;
  KeyEvent k;
  if (app.connect.has_value()) return;

  if (app.discover_filters.visible) {
    if (wheel) {
      k.codepoint = up ? U'h' : U'l';
      on_key(app, k);
      return;
    }
    const auto hit = discover_filter_at(view_of(app.discover_filters), screen, m.x, m.y);
    if (!hit.has_value()) return;
    switch (hit->part) {
      case FilterHit::Part::Row: app.discover_filters.row_cursor = hit->row; return;
      case FilterHit::Part::Prev: k.codepoint = U'h'; break;
      case FilterHit::Part::Next: k.codepoint = U'l'; break;
      case FilterHit::Part::Genre: k.codepoint = U' '; break;
    }
    on_key(app, k);
    return;
  }

  const bool dbl = !wheel && app.last_click_tick != 0 &&
                   app.tick_count + 1 - app.last_click_tick <= kDoubleClickTicks &&
                   m.x == app.last_click_x && m.y == app.last_click_y;
  app.last_click_tick = 0;
  if (wheel) {
    k.special = up ? KeyEvent::Special::Up : KeyEvent::Special::Down;
    on_key(app, k);
    return;
  }
  const auto row = detail::offer_row_at(app.download_picker, screen, m.x, m.y);
  if (!row.has_value()) return;
  // Not re-read on the second press: picking a row may scroll the list.
  if (dbl) {
    k.special = KeyEvent::Special::Enter;
    on_key(app, k);
    return;
  }
  app.download_picker.cursor = *row;
  app.last_click_tick = app.tick_count + 1;
  app.last_click_x = m.x;
  app.last_click_y = m.y;
}

void on_mouse(App& app, const MouseEvent& m) {
  const bool wheel = m.kind == MouseEvent::Kind::WheelUp ||
                     m.kind == MouseEvent::Kind::WheelDown;
  // Beyond wheel, only left and right presses act; releases and the middle
  // button are inert.
  const bool right = m.button == MouseEvent::Button::Right;
  if (!wheel && (m.kind != MouseEvent::Kind::Press ||
                 (m.button != MouseEvent::Button::Left && !right))) {
    return;
  }
  app.dirty = true;
  app.last_key_debug = (wheel ? "wheel " : right ? "right-click " : "click ") +
                       std::to_string(m.x) + "," + std::to_string(m.y);
  debug_log("ui mouse: " + app.last_key_debug);

  // Ahead of the gates below: Esc is what every one of them answers to, and
  // the other hints are read off the frame, which shows only what applies.
  if (right) {
    app.last_click_tick = 0;
    KeyEvent k;
    k.special = KeyEvent::Special::Escape;
    on_key(app, k);
    return;
  }
  if (!wheel) {
    const std::optional<KeyEvent> hint = clicked_hint(app, m.x, m.y);
    const bool tail = app.hint_click_tick != 0 &&
                      app.tick_count + 1 - app.hint_click_tick <= kDoubleClickTicks &&
                      m.x == app.last_click_x && m.y == app.last_click_y;
    app.hint_click_tick = 0;
    if (tail && !(hint.has_value() && hint->special == KeyEvent::Special::Escape)) return;
    if (hint.has_value()) {
      app.last_click_tick = 0;
      const std::u32string before = row_text(app, m.y);
      on_key(app, *hint);
      if (row_text(app, m.y) != before) {
        app.hint_click_tick = app.tick_count + 1;
        app.last_click_x = m.x;
        app.last_click_y = m.y;
      }
      return;
    }
  }

  // Gate order mirrors on_key. The dialogs take every press and notch, on
  // their own rows or nowhere; an armed delete-confirm reads a click as the
  // "anything else cancels" arm (DESIGN §6.5); the armed search bar owns
  // input (P32 ledger: mouse inert while `/` is live); the degraded frame
  // (04 §8) renders no content to hit.
  if (dialog_open(app)) {
    on_dialog_mouse(app, m, wheel);
    return;
  }
  if (app.confirm_delete.has_value()) {
    app.confirm_delete = std::nullopt;
    return;
  }
  if (app.transfers.confirm_delete.has_value()) {
    app.transfers.confirm_delete = std::nullopt;
    return;
  }
  if (app.bar == BarMode::Search) return;
  // The score prompt owns focus the same way (P34): a mid-prompt click could
  // silently retarget the commit — Enter re-reads the selected row — so the
  // mouse is inert until the prompt resolves.
  if (app.bar == BarMode::Score) return;
  if (app.win.rows < 4 || app.win.cols < 16) return;

  // Wheel = the view's Up/Down (position-blind, like the keys it aliases):
  // one notch, one arrow, through on_key so wheel and keyboard can never
  // disagree on what a step means. Dispatched before the double-click logic
  // so a notch between two clicks neither disarms nor doubles.
  if (wheel) {
    KeyEvent k;
    k.special = m.kind == MouseEvent::Kind::WheelUp ? KeyEvent::Special::Up
                                                    : KeyEvent::Special::Down;
    on_key(app, k);
    return;
  }

  // Double-click = the view's Enter (P32): a second press on the SAME cell
  // within the window, where the first press already selected the target.
  // last_click_tick stores tick+1 so 0 always means disarmed; it re-arms only
  // on a selectable hit, so a tab or dead-space click never doubles.
  const bool dbl = app.last_click_tick != 0 &&
                   app.tick_count + 1 - app.last_click_tick <= kDoubleClickTicks &&
                   m.x == app.last_click_x && m.y == app.last_click_y;
  app.last_click_tick = 0;  // consumed; re-armed below.
  auto arm_double = [&]() {
    app.last_click_tick = app.tick_count + 1;
    app.last_click_x = m.x;
    app.last_click_y = m.y;
  };
  auto synth_char = [&](char32_t c) {
    KeyEvent k;
    k.codepoint = c;
    on_key(app, k);
  };
  auto synth_enter = [&]() {
    KeyEvent k;
    k.special = KeyEvent::Special::Enter;
    on_key(app, k);
  };

  // Top bar: a tab click IS its view letter (persist-on-leave, the History
  // reload — everything rides the one keyboard path).
  if (m.y == 0) {
    if (const auto v = detail::top_bar_tab_at(m.x, app.win.cols); v.has_value()) {
      switch (*v) {
        case View::Browse: synth_char(U'B'); break;
        case View::History: synth_char(U'H'); break;
        case View::Discover: synth_char(U'D'); break;
        case View::Schedule: synth_char(U'C'); break;
        case View::Transfers: synth_char(U'T'); break;
        case View::Settings: synth_char(U'S'); break;
        case View::Detail: break;  // never in the tab strip.
      }
    }
    return;
  }
  if (m.y >= static_cast<int>(app.win.rows) - 1) return;  // bottom bar: its hints, above.

  if (app.view == View::Settings) {
    if (app.settings.editing()) return;  // the edit buffer owns input.
    if (const auto row = detail::settings_row_at(app, m.x, m.y); row.has_value()) {
      const bool already = app.settings.cursor() == *row;
      app.settings.select(*row);
      if (dbl && already) {
        synth_enter();  // Enter: edit a Text row / fire Connect (05 §13 table).
        return;
      }
      arm_double();
    }
    return;
  }

  if (app.view == View::Discover) {
    if (const auto ax = detail::discover_axis_at(app, m.x, m.y); ax.has_value()) {
      synth_char(static_cast<char32_t>(U'1' + *ax));  // the 1-5 direct binds.
      return;
    }
    if (const auto card = detail::discover_card_at(app, m.x, m.y); card.has_value()) {
      const bool already = app.discover.slot().cursor == *card;
      app.discover.select(
          *card,
          grid_geo(app.win.cols, content_height(app.win.rows), app.cover_caps.cell));
      if (dbl && already) {
        synth_enter();  // Enter: the Detail zoom over the card.
        return;
      }
      arm_double();
    }
    return;
  }

  // Calendar: a click selects the show, a double-click opens its page.
  if (app.view == View::Schedule) {
    if (const auto ord = detail::schedule_ord_at(app, m.x, m.y); ord.has_value()) {
      const bool already = app.schedule.cursor == *ord;
      app.schedule.cursor = *ord;
      if (dbl && already) {
        synth_enter();
        return;
      }
      arm_double();
    }
    return;
  }

  // Transfers: a click selects the job, show or file line; double-click is
  // its Enter.
  if (app.view == View::Transfers) {
    if (const auto item = detail::transfers_item_at(app, m.x, m.y); item.has_value()) {
      const bool already = app.transfers.cursor == *item;
      app.transfers.cursor = *item;
      if (dbl && already) {
        synth_enter();
        return;
      }
      arm_double();
    }
    return;
  }

  // Browse / History list columns: click selects (focus follows the click),
  // double-click is Enter (open the detail pane; drill into the zoom when
  // History is narrow — on_key's own Enter table decides).
  if (app.view == View::Browse) {
    if (const auto row = detail::browse_row_at(app, m.x, m.y); row.has_value()) {
      const bool already = app.list_cursor == *row && app.pane == Pane::List;
      app.list_cursor = *row;
      app.pane = Pane::List;
      browse_scroll_into_view(app);
      maybe_load_more(app);  // a click on the last result prefetches like j.
      if (dbl && already) {
        synth_enter();
        return;
      }
      arm_double();
      return;
    }
  }
  if (app.view == View::History) {
    if (const auto ord = detail::history_ord_at(app, m.x, m.y); ord.has_value()) {
      const bool already = app.history.cursor == *ord && app.pane == Pane::List;
      app.history.cursor = *ord;
      app.pane = Pane::List;
      if (dbl && already) {
        synth_enter();
        return;
      }
      arm_double();
      return;
    }
  }

  // The character page: a click selects a show it lists, a double-click opens
  // that show's page.
  if (app.view == View::Detail && app.character.open) {
    if (const auto item = detail::character_appearance_at(app, m.x, m.y); item.has_value()) {
      const bool already = app.character.selected == item;
      app.character.selected = item;
      if (dbl && already) {
        synth_enter();
        return;
      }
      arm_double();
    }
    return;
  }

  // The zoom's `c` section: a click takes the sub-focus onto that row,
  // a double-click is its Enter (the character's page, or the recommended show).
  if (const auto item = detail::char_recs_item_at(app, m.x, m.y); item.has_value()) {
    const bool already = app.char_recs.focused && app.char_recs.cursor == *item;
    app.char_recs.focused = true;
    app.char_recs.cursor = *item;
    if (dbl && already) {
      synth_enter();
      return;
    }
    arm_double();
    return;
  }

  // The detail surface: an episode-cell click selects it, with focus
  // following into the pane — the grid is only hit-testable when it belongs
  // to the current selection (episode_cell_at's stale-grid gate), so no
  // engage is owed. Double-click plays it (Enter). A click elsewhere in a
  // two-pane column focuses the pane the way `l` does (which fires the
  // engage when needed).
  if (detail::detail_column_contains(app, m.x, m.y)) {
    if (const auto cell = detail::episode_cell_at(app, m.x, m.y); cell.has_value()) {
      const bool focused = app.view == View::Detail || app.pane == Pane::Detail;
      const bool already = focused && app.episode.cursor == static_cast<int>(*cell);
      if (app.view != View::Detail) app.pane = Pane::Detail;
      // Focus follows the click (the P32 rule everywhere): a grid click takes
      // the zoom's sub-focus back from the `c` section, or the double-click's
      // synthesized Enter would promote a recommendation instead of playing
      // the clicked cell (P36 review).
      app.char_recs.focused = false;
      set_grid_cursor(app, static_cast<int>(*cell));
      if (dbl && already) {
        synth_enter();
        return;
      }
      arm_double();
      return;
    }
    if (app.view != View::Detail && app.pane == Pane::List) synth_char(U'l');
    return;
  }
}

}  // namespace

void tick(App& app, const Event& ev) {
  std::visit(
      overloaded{
          [&](const KeyEvent& k) { on_key(app, k); },
          [&](const MouseEvent& m) { on_mouse(app, m); },
          [&](const Resize& r) {
            app.win.cols = r.cols;
            app.win.rows = r.rows;
            app.win.xpixel = r.xpixel;
            app.win.ypixel = r.ypixel;
            // Below the split there is only one column (DESIGN §7.3, app.rs
            // on_resize): a Detail focus would be invisible. The zoom keeps
            // its own full-screen surface.
            if (app.win.cols < kPaneSplitMin && app.view != View::Detail) {
              app.pane = Pane::List;
            }
            // The last_watched landing waits for the first real geometry:
            // only then is pane-vs-zoom decidable (05 §10.6, DESIGN §8.3).
            if (app.resume_pending && app.win.cols > 0) {
              app.resume_pending = false;
              open_resume_landing(app);
            }
            app.dirty = true;
          },
          [&](const Tick&) {
            ++app.tick_count;
            advance_spinner(app);
            app.toasts.tick(app.tick_count);
            // Schedule's countdown clock (P37): re-stamped every Tick (unlike
            // discover_cour's boot-only stamp) so the countdown visibly
            // counts down. Rebuild the grouped view only while it's on
            // screen and only on an actual second boundary — schedule()
            // re-sorts the whole watchlist, wasted work at 10 ticks/sec.
            const std::int64_t fresh_now = now_epoch_secs();
            if (app.view == View::Schedule && fresh_now != app.clock_epoch_secs) {
              app.clock_epoch_secs = fresh_now;
              app.schedule.rebuild(app.clock_epoch_secs);
              app.dirty = true;
            } else {
              app.clock_epoch_secs = fresh_now;
            }
            // History's aired-so-far reading (the +N tag, the bar's aired
            // cells) follows the same stamp; a stamp passing mid-session
            // shows at the next repaint, no per-second redraw owed.
            app.history.now_secs = app.clock_epoch_secs;
            // The connect modal runs its own spinner/paste-hint clock off
            // elapsed ticks (draw_connect is pure, no clock of its own) — every
            // tick must repaint while the session is live, same as the
            // top-level spinner_phase above.
            if (app.connect.has_value()) app.dirty = true;
            // P15: pace the prewarm warm-walk (spawns the next candidate probe
            // once HOP_GAP elapses). Silent — no toast, no spinner.
            if (app.prewarm && app.prewarm->active()) {
              PrewarmDeps pd;
              if (app.deps != nullptr) {
                pd.store = app.deps->store;
                pd.registry = app.deps->registry;
              }
              pd.queue = app.queue;
              pd.translation = Translation::Sub;
              pd.unix_now = now_epoch_secs();
              pd.now_tick = app.tick_count;
              app.prewarm->tick(pd);
            }
            // Search debounce fire point (04 §8: 300ms after the last edited
            // keystroke). Fire only while still in search mode with deps to
            // fetch with; an empty query clears the list without a fetch.
            if (app.search_debounce_deadline != 0 &&
                app.tick_count >= app.search_debounce_deadline) {
              app.search_debounce_deadline = 0;
              if (app.search_query.empty()) {
                app.catalog.clear();
                app.list_cursor = 0;
                app.browse_scroll = 0;
                app.search_answered.clear();
                app.search_has_next = false;
                app.search_page = 1;
              } else if (app.deps != nullptr && app.deps->search &&
                        app.queue != nullptr) {
                app.search_inflight_query = app.search_query;
                spawn_search(*app.queue, app.deps->search, app.search_query,
                             /*page=*/1);
                recompute_loading(app);
              }
              app.dirty = true;
            }
            // Sync action-flush debounce fire point (ROD-291: 3s after the
            // last status/play edit). pull_only=false: this path always
            // pulls then pushes (06 §5.2).
            if (app.sync_flush_deadline != 0 && app.tick_count >= app.sync_flush_deadline) {
              app.sync_flush_deadline = 0;
              flush_sync(app, /*pull_only=*/false);
            }
            // Discover feed pump (P17, the tick_discover analog): while the
            // grid is up, ask the active slot what page it wants (empty →
            // page 1, near-end cursor → prefetch), arm loading, and spawn the
            // feed worker. A spawn failure resets the arm so the spinner never
            // strands. No cover pump this phase (P17a is placeholder-only).
            const bool similar = app.discover.on_similar();
            if (app.view == View::Discover && app.deps != nullptr && app.queue != nullptr &&
                (similar ? static_cast<bool>(app.deps->similar)
                         : static_cast<bool>(app.deps->discover))) {
              const GridGeo geo =
                  grid_geo(app.win.cols, content_height(app.win.rows),
                           app.cover_caps.cell);
              if (const auto page = app.discover.wanted_fetch(geo); page.has_value()) {
                app.discover.arm_loading(app.tick_count);
                if (similar) {
                  spawn_similar_feed(*app.queue, app.deps->similar, *app.discover.similar_seed(),
                                     *page, app.discover.filters(), app.discover.similar_gen());
                } else {
                  spawn_discover_feed(*app.queue, app.deps->discover, app.discover.axis(), *page,
                                      app.discover.filters(), app.discover.filter_gen());
                }
                recompute_loading(app);
                app.dirty = true;
              }
            }
            // Grid cover pump (P17b, §8): window = visible rows + 1 prefetch
            // row, in card order (row-major, matching the desired-set order
            // compose_grid_apc/draw_discover derive independently). Runs even
            // when placeholder mode (no image backend) is harmless — pump()
            // just never gets called there per the plan, so gate on it.
            if (app.view == View::Discover && app.cover_caps.images() &&
                app.deps != nullptr && app.deps->covers != nullptr &&
                app.queue != nullptr) {
              const GridGeo geo =
                  grid_geo(app.win.cols, content_height(app.win.rows),
                           app.cover_caps.cell);
              const AxisSlot& gslot = app.discover.slot();
              const std::size_t window_rows = geo.rows_visible + 1;
              const std::size_t window_end =
                  std::min(gslot.entries.size(),
                          (gslot.scroll_row + window_rows) * geo.cols);
              const std::size_t window_start =
                  std::min(gslot.scroll_row * geo.cols, window_end);
              std::vector<std::string> window;
              for (std::size_t i = window_start; i < window_end; ++i) {
                const Enrichment& e = gslot.entries[i].meta;
                if (e.cover_url.has_value() && !e.cover_url->empty()) {
                  window.push_back(*e.cover_url);
                }
              }
              auto urls = app.cover_pool.pump(
                  window, app.tick_count,
                  static_cast<std::size_t>(app.config.effective_cover_concurrency()),
                  static_cast<std::size_t>(app.grid_covers_inflight));
              app.cover_render_store.retain(app.cover_pool);
              const std::uint32_t cw =
                  app.cover_caps.cell.known() ? app.cover_caps.cell.width : kFallbackCellW;
              const std::uint32_t ch =
                  app.cover_caps.cell.known() ? app.cover_caps.cell.height : kFallbackCellH;
              const std::uint32_t box_w = static_cast<std::uint32_t>(geo.tier.cover_w) * cw;
              const std::uint32_t box_h = static_cast<std::uint32_t>(geo.cover_h) * ch;
              for (std::string& url : urls) {
                ++app.grid_covers_inflight;
                spawn_grid_cover(*app.queue, *app.deps->covers, url, box_w, box_h);
              }
              if (!urls.empty()) app.dirty = true;
            }
          },
          [&](const SearchDone& s) {
            // A result only "finishes" the in-flight worker whose query it
            // carries; a stale result must not mark a fresher worker as done.
            if (s.query == app.search_inflight_query) app.search_inflight_query.clear();
            // Staleness by query-string compare (04 §6 table: search keys on
            // the query, not a generation) — drop a result for an edited-away
            // query rather than repaint over what the user is now typing.
            if (s.query == app.search_query) {
              bool applied = false;
              if (s.page <= 1) {
                app.catalog = s.results;
                app.list_cursor = 0;
                app.browse_scroll = 0;
                app.search_answered = s.query;
                app.search_page = 1;
                app.search_has_next = s.has_next;
                applied = true;
              } else if (app.search_answered == s.query &&
                         s.page == app.search_page + 1) {
                // A later page appends and keeps the cursor (05 §16);
                // out-of-order pages drop.
                app.catalog.insert(app.catalog.end(), s.results.begin(),
                                   s.results.end());
                app.search_page = s.page;
                app.search_has_next = s.has_next;
                applied = true;
              }
              if (applied) {
                // Applied rows upsert catalog_cache best-effort (04 §10,
                // browse.rs on_done): the null-never-wipes merge and
                // detail-open-without-refetch ride this write.
                if (app.deps != nullptr && app.deps->store != nullptr) {
                  const std::int64_t now = now_epoch_secs();
                  for (const CatalogRow& row : s.results) {
                    const std::int64_t ttl = enrichment_ttl_secs(
                        row.meta.status.has_value()
                            ? std::optional<std::string_view>(*row.meta.status)
                            : std::nullopt);
                    (void)app.deps->store->upsert_catalog_cache(row.meta, now,
                                                                now + ttl);
                  }
                }
                // An applied answer is the AniList recovery signal (05 §14).
                app.toasts.clear_topic(kAnilistTopic);
              }
            }
            recompute_loading(app);
            app.dirty = true;
          },
          [&](const SearchError& e) {
            if (e.query == app.search_inflight_query) app.search_inflight_query.clear();
            if (e.query == app.search_query) {
              // Persistent under the AniList topic (05 §14, app.rs
              // on_search_failed): the singleton survives whispers and only
              // an applied answer (search or enrich) clears it.
              app.toasts.push_persistent(ToastKind::Error, std::string(kAnilistTopic),
                                         catalog_cause(e.cause), app.tick_count);
            }
            recompute_loading(app);
            app.dirty = true;
          },
          [&](const DiscoverFeedDone& d) {
            // File the page into its axis slot (out-of-order pages self-discard
            // in on_feed) + best-effort catalog_cache upsert. The store is
            // nullable (demo / no-persist) — the feed still renders.
            Store* store = app.deps != nullptr ? app.deps->store : nullptr;
            if (d.similar_to.has_value()) {
              app.discover.on_similar_feed(d.page, d.rows, d.has_next, store, now_epoch_secs(),
                                           d.gen);
            } else {
              app.discover.on_feed(d.axis, d.page, d.rows, d.has_next, store, now_epoch_secs(),
                                   d.gen);
            }
            recompute_loading(app);
            app.dirty = true;
          },
          [&](const DiscoverFeedError& d) {
            // Sticky failed state (discover.rs on_feed_error): cleared only by
            // an axis-key retry, never an auto-refetch (that would storm the
            // API). Silent — the grid's empty-state renders the error copy.
            if (d.similar_to.has_value()) {
              app.discover.on_similar_error(d.cause, d.gen);
            } else {
              app.discover.on_feed_error(d.axis, d.cause, d.gen);
            }
            recompute_loading(app);
            app.dirty = true;
          },
          [&](const GridCoverDone& g) {
            // Adopt by url (04 §4.4): a result for a scrolled-away or even
            // evicted url is still adopted, recreating its slot. install()
            // assigns/reuses the id; compose_grid_apc picks it up next paint.
            if (app.grid_covers_inflight > 0) --app.grid_covers_inflight;
            app.cover_render_store.install(g.url, g.pixels);
            app.cover_pool.adopt(g.url);
            debug_log("ui GridCoverDone: adopted url=" + g.url);
            app.dirty = true;
          },
          [&](const GridCoverError& g) {
            if (app.grid_covers_inflight > 0) --app.grid_covers_inflight;
            app.cover_pool.note_failure(g.url, app.tick_count);
            debug_log("ui GridCoverError: cooldown url=" + g.url);
            app.dirty = true;
          },
          [&](const EpisodesDone& e) {
            // P15: the transport owns the walk (staleness, store writes, walk
            // advance). It mirrors its grid into App.episode afterward.
            if (app.episode_session) {
              EpisodeDeps ed = build_episode_deps(app);
              auto fb = app.episode_session->on_episodes_done(e, ed);
              apply_feedback(app, fb);
              ride_episode_feedback(app, e.for_id, fb);
              return;
            }
            // Degraded P7 path (no session): mirror the first-hit result.
            if (app.episode_gen.is_current(e.gen) && e.for_id == app.episode.for_id) {
              app.episode.loading = false;
              app.episode.fetched = true;
              app.episode.episodes = e.episodes;
              app.episode.provider_id = e.provider_id;
              app.episode.no_source = e.episodes.empty();
              app.episode.cursor = 0;
              if (app.deps != nullptr && app.deps->store != nullptr) {
                for (const CatalogRow& r : app.catalog) {
                  if (r.meta.anilist_id != e.for_id) continue;
                  const Enrichment& m = r.meta;
                  (void)app.deps->store->ensure_show(
                      m.anilist_id, m.title_romaji, m.mal_id, m.total_episodes,
                      m.status.has_value()
                          ? std::optional<std::string_view>(*m.status)
                          : std::nullopt);
                  break;
                }
                refresh_watched_marks(app);
              }
            }
            recompute_loading(app);
            app.dirty = true;
          },
          [&](const EpisodesError& e) {
            if (app.episode_session) {
              EpisodeDeps ed = build_episode_deps(app);
              auto fb = app.episode_session->on_episodes_error(e, ed);
              apply_feedback(app, fb);
              ride_episode_feedback(app, e.for_id, fb);
              return;
            }
            if (app.episode_gen.is_current(e.gen) && e.for_id == app.episode.for_id) {
              app.episode.loading = false;
              app.episode.fetched = true;
              app.episode.no_source = true;
              const std::string_view provider =
                  (app.deps != nullptr && app.deps->registry != nullptr &&
                  app.deps->registry->primary() != nullptr)
                      ? app.deps->registry->primary()->display_name()
                      : std::string_view{"provider"};
              const auto [kind, copy] = detail::provider_error_toast(e.cause, provider);
              app.toasts.push(kind, copy, app.tick_count);
            }
            recompute_loading(app);
            app.dirty = true;
          },
          [&](const ProviderSearchDone& e) {
            // Tier-C search hits → score → fetch (or advance the walk on miss).
            // Only the transport produces these; with no session, drop.
            if (app.episode_session) {
              EpisodeDeps ed = build_episode_deps(app);
              auto fb = app.episode_session->on_search_done(e, ed);
              apply_feedback(app, fb);
              ride_episode_feedback(app, e.for_id, fb);
            }
            app.dirty = true;
          },
          [&](const ProviderSearchError& e) {
            if (app.episode_session) {
              EpisodeDeps ed = build_episode_deps(app);
              auto fb = app.episode_session->on_search_error(e, ed);
              apply_feedback(app, fb);
              ride_episode_feedback(app, e.for_id, fb);
            }
            app.dirty = true;
          },
          [&](const PrewarmResult& r) {
            // A background sibling-warm probe landed (05 §10.4). Mint into the
            // store; if a row changed and it's the open show, refresh the rail.
            if (app.prewarm) {
              PrewarmDeps pd;
              if (app.deps != nullptr) {
                pd.store = app.deps->store;
                pd.registry = app.deps->registry;
              }
              pd.queue = app.queue;
              pd.translation = Translation::Sub;
              pd.unix_now = now_epoch_secs();
              pd.now_tick = app.tick_count;
              const bool changed = app.prewarm->on_result(r, pd);
              if (changed && app.episode_session) {
                EpisodeDeps ed = build_episode_deps(app);
                app.episode_session->on_availability_write(r.anilist_id, ed);
                mirror_session_to_episode(app);
              }
            }
            app.dirty = true;
          },
          [&](const CoverDone& c) {
            // Staleness (04 §6): drop a result whose generation was superseded
            // (a newer selection bumped cover_gen) — CoverState::on_done also
            // guards by for_id, so a late result for a browsed-away show leaves
            // state untouched and the pixels are dropped.
            const bool fresh =
                app.cover_gen.is_current(c.gen) && app.cover.on_done(c.for_id);
            debug_log("ui CoverDone: fresh=" + std::to_string(fresh));
            if (fresh) {
              app.cover_render.pixels = c.pixels;
              app.cover_render.for_id = c.for_id;
              app.cover_render.have_pixels = true;
            }
            // else: stale/wrong-id — the decoded pixels fall out of scope here.
            app.dirty = true;
          },
          [&](const CoverError& c) {
            // Records the id+url cooldown inside CoverState (10s per id+url);
            // a stale generation or wrong id is dropped untouched. The failed
            // fetch is silent (a placeholder box renders — no user toast, A4).
            debug_log("ui CoverError: gen_fresh=" +
                      std::to_string(app.cover_gen.is_current(c.gen)));
            if (app.cover_gen.is_current(c.gen)) {
              app.cover.on_error(c.for_id, app.tick_count);
            }
            app.dirty = true;
          },
          [&](const PositionUpdate& p) {
            // Match against the app-global PlayState (04 §7.7), not the open
            // grid — the user may have browsed to another show while mpv is
            // still up; positions keep landing on the play they belong to.
            if (app.play.active && p.for_id == app.play.for_id &&
                p.episode == app.play.episode) {
              app.play.position = p.position;
              app.play.duration = p.duration;
              // Checkpoint every 30s of playback (04 §7.7), UI-thread (A7). Only
              // a meaningful position persists (finite > 0, A6) — otherwise a
              // pre-roll 0 would overwrite a good resume point. save_progress is
              // the plain partial write: no play_count/ratchet (that is the
              // final record_finish). The store rejects non-finite loud, so
              // gate here rather than hand it a NaN.
              if (app.deps != nullptr && app.deps->store != nullptr && app.play.for_id != 0 &&
                  std::isfinite(p.position) && p.position > 0.0 &&
                  (app.tick_count - app.play.last_checkpoint_tick) >= kCheckpointTicks) {
                app.play.last_checkpoint_tick = app.tick_count;
                // Stamp the SERVING provider (P15), not primary() — the resume/
                // History row's owning provider must match the grid the play
                // came from (03 §3.2), so P16's open-on-owner opens the right one.
                const std::string_view provider = play_provider_name(app);
                (void)app.deps->store->save_progress(
                    app.play.for_id, app.play.translation, app.play.episode,
                    p.position, p.duration,
                    provider.empty() ? std::nullopt
                                     : std::optional<std::string_view>(provider),
                    now_epoch_secs());
              }
              // P15: mpv is up (a real position landed) — fire the sibling-warm
              // walk (05 §10.4). Deliberately here, not at play-fire, to keep the
              // warm off the CDN during play's own resolve. The prewarm gates and
              // 30s spacing make repeat positions a silent no-op.
              if (app.prewarm && app.episode_session &&
                  app.episode_session->has_for_id() &&
                  app.episode_session->for_id() == p.for_id &&
                  std::isfinite(p.position) && p.position > 0.0) {
                if (const Enrichment* meta = [&]() -> const Enrichment* {
                      for (const CatalogRow& r : app.catalog) {
                        if (r.meta.anilist_id == p.for_id) return &r.meta;
                      }
                      return nullptr;
                    }()) {
                  PrewarmGates gates;
                  gates.play_resolving = app.episode_session->loading();
                  gates.fallback_active = false;  // no live walk once playing.
                  PrewarmDeps pd;
                  if (app.deps != nullptr) {
                    pd.store = app.deps->store;
                    pd.registry = app.deps->registry;
                  }
                  pd.queue = app.queue;
                  pd.translation = Translation::Sub;
                  pd.unix_now = now_epoch_secs();
                  pd.now_tick = app.tick_count;
                  app.prewarm->fire(*meta, gates, pd);
                }
              }
            }
            app.dirty = true;
          },
          [&](const PlayDone& p) {
            debug_log("ui PlayDone: pos=" + std::to_string(p.final_position) +
                      " match=" +
                      std::to_string(app.play.active && p.for_id == app.play.for_id &&
                                     p.episode == app.play.episode));
            if (app.play.active && p.for_id == app.play.for_id &&
                p.episode == app.play.episode) {
              app.play.active = false;
              // A clean finish retires any armed walk continuation (03 §6.4,
              // playback.rs on_finished's None-failure arm).
              app.play_continuation.reset();
              // Persist the finish (02 §4b): record_finish saves the resume row
              // AND — once the play counts, i.e. at least half the episode —
              // ratchets progress / marks fully_watched / stamps the engagement
              // atomically, deriving the 0.50/0.80/0.95 thresholds internally
              // from position/duration (the single authority). Gate on a
              // meaningful position (finite > 0, A6) so a failed-before-
              // playback finish writes nothing. The duration comes from the
              // last PositionUpdate we saw (PlayDone carries only the
              // position). UI-thread (A7).
              if (app.deps != nullptr && app.deps->store != nullptr &&
                  std::isfinite(p.final_position) && p.final_position > 0.0 &&
                  app.play.episode_index != 0) {
                // The serving provider (P15), not primary() — see save_progress.
                const std::string_view provider = play_provider_name(app);
                const auto counted = app.deps->store->record_finish(
                    p.for_id, app.play.translation, p.episode,
                    app.play.episode_index, p.final_position, app.play.duration,
                    provider.empty() ? std::nullopt
                                     : std::optional<std::string_view>(provider),
                    now_epoch_secs());
                // The grid's watched marks may have moved; repaint them if the
                // finished show is still the one open.
                if (app.episode.for_id == p.for_id) refresh_watched_marks(app);
                // P15: let the transport re-derive watched/resume and advance
                // the cursor past a completed cell (on_play_recorded). Then
                // mirror the (possibly moved) cursor back into App.episode.
                if (app.episode_session) {
                  const bool completed = natural_end(p.final_position, app.play.duration);
                  EpisodeDeps ed = build_episode_deps(app);
                  app.episode_session->on_play_recorded(
                      p.for_id, app.play.episode_index, completed, ed);
                  if (app.episode_session->has_for_id() &&
                      app.episode_session->for_id() == p.for_id) {
                    app.episode.cursor = app.episode_session->cursor();
                  }
                }
                // A play under the count tier changed no library row: nothing
                // for the trackers to hear, so no flush is owed, and nothing
                // for History or a Discover card to show.
                if (counted.has_value() && *counted) {
                  load_history(app);
                  arm_sync(app);
                }
              }
              // Toast (05 §14): natural end (>= 0.80) counts as a full watch;
              // "all caught up" only when the finished ep is the grid's last and
              // that show is still open (the grid is otherwise untrustworthy).
              const bool same_show_open =
                  app.episode.fetched && app.episode.for_id == p.for_id;
              const bool finale = same_show_open &&
                                  !app.episode.episodes.empty() &&
                                  app.episode.episodes.back() == p.episode;
              const bool completed = natural_end(p.final_position, app.play.duration);
              if (completed) {
                app.toasts.push(ToastKind::Success,
                                finale ? "all caught up" : "episode done",
                                app.tick_count);
              }
            }
            app.dirty = true;
          },
          [&](const PlayErrorEvent& e) {
            debug_log("ui PlayError: kind=" +
                      std::to_string(static_cast<int>(e.cause.kind)));
            if (app.play.active && e.for_id == app.play.for_id &&
                e.episode == app.play.episode) {
              app.play.active = false;
              const std::string_view provider =
                  (app.deps != nullptr && app.deps->registry != nullptr &&
                  app.deps->registry->primary() != nullptr)
                      ? app.deps->registry->primary()->display_name()
                      : std::string_view{"provider"};
              const auto [kind, copy] = detail::play_error_toast(e.cause, provider);
              app.toasts.push(kind, copy, app.tick_count);
              // Play-fallback hop (03 §6.4, playback.rs hop_eligible +
              // app.rs on_play_hop): a source-side failure (resolve fail /
              // stream never opened past the retry budget) asks the episode
              // session to fail over past every provider this continuation
              // already burned, then relaunches when a sibling grid lands.
              // Player-side failures (mpv missing/crashed) stop it: no
              // sibling fixes a broken player.
              const bool hop_eligible = player::is_source_failure(e.cause.kind);
              if (hop_eligible && app.episode_session &&
                  app.episode_session->has_for_id() &&
                  app.episode_session->for_id() == e.for_id &&
                  !app.play.provider.empty()) {
                // Grow (or start) the continuation with the failed provider.
                if (!app.play_continuation.has_value() ||
                    app.play_continuation->for_id != e.for_id) {
                  App::PlayContinuation c;
                  c.for_id = e.for_id;
                  c.label = app.play.episode;
                  c.ordinal = app.play.episode_index;
                  c.translation = app.play.translation;
                  c.mal_id = app.play.mal_id;
                  c.title_romaji = app.play.title_romaji;
                  app.play_continuation = std::move(c);
                }
                auto& tried = app.play_continuation->tried;
                if (std::find(tried.begin(), tried.end(), app.play.provider) ==
                    tried.end()) {
                  tried.push_back(app.play.provider);
                }
                // The session must still serve the provider that failed (the
                // user may have re-routed mid-play) — else nothing to rescue.
                if (app.episode_session->serving().has_value() &&
                    *app.episode_session->serving() == app.play.provider) {
                  EpisodeDeps ed = build_episode_deps(app);
                  auto fb = app.episode_session->play_fail_over(
                      tried, app.play_continuation->label,
                      app.play_continuation->ordinal, ed);
                  apply_feedback(app, fb);
                  // A cache-hit hop lands synchronously with no episode event
                  // to ride: give the continuation its consume chance now.
                  maybe_continue_play(app);
                } else {
                  app.play_continuation.reset();
                }
              } else {
                app.play_continuation.reset();
              }
            }
            app.dirty = true;
          },
          [&](const PlayRetry& r) {
            std::string copy = "stream didn't open · retrying ";
            copy += std::to_string(r.attempt);
            copy += "/";
            copy += std::to_string(r.max);
            app.toasts.push(ToastKind::Warning, copy, app.tick_count);
            app.dirty = true;
          },
          [&](const ConnectDone& d) {
            on_connect_result(app, d);
            app.dirty = true;
          },
          [&](const MalConnectDone& d) {
            on_mal_connect_result(app, d);
            app.dirty = true;
          },
          [&](const SyncFlushed& s) {
            on_sync_flushed(app, s);
            app.dirty = true;
          },
          [&](const EnrichmentRefreshed& e) { on_enrichment_refreshed(app, e); },
          [&](const EnrichmentNull& e) { on_enrichment_null(app, e); },
          [&](const EnrichmentFailed&) { on_enrichment_failed(app); },
          [&](const EnrichmentHealMissed&) { on_enrichment_heal_missed(app); },
          [&](const CharacterDone& e) { on_character_done(app, e); },
          [&](const CharacterNull& e) { on_character_null(app, e); },
          [&](const CharacterFailed& e) { on_character_failed(app, e); },
          [&](const CharactersRecsDone& e) { on_char_recs_done(app, e); },
          [&](const CharactersRecsNull& e) { on_char_recs_null(app, e); },
          [&](const CharactersRecsFailed& e) { on_char_recs_failed(app, e); },
          [&](const GenreCollectionDone& e) { on_genre_collection_done(app, e); },
          [&](const GenreCollectionFailed&) { on_genre_collection_failed(app); },
          [&](const UpdateAvailable& u) {
            on_update_available(app, u);
            app.dirty = true;
          },
          // --- Downloads --------------------------------------------------------
          [&](const DownloadOfferDone& d) {
            DownloadPicker& picker = app.download_picker;
            if (!picker.open || picker.job.has_value() || d.token != picker.token) return;
            picker.loading = false;
            picker.failed.clear();
            picker.offer = d.offer;
            // The row the download quality setting lands on starts selected.
            picker.cursor = download::offer_row_for(picker.offer, Rung(picker.draft.quality));
            app.dirty = true;
          },
          [&](const DownloadOfferFailed& f) {
            DownloadPicker& picker = app.download_picker;
            if (!picker.open || picker.job.has_value() || f.token != picker.token) return;
            picker.loading = false;
            picker.failed = f.detail.empty() ? std::string("couldn't reach the stream")
                                             : "couldn't reach the stream \xC2\xB7 " + f.detail;
            app.dirty = true;
          },
          [&](const DownloadStarted& d) {
            app.downloads.on_started(d.job, d.dest, d.height, d.estimate);
            app.dirty = true;
          },
          [&](const DownloadProgress& p) {
            app.downloads.on_progress(p.job, p.bytes, p.total);
            app.dirty = true;
          },
          [&](const DownloadDone& d) {
            const DownloadJob* job = app.downloads.find(d.job);
            if (job == nullptr || !job->in_flight()) return;
            const std::string name = download_name(*job);
            const TransfersAnchor anchor = transfers_anchor(app);
            app.downloads.on_done(d.job, d.bytes);
            // The finished file is the record now; the job leaves the list.
            (void)app.downloads.remove(d.job);
            if (app.download_picker.open && app.download_picker.job == d.job) {
              app.download_picker.open = false;
            }
            if (d.subtitles_missed) {
              app.toasts.push(ToastKind::Warning,
                              "downloaded " + name + " \xC2\xB7 subtitles not saved",
                              app.tick_count);
            } else {
              app.toasts.push(ToastKind::Success, "downloaded " + name, app.tick_count);
            }
            pump_downloads(app);
            refresh_transfers_view(app, anchor);
          },
          [&](const DownloadFailed& f) {
            const DownloadJob* job = app.downloads.find(f.job);
            if (job == nullptr || !job->in_flight()) return;
            const std::string name = download_name(*job);
            // The toast matrix over the closed outcome set (A2: exhaustive, a
            // new kind forces a copy decision here); `reason` is the same
            // answer in the few words the job's row has room for.
            std::string reason;
            switch (f.outcome) {
              case DownloadOutcome::Fetch:
                reason = f.detail;
                app.toasts.push(ToastKind::Error, "download failed \xC2\xB7 " + f.detail,
                                app.tick_count);
                break;
              case DownloadOutcome::Io:
                reason = "disk error";
                app.toasts.push(ToastKind::Error, "download failed \xC2\xB7 disk error",
                                app.tick_count);
                break;
              case DownloadOutcome::Cancelled:
                app.toasts.push(ToastKind::Info, "cancelled " + name, app.tick_count);
                break;
              case DownloadOutcome::UnsafeUrl:
                reason = "unsafe url";
                app.toasts.push(ToastKind::Error, "download blocked \xC2\xB7 unsafe url",
                                app.tick_count);
                break;
              case DownloadOutcome::UnsafeArg:
                reason = "unsafe stream field";
                app.toasts.push(ToastKind::Error,
                                "download blocked \xC2\xB7 unsafe stream field",
                                app.tick_count);
                break;
              case DownloadOutcome::FfmpegNotFound:
                reason = "ffmpeg not found";
                app.toasts.push(ToastKind::Warning,
                                "install ffmpeg to download this stream",
                                app.tick_count);
                break;
              case DownloadOutcome::Ffmpeg:
                reason = "ffmpeg " + f.detail;
                app.toasts.push(ToastKind::Error,
                                "download failed \xC2\xB7 ffmpeg " + f.detail,
                                app.tick_count);
                break;
            }
            const TransfersAnchor anchor = transfers_anchor(app);
            app.downloads.on_failed(f.job, f.outcome == DownloadOutcome::Cancelled,
                                    std::move(reason));
            pump_downloads(app);
            refresh_transfers_view(app, anchor);
          },
      },
      ev);

  // After every event, reconcile the detail cover against the (possibly new)
  // selection (05 §12). One place, so no keybind/handler has to remember to do
  // it — a selection move, a results landing, a view switch, or a cooldown
  // expiry (via Tick) all route through here. The decision is pure and spawns
  // at most one worker; UpToDate/None are the steady-state no-ops.
  // Pages opened from a show's page go with the zoom, whichever way it closed.
  if (app.view != View::Detail) app.pages.clear();
  // The character page first: closing it hands the poster slot back to the
  // show, which the cover reconcile below must see. Likewise the cover-art
  // setting, which decides whether that reconcile fetches at all.
  reconcile_character(app);
  reconcile_cover_art(app);
  reconcile_cover(app);
  // Same one-place discipline for refresh-on-view enrichment (P21, 04 §10):
  // spends the network only on a stale/missing show, single-flighted, and
  // independent of covers.
  reconcile_enrich(app);
  // Same one-place discipline for the detail zoom's `c` section (P36): a
  // no-op unless the section is toggled visible.
  reconcile_char_recs(app);
}

namespace detail {

// Poll `done` at a 20ms granularity until it flips true or `timeout` elapses.
// Returns whether it finished (false = the deadline hit first). Extracted so
// the quit-under-load contract (04 §11: "a hung endpoint cannot wedge quit")
// is directly unit-testable without driving the whole terminal lifecycle.
bool bounded_wait(std::atomic<bool>& done, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done.load(std::memory_order_acquire)) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return true;
}

}  // namespace detail

// ===========================================================================
// run() — the event loop. Terminal + stdin reader thread + queue tick.
// ===========================================================================

namespace {

// Reader thread: blocking read(0), decode to key/mouse events, post them.
// Handles the Esc-vs-CSI timeout by waiting with a short deadline when an Esc
// is held. `stop` is atomic: the UI thread writes it at quit while this thread
// reads it (a plain bool would be a data race, even if a benign-looking one).
void reader_loop(EventQueue& q, const std::atomic<bool>& stop) {
  InputDecoder dec;
  char buf[512];
  std::vector<Event> evs;
  while (!stop) {
    // If an Esc is pending, wait with a 40ms deadline so a lone Esc resolves;
    // otherwise a 200ms bounded wait so `stop` is noticed. wait_readable is the
    // poll/select platform seam (select on macOS, poll elsewhere — §3).
    const int timeout = dec.esc_pending() ? 40 : 200;
    const int pr = wait_readable(STDIN_FILENO, timeout);
    if (stop) break;
    if (pr < 0) {
      if (errno == EINTR) continue;
      debug_log("reader: wait_readable failed errno=" + std::to_string(errno));
      break;
    }
    if (pr == 0) {
      // Timeout: resolve a pending lone Esc.
      evs.clear();
      if (dec.flush_pending(evs)) {
        for (auto& e : evs) {
          if (!q.try_post(std::move(e))) break;
        }
      }
      continue;
    }
    const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      break;  // EOF / error on stdin.
    }
    evs.clear();
    dec.feed(std::string_view(buf, static_cast<std::size_t>(n)), evs);
    for (auto& e : evs) {
      if (!q.try_post(std::move(e))) break;  // queue full/shutdown: drop (A1).
    }
  }
}

}  // namespace

int run(bool demo_mode, const AppDeps* deps, const Config* config, std::string config_file,
        std::string auth_file, std::string db_file, std::string current_version) {
  Terminal term;
  if (!term.ok()) {
    // Not a tty: nothing to drive. main() picks a headless path.
    return 1;
  }

  App app;
  app.win = query_winsize();
  if (app.win.cols == 0) app.win = WinSize{80, 24, 0, 0};  // sane default.
  // Stamp the broadcast cour once for the Discover NEW-badge test (draw() is
  // pure and has no clock; the cour changes at most once per season, P17).
  app.discover_cour = current_cour(now_epoch_secs());
  // Schedule's clock stamp (P37): unlike discover_cour, re-stamped every Tick
  // too (the countdown column visibly counts down) — see tick()'s Tick arm.
  app.clock_epoch_secs = now_epoch_secs();
  app.schedule.offset_at = local_utc_offset;

  // P18: config lands before anything reads it (landing-view decision below,
  // the title chain, resume offset, ...). null (demo_mode / most tests) keeps
  // Config{} defaults.
  if (config != nullptr) app.config = *config;
  app.cover_caps.enabled = app.config.cover_art;
  app.config_file = std::move(config_file);
  // The Settings "version" row shows the build's own version (the same
  // string the update check compares against); blank when none was given
  // (demo mode / tests).
  app.settings_version = current_version.empty() ? std::string{} : "v" + current_version;

  // P19: total load (auth.hpp) — missing/corrupt/no path all yield the
  // signed-out default, same "never wedges startup" contract as config.
  app.auth_file = std::move(auth_file);
  if (!app.auth_file.empty()) app.auth = Auth::load(app.auth_file);
  app.settings_account = account_display(app.auth);
  app.settings_mal_account = account_display_mal(app.auth, now_epoch_secs());
  app.db_file = std::move(db_file);

  if (demo_mode) {
    app.demo = true;
    app.any_loading = true;  // keep the spinner animating (no live worker yet).
    app.toasts.push(ToastKind::Info, "drive-tui demo — press q to quit",
                    app.tick_count);
  }

  // Cover-support probe (P8, A4). ONCE, after the alternate screen is entered
  // (Terminal ctor) and BEFORE the reader thread exists — it reads stdio
  // directly. Skipped in demo_mode (drive-tui ships no covers) and when there
  // is no cover pipeline (a FixtureProvider test). A terminal speaking neither
  // protocol — or a mute one — yields {backend=None, cell={0,0}} → placeholder
  // mode, nothing image-shaped ever emitted.
  //
  // Config::image_protocol steers it: `none` sends no probe at all (and so
  // learns no geometry either — the layout takes its fixed sizes), a named
  // protocol overrides the verdict but still probes for the geometry.
  const ImageProtocol want_protocol = parse_image_protocol(app.config.image_protocol);
  if (!demo_mode && deps != nullptr && deps->covers != nullptr &&
      want_protocol != ImageProtocol::Off) {
    const CoverProbe probe = probe_cover_support(app.win.cols, app.win.rows);
    app.cover_caps.backend = backend_for(want_protocol, probe);
    app.cover_caps.cell = probe.cell;
    debug_log("probe: image_protocol=" + app.config.image_protocol +
              " kitty=" + std::to_string(probe.kitty) +
              " iterm=" + std::to_string(probe.iterm) +
              " iterm2=" + std::to_string(probe.iterm2) +
              " sixel=" + std::to_string(probe.sixel) + " cell=" +
              std::to_string(probe.cell.width) + "x" +
              std::to_string(probe.cell.height) + " win=" +
              std::to_string(app.win.cols) + "x" + std::to_string(app.win.rows) +
              " px=" + std::to_string(app.win.xpixel) + "x" +
              std::to_string(app.win.ypixel));
  }

  // Mouse reporting (P32) goes on only after the probe above — the probe
  // reads stdin raw, and a click mid-probe must not interleave report bytes
  // into its answer. Every restore path writes the matching disable.
  term.enable_mouse();

  EventQueue queue;
  app.queue = &queue;
  app.deps = deps;
  if (deps != nullptr) app.settings_covers_dir = deps->covers_dir_display;
  // Before the launch refresh's worker opens its own connection: a show held
  // under two ids becomes one row, so the pull meets the library settled.
  (void)fold_twins(app);
  // Launch pull-refresh (04 §3, 06 §5.2): pull only, so first contact never
  // blind-pushes a session-old snapshot over whatever changed on AniList
  // since the last run.
  flush_sync(app, /*pull_only=*/true);
  // Boot-time update check (P28, 06 §6.1): gated on the config switch, a real
  // http client, a cache dir to persist the TTL into, and a known running
  // version to compare against. Any missing piece (demo_mode, a store-less
  // test, no cache dir resolved) silently skips it — same degrade shape as the
  // sync/prewarm gates just above and below.
  if (app.config.check_for_updates && deps != nullptr && deps->http != nullptr &&
      !deps->update_cache_dir.empty() && !current_version.empty()) {
    spawn_update_check(queue, *deps->http, deps->update_cache_dir, current_version,
                       now_epoch_secs());
  }
  // P15: wire the resolve walk transport + prewarm when a store is present
  // (they persist bindings/absences/routes/pins). Absent them, the app degrades
  // to the P7 first-hit resolve (demo mode / store-less tests keep working).
  if (deps != nullptr && deps->store != nullptr && deps->registry != nullptr) {
    app.episode_session = std::make_unique<EpisodeSession>();
    app.prewarm = std::make_unique<PrewarmState>();
  }
  // P37 slice 3: boot-time notice check, using next_airing_* as of process
  // start (the pull-refresh above completes asynchronously and re-checks
  // again itself, via on_sync_flushed, once fresher data lands).
  check_schedule_notices(app);

  // P18 landing (DESIGN §8.3): "last_watched" lands on History with the
  // most-recently-watched row selected, when one exists; "history" lands on
  // History empty-cursor; anything else (incl. "browse", the default view)
  // is a no-op. A synchronous local read, same as History's own `H` handler
  // — never touches the network. An explicit History landing holds even with
  // an empty watchlist (app.rs landing_view; P30 audit closed the !empty gate
  // narrowing). The last_watched auto-open (05 §10.6) arms here and fires on
  // the first real geometry — only then is pane-vs-zoom decidable. History
  // loads whatever the landing: the Discover cards and the `P` key read the
  // list state from it.
  load_history(app);
  if (app.config.landing == "last_watched" || app.config.landing == "history") {
    app.view = View::History;
    app.pane = Pane::List;
    if (app.config.landing == "last_watched") {
      if (const auto aid = app.history.first_played(); aid.has_value()) {
        const int visible = content_height(app.win.rows);
        app.history.select_aid(*aid, visible);
        app.resume_pending = true;
      }
    }
  }

  std::atomic<bool> reader_stop{false};
  std::thread reader(reader_loop, std::ref(queue), std::cref(reader_stop));

  CellBuffer front(app.win.cols, app.win.rows);  // what's on screen (prev).
  CellBuffer back;                               // drawn each frame.
  std::string out, pre_diff, post_diff, grid_pre_diff, grid_post_diff;
  // The detail-cover placement the terminal currently holds (id 0 = none).
  // run() owns this — draw() is pure and cannot know the terminal's placement
  // history. Carrying show+rect (not just the id) lets compose_cover_apc skip
  // the steady state instead of re-transmitting every frame.
  detail::PlacedCover placed_cover;
  // P17b: the grid cover placements the terminal currently holds (url ->
  // {id, rect}), run()-owned for the same reason (draw() is pure).
  std::map<std::string, detail::Placed> placed_grid_covers;

  // Set when a SIGWINCH landed; consumed by the next paint. A resize breaks
  // the placement model's premise (the terminal reflows / re-anchors / drops
  // images), so that paint purges every held placement and re-transmits.
  bool placements_stale = false;
  std::string resize_purge;
  // Resize settle: a window drag delivers one SIGWINCH per step, and a paint
  // against a size the terminal has already moved past is what leaves two
  // layouts on screen at once. The size is polled each loop turn while a
  // resize is pending and applied only once it has held still across two
  // polls (one turn, ≤100ms) — one repaint at the final geometry, applied
  // straight to the app (no queue hop that a full queue could drop).
  bool resize_pending = false;
  WinSize resize_seen{};
  int resize_settled = 0;

  // One frame: draw (pure) → compose the A4 cover APC deltas (single detail
  // cover + the P17 grid) → flush with the deletes spliced pre-diff and the
  // transmits post-diff, one synchronized write.
  auto paint = [&]() {
    draw(app, back);
    // Purge BEFORE compose: with the records emptied, compose sees id 0 and
    // re-transmits whatever the new layout wants (returning true → the full
    // repaint below). `purged` covers the other arm — placements held but the
    // new layout wants none — where compose alone would report no change.
    bool purged = false;
    if (placements_stale) {
      placements_stale = false;
      purged = detail::purge_placements(app.cover_caps.backend, placed_cover,
                                        placed_grid_covers, resize_purge);
    } else {
      resize_purge.clear();
    }
    const bool cover_changed =
        detail::compose_cover_apc(app, placed_cover, pre_diff, post_diff);
    const bool grid_changed =
        detail::compose_grid_apc(app, placed_grid_covers, grid_pre_diff, grid_post_diff);
    // A placement change (appear / disappear / replace / move) means cells the
    // old image covered may now be text: force a full repaint so the diff
    // repaints that region (the exclusion made the previous frame skip it, so
    // `prev` still holds the pre-image cells there).
    if (cover_changed || grid_changed || purged) back.mark_all_dirty();
    out.clear();
    // Grid deletes/transmits splice alongside the single-cover ones, same
    // pre-diff-before-diff / post-diff-after-diff composition order (A4).
    back.flush(front, out, resize_purge + pre_diff + grid_pre_diff,
               post_diff + grid_post_diff);
    term.write(out);
  };

  paint();  // first paint.

  while (!app.quit) {
    // Poll the SIGWINCH flag each loop turn (A1: handler only set a flag).
    if (take_resize_flag()) {
      resize_pending = true;
      resize_settled = 0;
    }
    if (resize_pending) {
      const WinSize ws = query_winsize();
      if (ws == resize_seen) {
        ++resize_settled;
      } else {
        resize_seen = ws;
        resize_settled = 0;
      }
      if (resize_settled >= 1) {
        resize_pending = false;
        placements_stale = true;   // the next paint purges + re-transmits...
        back.mark_screen_stale();  // ...and ED-clears, size delta or not.
        debug_log("resize: cols=" + std::to_string(ws.cols) + " rows=" +
                  std::to_string(ws.rows) + " xpx=" + std::to_string(ws.xpixel) +
                  " ypx=" + std::to_string(ws.ypixel));
        tick(app, Event{Resize{ws.cols, ws.rows, ws.xpixel, ws.ypixel}});
      }
    }

    std::optional<Event> ev = queue.wait_next();
    if (!ev) {
      // Timeout == Tick (A1 / 04 §8).
      tick(app, Event{Tick{}});
    } else {
      tick(app, *ev);
    }

    if (app.quit) break;

    if (app.dirty) {
      paint();
      app.dirty = false;
    }
  }

  // Downloads at quit: NO drain rights (A1). Every job in flight gets its
  // cancel flag set (the curl arm's abort poll notices within ~1s if the
  // process lives that long) and its published ffmpeg child a SIGTERM, since
  // _exit(0) below would otherwise orphan it mid-transfer. Never waited on:
  // the .part convention makes any interruption safe (a rerun resumes or
  // restarts). What was only queued is simply gone with the session.
  for (const DownloadJob& job : app.downloads.jobs) {
    if (!job.in_flight()) continue;
    if (job.cancel) job.cancel->store(true, std::memory_order_release);
    if (job.child_pid) {
      const long pid = job.child_pid->load(std::memory_order_acquire);
      if (pid > 0) ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
  }

  // Quit flush (P20, 04 §11 / A1 §3 amendment): push what's dirty, bounded
  // best-effort. Gated the same as the periodic flush (never overlaps a
  // pull; either tracker's account opens it, each push going quiet without
  // its own), spawns with NoSleep (teardown's own deadline is the only budget
  // it gets), and signals completion via a heap-shared atomic — NOT the event
  // queue, which is about to be shut down and has no reader left to act on a
  // summary at quit anyway. Runs BEFORE the queue/reader teardown below since
  // it never touches either.
  if (!app.syncing && any_tracker(app) && deps != nullptr && deps->http != nullptr &&
      !app.db_file.empty()) {
    auto flushed = std::make_shared<std::atomic<bool>>(false);
    spawn_quit_flush_worker(*deps->http, app.db_file, app.auth, app.config.anilist_sync_enabled,
                            now_epoch_secs(), flushed);
    (void)detail::bounded_wait(*flushed, std::chrono::seconds(1));
    // Deadline hit or not, teardown proceeds: _exit(0) below tears down the
    // whole address space atomically, so an abandoned worker never gets the
    // chance to touch freed memory.
  }

  // Quit: A1's production path (04 §3.4) — terminal restore, then _exit(0),
  // never a clean return. P7 workers are detached threads holding references
  // to `queue`/`app.deps` that live on THIS stack frame (spawn_search et al.);
  // there is no join/drain machinery (A1 explicitly: "no drain machinery"), so
  // returning normally would unwind this frame out from under any worker still
  // in flight (a slow HTTP fetch, mpv still exiting). _exit(0) tears down the
  // whole address space atomically instead — the in-flight workers never get
  // the chance to touch freed memory because nothing after this point runs.
  reader_stop = true;
  queue.shutdown();
  reader.detach();  // do not join a thread parked in read(); A1 avoids the hang.

  // Clear the cover image(s) on the quit path (A4 / 04 §11): a live kitty
  // placement left behind would have the terminal ack deletes onto the shell
  // after exit, or paint a stray image over the restored screen. Delete every
  // held image (detail cover + every placed grid cover) BEFORE restoring.
  //
  // Kitty ONLY. The cell-inline backends (OSC 1337, SIXEL) store no image to
  // free — their pixels live in the alternate screen's cells and die with
  // term.restore() — so a delete APC here would be a stray kitty command
  // written at a terminal that never spoke the protocol.
  if (app.cover_caps.backend == CoverBackend::Kitty) {
    if (placed_cover.id != 0) {
      const std::string clear = kitty::delete_image(placed_cover.id);
      term.write(clear);
    }
    for (const auto& [url, p] : placed_grid_covers) {
      const std::string clear = kitty::delete_image(p.id);
      term.write(clear);
    }
  }

  term.restore();
  std::fflush(nullptr);
  _exit(0);
}

}  // namespace shigoku::tui
