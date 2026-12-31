// download.cpp — headless episode-download core (P35 slices 1+2). See
// download.hpp for the contract; no sabigoku reference (shigoku-only, §9).

#include "download.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include "child_env.hpp"
#include "hls.hpp"
#include "ladder.hpp"
#include "proxy.hpp"
#include "subprocess.hpp"

namespace shigoku::download {

namespace {

std::string errno_text() { return std::strerror(errno); }

}  // namespace

std::string part_path(const std::string& dest) { return dest + ".part"; }

Result<Unit, DownloadError> download_to_file(const http::Client& client,
                                             const Options& opts,
                                             const std::atomic<bool>& cancel,
                                             const ProgressFn& progress) {
  const std::string part = part_path(opts.dest);

  // Resume offset: an existing non-empty .part resumes at its size.
  std::uint64_t offset = 0;
  {
    struct stat st{};
    if (::stat(part.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size > 0) {
      offset = static_cast<std::uint64_t>(st.st_size);
    }
  }

  http::Request req;
  req.method = http::Method::Get;
  req.url = opts.url;
  req.user_agent = opts.user_agent;
  req.timeout_secs = opts.timeout_secs;
  if (opts.referer) req.extra_headers.push_back({"Referer", *opts.referer});
  if (opts.origin) req.extra_headers.push_back({"Origin", *opts.origin});
  if (offset > 0) {
    req.extra_headers.push_back(
        {"Range", "bytes=" + std::to_string(offset) + "-"});
  }

  int fd = -1;
  std::uint64_t written = offset;
  std::optional<std::uint64_t> total;
  std::string io_detail;

  auto sink = [&](const http::StreamMeta& meta, const std::uint8_t* data,
                  std::size_t len) -> bool {
    if (fd < 0) {
      // 206 = the server honored our Range: append to the .part. Anything
      // else 2xx (a 200 answering a ranged request included) is the full
      // body: truncate — appending a full body to a stale prefix would build
      // a corrupt file.
      const bool resume = meta.status == 206 && offset > 0;
      const int flags = O_WRONLY | O_CREAT | (resume ? O_APPEND : O_TRUNC);
      fd = ::open(part.c_str(), flags, 0644);
      if (fd < 0) {
        io_detail = "open " + part + ": " + errno_text();
        return false;
      }
      if (!resume) written = 0;
      if (meta.content_length) {
        total = *meta.content_length + (resume ? offset : 0);
      }
    }
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = ::write(fd, data + done, len - done);
      if (n < 0) {
        if (errno == EINTR) continue;
        io_detail = "write " + part + ": " + errno_text();
        return false;
      }
      done += static_cast<std::size_t>(n);
    }
    written += len;
    if (progress) progress(written, total);
    return true;
  };

  const auto status = client.fetch_to_sink(req, sink, &cancel);

  if (fd >= 0 && !status.has_value()) ::close(fd);

  // Classification order: an Io fault is root-cause even if it also killed
  // the transfer; a tripped cancel flag beats the transport error it caused.
  if (!io_detail.empty()) return err(DownloadError::io(io_detail));
  if (cancel.load(std::memory_order_acquire)) {
    return err(DownloadError::cancelled());
  }
  if (!status.has_value()) {
    // 416 to a ranged request: our offset is at/past the server's end — the
    // .part can never complete. Drop it so the next attempt starts clean.
    if (offset > 0 && status.error().kind == ProviderError::Kind::Http &&
        status.error().status == 416) {
      std::remove(part.c_str());
    }
    return err(DownloadError::fetch_err(status.error()));
  }

  // Success. A bodiless 2xx never called the sink: a 206 means the .part
  // already holds every byte; anything else is an empty file — create it so
  // the rename below has a source either way.
  if (fd < 0 && *status != 206) {
    fd = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
      return err(DownloadError::io("open " + part + ": " + errno_text()));
    }
  }

  // fsync before the rename: the atomic-publish guarantee is only as strong
  // as the data being on disk when the new name appears.
  if (fd >= 0) {
    const bool synced = ::fsync(fd) == 0;
    const std::string sync_err = synced ? std::string() : errno_text();
    ::close(fd);
    if (!synced) {
      return err(DownloadError::io("fsync " + part + ": " + sync_err));
    }
  }

  if (std::rename(part.c_str(), opts.dest.c_str()) != 0) {
    return err(DownloadError::io("rename " + part + " -> " + opts.dest + ": " +
                                 errno_text()));
  }
  return Unit{};
}

// ===========================================================================
// The HLS arm: external ffmpeg (slice 2).
// ===========================================================================

namespace {

// Provider bytes an argv element may carry (player.rs:286 parity, ROD-92):
// printable ASCII, no space. Empty allowed — an absent optional never reaches
// here.
bool arg_clean(std::string_view s) {
  for (unsigned char b : s) {
    if (b < 0x21 || b > 0x7e) return false;
  }
  return true;
}

// UAs are the one field with legitimate spaces, and must be non-empty
// (player.rs:292 parity — an empty UA defeats the CF bot-score workaround).
bool ua_clean(std::string_view s) {
  if (s.empty()) return false;
  for (unsigned char b : s) {
    if (b < 0x20 || b > 0x7e) return false;
  }
  return true;
}

// fsync-then-rename publish of a finished .part (the curl arm fsyncs its own
// write fd inline; the ffmpeg arm syncs the child's output after the fact —
// POSIX fsync works on a read-only descriptor).
Result<Unit, DownloadError> finalize_part(const std::string& part,
                                          const std::string& dest) {
  const int fd = ::open(part.c_str(), O_RDONLY);
  if (fd < 0) {
    return err(DownloadError::io("open " + part + ": " + errno_text()));
  }
  const bool synced = ::fsync(fd) == 0;
  const std::string sync_err = synced ? std::string() : errno_text();
  ::close(fd);
  if (!synced) {
    return err(DownloadError::io("fsync " + part + ": " + sync_err));
  }
  if (std::rename(part.c_str(), dest.c_str()) != 0) {
    return err(DownloadError::io("rename " + part + " -> " + dest + ": " +
                                 errno_text()));
  }
  return Unit{};
}

}  // namespace

LinkKind classify_url(std::string_view url) {
  return ladder::is_playlist_url(url) ? LinkKind::Hls : LinkKind::Direct;
}

LinkKind classify_link(const StreamLink& link) {
  return ladder::is_playlist(link) ? LinkKind::Hls : LinkKind::Direct;
}

Result<std::vector<std::string>, DownloadError> build_ffmpeg_argv(
    const StreamLink& link, std::string_view input_url,
    std::string_view out_path, bool extension_picky_off, std::string_view audio_url) {
  // Positional: any leading '-' reads as a flag (player.rs:232 shape).
  if (!arg_clean(input_url) ||
      (!input_url.empty() && input_url.front() == '-')) {
    return err(DownloadError::unsafe_arg("url"));
  }
  if (!arg_clean(audio_url) || (!audio_url.empty() && audio_url.front() == '-')) {
    return err(DownloadError::unsafe_arg("audio_url"));
  }
  if (link.referer && !arg_clean(*link.referer)) {
    return err(DownloadError::unsafe_arg("referer"));
  }
  if (link.origin && !arg_clean(*link.origin)) {
    return err(DownloadError::unsafe_arg("origin"));
  }
  if (link.user_agent && !ua_clean(*link.user_agent)) {
    return err(DownloadError::unsafe_arg("user_agent"));
  }

  std::vector<std::string> argv = {"-nostdin", "-y", "-loglevel", "error"};
  // ffmpeg applies input options to the next -i only, so each input gets its
  // own set.
  auto add_input = [&](std::string_view url) {
    if (link.cloaked_segments) {
      // The hls demuxer's gate on .jpg-cloaked segment names — ffmpeg's
      // spelling of mpv's --demuxer-lavf-o=allowed_extensions=ALL.
      argv.push_back("-allowed_extensions");
      argv.push_back("ALL");
      if (extension_picky_off) {
        argv.push_back("-extension_picky");
        argv.push_back("0");
      }
    }
    if (link.referer || link.origin) {
      std::string headers;
      if (link.referer) headers += "Referer: " + *link.referer + "\r\n";
      if (link.origin) headers += "Origin: " + *link.origin + "\r\n";
      argv.push_back("-headers");
      argv.push_back(std::move(headers));
    }
    if (link.user_agent) {
      argv.push_back("-user_agent");
      argv.push_back(*link.user_agent);
    }
    // The input is always a playlist here. Saying so skips ffmpeg's probe,
    // which since 6.1 refuses one with neither an m3u8 name nor a playlist
    // mime type (AnimeHub's variants are extensionless and served as
    // image/jpeg).
    argv.push_back("-f");
    argv.push_back("hls");
    argv.push_back("-i");
    argv.push_back(std::string(url));
  };
  add_input(input_url);
  if (!audio_url.empty()) {
    add_input(audio_url);
    // Without maps ffmpeg would choose a stream per type across both inputs
    // by its own ranking; the pairing is the point, so it is spelled out.
    argv.push_back("-map");
    argv.push_back("0:v:0");
    argv.push_back("-map");
    argv.push_back("1:a:0");
  }
  argv.push_back("-c");
  argv.push_back("copy");
  // The .part carries no useful extension, so the container must be explicit;
  // mp4 is the convention the local scan expects for HLS grabs.
  argv.push_back("-f");
  argv.push_back("mp4");
  argv.push_back(std::string(out_path));
  return argv;
}

bool ffmpeg_has_extension_picky(const std::string& ffmpeg_path) {
  static std::mutex mu;
  static std::map<std::string, bool> known;
  {
    const std::lock_guard<std::mutex> lock(mu);
    if (const auto it = known.find(ffmpeg_path); it != known.end()) return it->second;
  }
  auto help = subprocess::run({ffmpeg_path, "-hide_banner", "-h", "demuxer=hls"}, "",
                              /*timeout_ms=*/10000, std::size_t{1} << 20);
  if (!help.has_value() || help->exit_code != 0) return false;
  const bool yes = detail::help_lists_extension_picky(help->out);
  const std::lock_guard<std::mutex> lock(mu);
  known.emplace(ffmpeg_path, yes);
  return yes;
}

Result<Unit, DownloadError> run_ffmpeg(const std::string& ffmpeg_path,
                                       const std::vector<std::string>& argv,
                                       const std::atomic<bool>& cancel,
                                       std::atomic<long>* child_pid_out,
                                       const std::function<void()>& on_poll) {
  std::vector<char*> cargv;
  cargv.reserve(argv.size() + 2);
  cargv.push_back(const_cast<char*>(ffmpeg_path.c_str()));
  for (const std::string& a : argv) {
    cargv.push_back(const_cast<char*>(a.c_str()));
  }
  cargv.push_back(nullptr);

  // Null stdio (the mpv shape): the child must not fight the TUI for the
  // terminal, and -loglevel error output has nowhere useful to go.
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

  pid_t child = -1;
  const int rc = ::posix_spawnp(&child, ffmpeg_path.c_str(), &fa, nullptr,
                                cargv.data(), child_environ());
  posix_spawn_file_actions_destroy(&fa);
  if (rc != 0) {
    // rc IS the errno value (posix_spawnp returns it directly). ENOENT is the
    // runtime-dep degrade, not a fault (debt #5 shape).
    if (rc == ENOENT) {
      return err(DownloadError::ffmpeg_not_found(ffmpeg_path + ": " +
                                                 std::strerror(rc)));
    }
    return err(DownloadError::ffmpeg(ffmpeg_path + ": " + std::strerror(rc)));
  }
  if (child_pid_out != nullptr) {
    child_pid_out->store(static_cast<long>(child), std::memory_order_release);
  }
  // Clear the published pid on EVERY return below (the pid is dead or about
  // to be reaped; a stale value would have quit signal a recycled pid).
  struct PidClear {
    std::atomic<long>* out;
    ~PidClear() {
      if (out != nullptr) out->store(0, std::memory_order_release);
    }
  } pid_clear{child_pid_out};

  // Wait with a ~5 Hz cancel poll. SIGTERM first (ffmpeg finalizes and
  // exits); SIGKILL if it lingers past ~2s. The child is always reaped —
  // no zombie on any path.
  bool termed = false;
  int ticks_since_term = 0;
  for (;;) {
    int status = 0;
    const pid_t waited = ::waitpid(child, &status, WNOHANG);
    if (waited < 0) {
      if (errno == EINTR) continue;
      return err(DownloadError::ffmpeg(std::string("waitpid: ") + errno_text()));
    }
    if (waited == child) {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return Unit{};
      if (termed || cancel.load(std::memory_order_acquire)) {
        return err(DownloadError::cancelled());
      }
      if (WIFEXITED(status)) {
        return err(DownloadError::ffmpeg("exit " +
                                         std::to_string(WEXITSTATUS(status))));
      }
      const int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
      return err(DownloadError::ffmpeg("signal " + std::to_string(sig)));
    }
    if (cancel.load(std::memory_order_acquire)) {
      if (!termed) {
        ::kill(child, SIGTERM);
        termed = true;
      } else if (++ticks_since_term >= 10) {
        ::kill(child, SIGKILL);
      }
    }
    if (on_poll) on_poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
}

namespace {

// Rows are told apart by what the playlist says about them; two variants
// that say the same (a mirror of one rung) are one row.
bool same_row(const OfferRow& a, const OfferRow& b) {
  return a.width == b.width && a.height == b.height && a.bandwidth == b.bandwidth &&
         a.codecs == b.codecs && a.audio == b.audio;
}

OfferRow as_served_row(const StreamLink& link) {
  OfferRow row;
  row.height = link.resolution;
  return row;
}

}  // namespace

namespace detail {

bool help_lists_extension_picky(std::string_view help) {
  return help.find("-extension_picky ") != std::string_view::npos;
}

std::vector<OfferRow> rows_from_master(std::string_view playlist, std::string_view base) {
  std::vector<OfferRow> rows;
  const auto renditions = hls::parse_audio_renditions(playlist);
  for (const hls::Variant& v : hls::parse_master_playlist(playlist)) {
    OfferRow row;
    row.rung = Rung(v.resolution.value_or(0), v.bandwidth.value_or(0));
    row.width = v.width;
    row.height = v.resolution;
    row.bandwidth = v.bandwidth;
    row.codecs = v.codecs;
    if (const hls::AudioRendition* audio = hls::audio_for(v, renditions)) {
      row.separate_audio = true;
      row.audio = audio->name;
    }
    // Listed only when asking for it gets it, this very variant: the pick
    // may drop it (a url that does not join) or land on another the rung
    // cannot tell from it (the same size under another audio group, a
    // mirror).
    const auto joined = hls::join_url(base, v.url);
    const auto pair = hls::choose_pair(playlist, base, row.rung);
    if (!joined.has_value() || !pair.has_value() || pair->video_url != *joined) continue;
    if (std::any_of(rows.begin(), rows.end(),
                    [&](const OfferRow& r) { return same_row(r, row); })) {
      continue;
    }
    rows.push_back(std::move(row));
  }
  std::stable_sort(rows.begin(), rows.end(), [](const OfferRow& a, const OfferRow& b) {
    if (a.height != b.height) return a.height.value_or(0) > b.height.value_or(0);
    return a.bandwidth.value_or(0) > b.bandwidth.value_or(0);
  });
  return rows;
}

}  // namespace detail

Result<Plan, DownloadError> plan(const http::Client& client, const StreamLink& link,
                                 const Rung& rung) {
  Plan p;
  p.kind = classify_link(link);
  p.input = link.url;
  if (p.kind == LinkKind::Direct) return p;

  // A link play would proxy transfers through the same proxy; the plan keeps
  // it alive for ffmpeg's lifetime.
  if (proxy::needed(link)) {
    auto engaged = proxy::engage(link);
    if (!engaged) {
      return err(DownloadError::io("decloak proxy: " + engaged.error().detail));
    }
    p.relay.emplace(std::move(*engaged));
    p.input = std::string(p.relay->url());
  }
  const bool relayed = p.relay.has_value();

  // Best effort: a fetch or parse failure falls back to the link url — a
  // download is never worse off than handing ffmpeg what mpv would have
  // gotten. The body decides, not the url's spelling: a master served as
  // .txt is read like a .m3u8.
  if (const auto master = ladder::read(client, link, p.input)) {
    auto taken = ladder::take(*master, relayed, rung);
    if (!taken.has_value()) return err(DownloadError::unsafe_url(taken.error()));
    if (taken->has_value()) {
      p.input = std::move((*taken)->video_url);
      p.audio = std::move((*taken)->audio_url);
      p.variant = std::move((*taken)->variant);
    }
  }
  if (!p.audio.has_value() && link.audio_url.has_value()) {
    if (auto g = http::guard_fetch_url(*link.audio_url); !g.has_value()) {
      return err(DownloadError::unsafe_url(g.error()));
    }
    p.audio = relayed ? p.relay->relay(*link.audio_url) : *link.audio_url;
  }
  return p;
}

Result<Unit, DownloadError> run(const http::Client& client, const StreamLink& link,
                                const Plan& plan, const std::string& dest,
                                const std::string& ffmpeg_path, const std::atomic<bool>& cancel,
                                const ProgressFn& progress, std::atomic<long>* child_pid_out) {
  if (plan.kind == LinkKind::Direct) {
    Options opts;
    opts.url = plan.input;
    opts.dest = dest;
    opts.referer = link.referer;
    opts.origin = link.origin;
    if (link.user_agent) opts.user_agent = *link.user_agent;
    return download_to_file(client, opts, cancel, progress);
  }

  const std::string part = part_path(dest);
  const bool picky_off = link.cloaked_segments && ffmpeg_has_extension_picky(ffmpeg_path);
  auto argv = build_ffmpeg_argv(link, plan.input, part, picky_off,
                                plan.audio ? std::string_view(*plan.audio) : std::string_view());
  if (!argv.has_value()) return err(std::move(argv.error()));

  std::function<void()> on_poll;
  if (progress) {
    on_poll = [&part, &progress]() {
      struct stat st{};
      if (::stat(part.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        progress(static_cast<std::uint64_t>(st.st_size), std::nullopt);
      }
    };
  }
  if (auto ran = run_ffmpeg(ffmpeg_path, *argv, cancel, child_pid_out, on_poll);
      !ran.has_value()) {
    return ran;  // whatever ffmpeg wrote stays in the .part (never a final).
  }
  return finalize_part(part, dest);
}

Result<Unit, DownloadError> download_hls(const http::Client& client,
                                         const StreamLink& link,
                                         const std::string& dest,
                                         const Rung& rung,
                                         const std::string& ffmpeg_path,
                                         const std::atomic<bool>& cancel,
                                         std::atomic<long>* child_pid_out) {
  auto planned = plan(client, link, rung);
  if (!planned.has_value()) return err(std::move(planned.error()));
  // A caller here means the ffmpeg arm, whatever the url's spelling says.
  planned->kind = LinkKind::Hls;
  return run(client, link, *planned, dest, ffmpeg_path, cancel, {}, child_pid_out);
}

Result<Unit, DownloadError> download_link(const http::Client& client,
                                          const StreamLink& link,
                                          const std::string& dest,
                                          const Rung& rung,
                                          const std::string& ffmpeg_path,
                                          const std::atomic<bool>& cancel,
                                          const ProgressFn& progress,
                                          std::atomic<long>* child_pid_out) {
  // THE guard on the resolved stream url (03 §6.7) — both arms ride it.
  if (auto g = http::guard_fetch_url(link.url); !g.has_value()) {
    return err(DownloadError::unsafe_url(g.error()));
  }
  auto planned = plan(client, link, rung);
  if (!planned.has_value()) return err(std::move(planned.error()));
  return run(client, link, *planned, dest, ffmpeg_path, cancel, progress, child_pid_out);
}

bool is_subtitle_extension(std::string_view ext) {
  if (ext.size() != 3) return false;
  std::string lower(ext);
  for (char& c : lower) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return lower == "vtt" || lower == "srt" || lower == "ass" || lower == "ssa";
}

std::string subtitle_dest(const std::string& dest, std::string_view sub_url) {
  std::string ext = "vtt";
  const std::string_view path = sub_url.substr(0, sub_url.find_first_of("?#"));
  const std::size_t dot = path.rfind('.');
  const std::size_t slash = path.rfind('/');
  if (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash) &&
      is_subtitle_extension(path.substr(dot + 1))) {
    ext = path.substr(dot + 1);
    for (char& c : ext) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
  }
  const std::size_t dest_slash = dest.rfind('/');
  const std::size_t dest_dot = dest.rfind('.');
  const bool has_ext = dest_dot != std::string::npos &&
                       (dest_slash == std::string::npos || dest_dot > dest_slash + 1);
  return (has_ext ? dest.substr(0, dest_dot) : dest) + "." + ext;
}

Result<Unit, DownloadError> save_subtitle(const http::Client& client, const StreamLink& link,
                                          const std::string& dest,
                                          const std::atomic<bool>& cancel) {
  if (!link.sub_url.has_value()) return Unit{};
  if (auto g = http::guard_fetch_url(*link.sub_url); !g.has_value()) {
    return err(DownloadError::unsafe_url(g.error()));
  }
  Options opts;
  opts.url = *link.sub_url;
  opts.dest = subtitle_dest(dest, *link.sub_url);
  opts.referer = link.referer;
  opts.origin = link.origin;
  if (link.user_agent) opts.user_agent = *link.user_agent;
  return download_to_file(client, opts, cancel, {});
}

StreamOffer probe(const http::Client& client, const StreamLink& link) {
  StreamOffer offer;
  if (classify_link(link) == LinkKind::Direct) {
    offer.shape = StreamOffer::Shape::File;
    offer.rows.push_back(as_served_row(link));
    return offer;
  }
  // Read exactly as plan() will: through the proxy when the link is relayed.
  std::optional<proxy::Decloak> relay;
  std::string play_url = link.url;
  if (proxy::needed(link)) {
    auto engaged = proxy::engage(link);
    if (!engaged) {
      offer.shape = StreamOffer::Shape::Unread;
      offer.rows.push_back(as_served_row(link));
      return offer;
    }
    relay.emplace(std::move(*engaged));
    play_url = std::string(relay->url());
  }
  http::Request req;
  req.url = play_url;
  if (link.user_agent) req.user_agent = *link.user_agent;
  if (link.referer) req.extra_headers.push_back({"Referer", *link.referer});
  if (link.origin) req.extra_headers.push_back({"Origin", *link.origin});
  const auto body = client.fetch(req);
  if (!body.has_value()) {
    offer.shape = StreamOffer::Shape::Unread;
    offer.rows.push_back(as_served_row(link));
    return offer;
  }
  ladder::Master master;
  master.text.assign(reinterpret_cast<const char*>(body->data()), body->size());
  master.url = play_url;
  const bool is_master = !hls::parse_master_playlist(master.text).empty();
  // A row plan() would refuse (its variant or audio fails the fetch guard) is
  // not one a transfer can take.
  for (OfferRow& row : detail::rows_from_master(master.text, master.url)) {
    const auto taken = ladder::take(master, relay.has_value(), row.rung);
    if (taken.has_value() && taken->has_value()) offer.rows.push_back(std::move(row));
  }
  if (offer.rows.empty()) {
    // A media playlist is one stream; a master with nothing left to take
    // transfers as served, and plan() says why it cannot.
    offer.shape = is_master ? StreamOffer::Shape::Unread : StreamOffer::Shape::Single;
    offer.rows.push_back(as_served_row(link));
    return offer;
  }
  offer.shape = StreamOffer::Shape::Ladder;
  return offer;
}

std::size_t offer_row_for(const StreamOffer& offer, const Rung& rung) {
  if (offer.rows.size() < 2) return 0;
  std::vector<hls::Variant> variants;
  variants.reserve(offer.rows.size());
  for (const OfferRow& row : offer.rows) {
    hls::Variant v;
    v.resolution = row.height;
    v.width = row.width;
    v.bandwidth = row.bandwidth;
    v.codecs = row.codecs;
    variants.push_back(std::move(v));
  }
  const hls::Variant* pick = hls::pick_variant(variants, rung);
  return pick == nullptr ? 0 : static_cast<std::size_t>(pick - variants.data());
}

// ===========================================================================
// The on-disk convention (slices 3+4).
// ===========================================================================

std::string safe_episode_component(std::string_view label) {
  std::string s = strip_controls(label);
  for (char& c : s) {
    if (c == '/' || c == '\\') c = '_';
  }
  if (s.empty() || s == "." || s == "..") return "ep";
  return s;
}

namespace {

// <download_dir>/<show>/<track> — the shared prefix the episode paths are
// built under and find_local_episode scans. `show` is one path component.
std::string track_dir(std::string_view download_dir, std::string_view show,
                      Translation translation) {
  std::string p(download_dir);
  if (!p.empty() && p.back() != '/') p.push_back('/');
  p += show;
  p += '/';
  p += to_string(translation);
  return p;
}

std::string track_dir(std::string_view download_dir, std::int64_t anilist_id,
                      Translation translation) {
  return track_dir(download_dir, std::to_string(anilist_id), translation);
}

// Extension for the final file. HLS lands as mp4 (the ffmpeg arm's -f mp4);
// a direct link keeps a sane url extension (1-5 alnum chars), else mp4.
std::string dest_extension(const StreamLink& link) {
  if (classify_link(link) == LinkKind::Hls) return "mp4";
  const std::string_view resolved_url = link.url;
  std::size_t end = resolved_url.size();
  for (std::size_t i = 0; i < resolved_url.size(); ++i) {
    if (resolved_url[i] == '?' || resolved_url[i] == '#') {
      end = i;
      break;
    }
  }
  const std::string_view path = resolved_url.substr(0, end);
  const std::size_t dot = path.rfind('.');
  const std::size_t slash = path.rfind('/');
  if (dot == std::string_view::npos ||
      (slash != std::string_view::npos && dot < slash)) {
    return "mp4";
  }
  std::string ext(path.substr(dot + 1));
  if (ext.empty() || ext.size() > 5) return "mp4";
  for (char& c : ext) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (!alnum) return "mp4";
  }
  return ext;
}

}  // namespace

std::string episode_dest(std::string_view download_dir, std::int64_t anilist_id,
                         Translation translation,
                         std::string_view episode_label,
                         const StreamLink& link) {
  std::string p = track_dir(download_dir, anilist_id, translation);
  p += '/';
  p += safe_episode_component(episode_label);
  p += '.';
  p += dest_extension(link);
  return p;
}

std::string source_episode_dest(std::string_view download_dir, std::string_view provider,
                                std::string_view provider_id, Translation translation,
                                std::string_view episode_label, const StreamLink& link) {
  // The provider id is provider bytes: the label's sanitizer keeps it one
  // component.
  const std::string show = std::string(provider) + "-" + safe_episode_component(provider_id);
  std::string p = track_dir(download_dir, show, translation);
  p += '/';
  p += safe_episode_component(episode_label);
  p += '.';
  p += dest_extension(link);
  return p;
}

std::optional<std::string> find_local_episode(std::string_view download_dir,
                                              std::int64_t anilist_id,
                                              Translation translation,
                                              std::string_view episode_label) {
  if (download_dir.empty()) return std::nullopt;
  const std::string dir = track_dir(download_dir, anilist_id, translation);
  const std::string stem = safe_episode_component(episode_label);
  DIR* d = ::opendir(dir.c_str());
  if (d == nullptr) return std::nullopt;  // nothing downloaded for this track.
  std::optional<std::string> best;
  while (const struct dirent* e = ::readdir(d)) {
    const std::string_view name = e->d_name;
    // Exactly <stem>.<ext>: a dot right after the stem, then a non-empty
    // dot-free suffix that isn't "part" (this one shape also rejects the
    // in-flight "<stem>.<ext>.part" spelling).
    if (name.size() <= stem.size() + 1) continue;
    if (name.substr(0, stem.size()) != stem || name[stem.size()] != '.') continue;
    const std::string_view ext = name.substr(stem.size() + 1);
    if (ext == "part" || ext.find('.') != std::string_view::npos) continue;
    if (is_subtitle_extension(ext)) continue;
    std::string path = dir + '/' + std::string(name);
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
    if (!best.has_value() || path < *best) best = std::move(path);
  }
  ::closedir(d);
  return best;
}

namespace {

// Move `from` onto `to`: a rename when `to` is free; when both are
// directories, entry by entry down to `depth` levels. An entry `to` already
// has stays put, and so does its counterpart under `from`. A directory that
// ends up empty is removed.
void merge_path(const std::string& from, const std::string& to, int depth) {
  struct stat to_st{};
  if (::lstat(to.c_str(), &to_st) != 0) {
    if (errno == ENOENT) (void)::rename(from.c_str(), to.c_str());
    return;
  }
  struct stat from_st{};
  if (depth == 0 || !S_ISDIR(to_st.st_mode) || ::lstat(from.c_str(), &from_st) != 0 ||
      !S_ISDIR(from_st.st_mode)) {
    return;
  }
  std::vector<std::string> names;
  if (DIR* d = ::opendir(from.c_str()); d != nullptr) {
    while (const struct dirent* e = ::readdir(d)) {
      const std::string_view name = e->d_name;
      if (name != "." && name != "..") names.emplace_back(name);
    }
    ::closedir(d);
  }
  for (const std::string& name : names) merge_path(from + '/' + name, to + '/' + name, depth - 1);
  (void)::rmdir(from.c_str());  // fails, harmlessly, while anything is left.
}

}  // namespace

void move_show_downloads(std::string_view download_dir, std::int64_t old_id,
                         std::int64_t new_id) {
  if (download_dir.empty() || old_id == new_id) return;
  std::string base(download_dir);
  if (base.back() != '/') base.push_back('/');
  // <id>/<track>/<file>: two levels below the show directory.
  merge_path(base + std::to_string(old_id), base + std::to_string(new_id), 2);
}

Result<Unit, DownloadError> ensure_parent_dirs(const std::string& dest) {
  const std::size_t last_slash = dest.rfind('/');
  if (last_slash == std::string::npos || last_slash == 0) return Unit{};
  const std::string dir = dest.substr(0, last_slash);
  // mkdir each prefix; EEXIST is the common no-op.
  for (std::size_t i = 1; i <= dir.size(); ++i) {
    if (i != dir.size() && dir[i] != '/') continue;
    const std::string prefix = dir.substr(0, i);
    if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
      return err(DownloadError::io("mkdir " + prefix + ": " + errno_text()));
    }
  }
  return Unit{};
}

}  // namespace shigoku::download
