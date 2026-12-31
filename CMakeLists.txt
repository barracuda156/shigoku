cmake_minimum_required(VERSION 3.20)
project(shigoku VERSION 0.3.1 LANGUAGES CXX C)

# --- Language: C++23 (std::expected, if consteval, etc.). No GNU extensions. ---
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

option(SHIGOKU_WERROR "Treat all warnings as errors (fence -Werror=switch* stay on regardless)" ON)
# WITH_TUI=OFF is the command-line-only build: no terminal interface, no
# shigoku-manga, no cover backends — `shigoku <query>` and the headless
# subcommands are all there is. For dumb terminals and slow boxes (the TUI
# tree is ~40% of the sources). The `shigoku` binary is built either way.

option(WITH_TUI "Build the terminal interface (the TUI, shigoku-manga, drive_tui); OFF = command-line-only shigoku" ON)
# SHIGOKU_BUILD_TESTS=OFF skips every test binary (doctest suites, live
# smokes, compile-fail fences) and their ctest registration: a package build
# on a slow box has no use for them.

option(SHIGOKU_BUILD_TESTS "Build the test binaries and register them with ctest" ON)
add_library(shigoku_flags INTERFACE)
target_compile_options(shigoku_flags INTERFACE
  -Wall -Wextra
  -Werror=switch -Werror=switch-enum
  $<$<BOOL:${SHIGOKU_WERROR}>:-Werror>
)

# Testing-only, not supposed to be used otherwise:
set(SHIGOKU_GLIBCXX_USE_CXX11_ABI "" CACHE STRING
  "libstdc++ _GLIBCXX_USE_CXX11_ABI override (empty = toolchain default; 0 = legacy ABI, 1 = modern). Testing-only; do not set for normal builds.")
set_property(CACHE SHIGOKU_GLIBCXX_USE_CXX11_ABI PROPERTY STRINGS "" "0" "1")
if(NOT SHIGOKU_GLIBCXX_USE_CXX11_ABI STREQUAL "")
  target_compile_definitions(shigoku_flags INTERFACE
    _GLIBCXX_USE_CXX11_ABI=${SHIGOKU_GLIBCXX_USE_CXX11_ABI})
endif()

# --- Vendored single-headers (third_party/: json, stb, doctest, tl; sha256
#     stays vendored-only, no system equivalent worth swapping to). Each of
#     the other four can point at a system install instead, for packaging —
#     default stays the checked-in copy. All header-only, so "swap" just
#     means putting the system include root ahead of third_party/ on the
#     search path: the same <nlohmann/json.hpp>-style includes resolve to
#     whichever root comes first. Compiled as SYSTEM includes either way so
#     their own warnings never trip our -Werror. ---
option(SHIGOKU_SYSTEM_NLOHMANN_JSON "Use a system-installed nlohmann/json instead of the vendored header" OFF)
option(SHIGOKU_SYSTEM_STB "Use a system-installed stb instead of the vendored headers" OFF)
option(SHIGOKU_SYSTEM_DOCTEST "Use a system-installed doctest instead of the vendored header" OFF)
option(SHIGOKU_SYSTEM_TL_EXPECTED "Use a system-installed tl::expected instead of the vendored header" OFF)

add_library(shigoku_thirdparty INTERFACE)

if(SHIGOKU_SYSTEM_NLOHMANN_JSON)
  find_path(NLOHMANN_JSON_INCLUDE_DIR NAMES nlohmann/json.hpp)
  if(NLOHMANN_JSON_INCLUDE_DIR)
    target_include_directories(shigoku_thirdparty SYSTEM INTERFACE ${NLOHMANN_JSON_INCLUDE_DIR})
  else()
    message(WARNING "SHIGOKU_SYSTEM_NLOHMANN_JSON=ON but nlohmann/json.hpp was not found; falling back to the vendored copy.")
  endif()
endif()

if(SHIGOKU_SYSTEM_STB)
  find_path(STB_INCLUDE_DIR NAMES stb/stb_image.h)
  if(STB_INCLUDE_DIR)
    target_include_directories(shigoku_thirdparty SYSTEM INTERFACE ${STB_INCLUDE_DIR})
  else()
    message(WARNING "SHIGOKU_SYSTEM_STB=ON but stb/stb_image.h was not found; falling back to the vendored copy.")
  endif()
endif()

if(SHIGOKU_SYSTEM_DOCTEST)
  find_path(DOCTEST_INCLUDE_DIR NAMES doctest/doctest.h)
  if(DOCTEST_INCLUDE_DIR)
    target_include_directories(shigoku_thirdparty SYSTEM INTERFACE ${DOCTEST_INCLUDE_DIR})
  else()
    message(WARNING "SHIGOKU_SYSTEM_DOCTEST=ON but doctest/doctest.h was not found; falling back to the vendored copy.")
  endif()
endif()

if(SHIGOKU_SYSTEM_TL_EXPECTED)
  find_path(TL_EXPECTED_INCLUDE_DIR NAMES tl/expected.hpp)
  if(TL_EXPECTED_INCLUDE_DIR)
    target_include_directories(shigoku_thirdparty SYSTEM INTERFACE ${TL_EXPECTED_INCLUDE_DIR})
  else()
    message(WARNING "SHIGOKU_SYSTEM_TL_EXPECTED=ON but tl/expected.hpp was not found; falling back to the vendored copy.")
  endif()
endif()

# Vendored root always goes on last, so anything not found/opted-in above
# still resolves here (and sha256, which has no system option, always does).
target_include_directories(shigoku_thirdparty SYSTEM INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

# --- Vendored COMPILED unit: the sayaka SIXEL encoder ----------------------
# Unlike everything above this is C, not a header — two TUs (a colour reductor
# and the SIXEL writer) lifted from sayaka, detangled from that project's
# common.h by third_party/sixel_sayaka/sixel_shim.h. src/tui/sixel.cpp is the
# only thing that links it. Deliberately its own target so its C dialect and
# relaxed warnings stay contained:
#   - gnu11, because upstream's MIN/MAX are statement expressions;
#   - -Wno-sign-compare/-Wno-unused-parameter, upstream's own house style
#     against our -Wall -Wextra -Werror. It does NOT link shigoku_flags, so
#     nothing here can weaken the warning contract our own code builds under.
if(WITH_TUI)  # only src/tui/sixel.cpp links it
add_library(shigoku_sixel_sayaka STATIC
  third_party/sixel_sayaka/image.c
  third_party/sixel_sayaka/image_sixel.c
)
set_target_properties(shigoku_sixel_sayaka PROPERTIES
  C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON
  POSITION_INDEPENDENT_CODE ON)
# No include directory of its own: the two TUs include their siblings by
# quoted same-directory name, and sixel.cpp reaches them as
# <sixel_sayaka/image.h> off the third_party root shigoku_thirdparty already
# provides — the same shape as <stb/stb_image.h>.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(shigoku_sixel_sayaka PRIVATE
    -Wall -Wextra -Wno-sign-compare -Wno-unused-parameter)
endif()
endif()  # WITH_TUI

# --- Dependency detection: prefer pkg-config, fall back to find_library. ---
find_package(PkgConfig QUIET)

# libcurl — built with nghttp2 (HTTP/2 is load-bearing). Required.
if(PkgConfig_FOUND)
  pkg_check_modules(CURL IMPORTED_TARGET libcurl)
endif()
if(CURL_FOUND)
  add_library(shigoku::curl ALIAS PkgConfig::CURL)
  set(SHIGOKU_HAVE_CURL ON)
else()
  find_path(CURL_INCLUDE_DIR curl/curl.h)
  find_library(CURL_LIBRARY NAMES curl libcurl)
  if(CURL_INCLUDE_DIR AND CURL_LIBRARY)
    add_library(shigoku_curl INTERFACE)
    target_include_directories(shigoku_curl INTERFACE ${CURL_INCLUDE_DIR})
    target_link_libraries(shigoku_curl INTERFACE ${CURL_LIBRARY})
    add_library(shigoku::curl ALIAS shigoku_curl)
    set(SHIGOKU_HAVE_CURL ON)
  else()
    set(SHIGOKU_HAVE_CURL OFF)
    message(WARNING "libcurl not found: HTTP layer, AniList, senshi, covers will not build.")
  endif()
endif()

if(PkgConfig_FOUND)
  pkg_check_modules(SQLITE3 IMPORTED_TARGET sqlite3)
endif()
if(SQLITE3_FOUND)
  add_library(shigoku::sqlite3 ALIAS PkgConfig::SQLITE3)
  set(SHIGOKU_HAVE_SQLITE3 ON)
else()
  find_path(SQLITE3_INCLUDE_DIR sqlite3.h)
  find_library(SQLITE3_LIBRARY NAMES sqlite3)
  if(SQLITE3_INCLUDE_DIR AND SQLITE3_LIBRARY)
    add_library(shigoku_sqlite3 INTERFACE)
    target_include_directories(shigoku_sqlite3 INTERFACE ${SQLITE3_INCLUDE_DIR})
    target_link_libraries(shigoku_sqlite3 INTERFACE ${SQLITE3_LIBRARY})
    add_library(shigoku::sqlite3 ALIAS shigoku_sqlite3)
    set(SHIGOKU_HAVE_SQLITE3 ON)
  else()
    set(SHIGOKU_HAVE_SQLITE3 OFF)
    message(WARNING "sqlite3 not found: store will not build.")
  endif()
endif()

# WeebCentral/Dynasty/nhentai serve WebP pages and covers  that
# stb_image cannot decode. Auto-off like WITH_VIEWER — never a hard
# configure error, since this is a manga-only decode path and not
# load-bearing for the anime side. SHIGOKU_HAVE_WEBP gates the
# shigoku_webp_decode target below.
option(WITH_WEBP "Decode WebP manga pages/covers via libwebp (auto-off if not found)" ON)
if(WITH_WEBP AND PkgConfig_FOUND)
  pkg_check_modules(WEBP IMPORTED_TARGET libwebp)
endif()
if(WITH_WEBP AND WEBP_FOUND)
  add_library(shigoku::webp ALIAS PkgConfig::WEBP)
  set(SHIGOKU_HAVE_WEBP ON)
elseif(WITH_WEBP)
  find_path(WEBP_INCLUDE_DIR webp/decode.h)
  find_library(WEBP_LIBRARY NAMES webp)
  if(WEBP_INCLUDE_DIR AND WEBP_LIBRARY)
    add_library(shigoku_webp INTERFACE)
    target_include_directories(shigoku_webp INTERFACE ${WEBP_INCLUDE_DIR})
    target_link_libraries(shigoku_webp INTERFACE ${WEBP_LIBRARY})
    add_library(shigoku::webp ALIAS shigoku_webp)
    set(SHIGOKU_HAVE_WEBP ON)
  else()
    set(SHIGOKU_HAVE_WEBP OFF)
    message(STATUS "shigoku-webp: libwebp not found — WebP manga pages/covers "
                   "will decode-fail cleanly. `source scripts/env.sh` "
                   "or install libwebp-dev to enable.")
  endif()
else()
  set(SHIGOKU_HAVE_WEBP OFF)
endif()

# libavif: AVIF manga pages and covers. Opt-in (a packaging variant: it pulls
# in an AV1 decoder); asking for it without libavif >= 1.0 is a configure error.
option(WITH_AVIF "Decode AVIF manga pages/covers via libavif >= 1.0" OFF)
set(SHIGOKU_HAVE_AVIF OFF)
if(WITH_AVIF)
  if(PkgConfig_FOUND)
    pkg_check_modules(AVIF IMPORTED_TARGET libavif>=1.0)
  endif()
  if(AVIF_FOUND)
    add_library(shigoku::avif ALIAS PkgConfig::AVIF)
  else()
    find_path(AVIF_INCLUDE_DIR avif/avif.h)
    find_library(AVIF_LIBRARY NAMES avif)
    if(NOT AVIF_INCLUDE_DIR OR NOT AVIF_LIBRARY)
      message(FATAL_ERROR "WITH_AVIF=ON but libavif (>= 1.0) was not found.")
    endif()
    add_library(shigoku_avif INTERFACE)
    target_include_directories(shigoku_avif INTERFACE ${AVIF_INCLUDE_DIR})
    target_link_libraries(shigoku_avif INTERFACE ${AVIF_LIBRARY})
    add_library(shigoku::avif ALIAS shigoku_avif)
  endif()
  set(SHIGOKU_HAVE_AVIF ON)
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Check for 8-byte atomics
include(CheckCXXSourceCompiles)
set(_atomic64_probe "
#include <atomic>
#include <cstdint>
int main() {
  std::atomic<std::uint64_t> a{0};
  a.fetch_add(1, std::memory_order_relaxed);
  std::uint64_t expected = 1;
  a.compare_exchange_strong(expected, 2, std::memory_order_relaxed);
  a.store(3, std::memory_order_relaxed);
  return static_cast<int>(a.load(std::memory_order_relaxed));
}
")
set(CMAKE_REQUIRED_QUIET ON)
check_cxx_source_compiles("${_atomic64_probe}" SHIGOKU_HAVE_NATIVE_ATOMIC64)

add_library(shigoku_atomic INTERFACE)
if(NOT SHIGOKU_HAVE_NATIVE_ATOMIC64)
  set(CMAKE_REQUIRED_LIBRARIES atomic)
  check_cxx_source_compiles("${_atomic64_probe}" SHIGOKU_ATOMIC64_LINKS_WITH_LIBATOMIC)
  unset(CMAKE_REQUIRED_LIBRARIES)
  if(SHIGOKU_ATOMIC64_LINKS_WITH_LIBATOMIC)
    target_link_libraries(shigoku_atomic INTERFACE atomic)
    message(STATUS "shigoku: no native 8-byte atomics on this target — linking libatomic")
  else()
    message(WARNING "shigoku: 8-byte atomics link neither natively nor with "
      "-latomic — std::atomic<uint64_t> use (player.cpp, tui/covers.cpp, "
      "tui/workers.hpp) will fail to link")
  endif()
endif()
unset(CMAKE_REQUIRED_QUIET)

add_library(shigoku_webp_decode STATIC src/webp_decode.cpp)
target_include_directories(shigoku_webp_decode PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_webp_decode PUBLIC shigoku_flags shigoku_thirdparty)
if(SHIGOKU_HAVE_WEBP)
  target_link_libraries(shigoku_webp_decode PUBLIC shigoku::webp)
  target_compile_definitions(shigoku_webp_decode PUBLIC HAVE_WEBP)
endif()

add_library(shigoku_avif_decode STATIC src/avif_decode.cpp)
target_include_directories(shigoku_avif_decode PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_avif_decode PUBLIC shigoku_flags shigoku_thirdparty)
if(SHIGOKU_HAVE_AVIF)
  target_link_libraries(shigoku_avif_decode PRIVATE shigoku::avif)
  target_compile_definitions(shigoku_avif_decode PUBLIC HAVE_AVIF)
endif()

# ---------------------------------------------------------------------------
# shigoku_domain: the type vocabulary + pure helpers. Header-heavy;
# the .cpp files carry the non-inline helper bodies. No I/O, no deps beyond C++ runtime.
# ---------------------------------------------------------------------------
add_library(shigoku_domain STATIC
  src/domain.cpp
  src/provider.cpp
  src/scrape.cpp
)
target_include_directories(shigoku_domain PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_domain PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_paths: XDG dir resolution.
# A leaf module (imports nothing from the crate) — kept separate from shigoku_domain
# since it does real filesystem I/O (mkdir/chmod), unlike domain's pure fns.
# ---------------------------------------------------------------------------
add_library(shigoku_paths STATIC src/paths.cpp)
target_include_directories(shigoku_paths PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_paths PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_config: the config.json load/save.
# A leaf module like shigoku_paths — real filesystem I/O, JSON via the vendored
# nlohmann header (no TOML lib is vendored; sabigoku's own doc left the
# format open). No domain dependency: keys stay strings, degrading to safe
# defaults at each call site the way config.rs's comment specifies.
# ---------------------------------------------------------------------------
add_library(shigoku_config STATIC src/config.cpp)
target_include_directories(shigoku_config PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_config PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_auth: the AniList auth token store.
# A leaf module like shigoku_config — real filesystem I/O, JSON via nlohmann — but
# deliberately its own target: the bearer must never ride a Settings
# round-trip, so nothing in this link ever pulls in shigoku_config's save
# path. The only new primitive over config.cpp is the 0600-atomic write
# (O_EXCL|O_CREAT, not chmod-after — a plain create would leak the ambient
# umask for a window before the chmod lands).
# ---------------------------------------------------------------------------
add_library(shigoku_auth STATIC src/auth.cpp)
target_include_directories(shigoku_auth PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_auth PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_semver: version comparison for the update check.
# A pure leaf module — no I/O, no dependencies beyond flags/
# thirdparty (the compile-flags/warnings interface every target picks up).
# ---------------------------------------------------------------------------
add_library(shigoku_semver STATIC src/semver.cpp)
target_include_directories(shigoku_semver PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_semver PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_http: the one libcurl wrapper + the SSRF fetch guard.
# The guard is pure (byte-wise host classification, endian-neutral);
# the client needs libcurl. Depends on domain for strip_controls parity.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  # impersonate.cpp does NOT link libcurl-impersonate — it dlopen's the STOCK
  # dylib at runtime (RTLD_LOCAL) so the two libcurls' identical curl_easy_*
  # symbols never collide. Only ${CMAKE_DL_LIBS} (dlopen/dlsym: -ldl on Linux,
  # empty on macOS) is needed here. See project_p25_clienthello_decision.
  add_library(shigoku_http STATIC src/http.cpp src/impersonate.cpp)
  target_include_directories(shigoku_http PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_http
    PUBLIC shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku::curl ${CMAKE_DL_LIBS})
endif()

# ---------------------------------------------------------------------------
# shigoku_updatecheck: the boot-time GitHub release check — cache read/write/parse +
# the semver-gated `check()`. No self-update machinery. Needs shigoku_http
# for the GET, gated the same.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_updatecheck STATIC src/updatecheck.cpp)
  target_include_directories(shigoku_updatecheck PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_updatecheck
    PUBLIC shigoku_http shigoku_semver shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_download: the headless episode-download core —
# curl-to-file through the A5 wrapper's streaming fetch (.part temp + atomic
# rename + Range resume) plus the HLS arm: external `ffmpeg -c copy` spawned
# like mpv (argv vetting, posix_spawnp, cancel-poll wait), master→variant via
# shigoku_hls, decloak links through the proxy. download_link owns the SSRF guard;
# the lower-level cores are mechanism (see download.hpp).
# ---------------------------------------------------------------------------
# download_library.cpp reads the same tree back (what is on disk); it needs
# neither curl nor ffmpeg but lives with the code that writes the layout.
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_download STATIC src/download.cpp src/download_library.cpp)
  target_include_directories(shigoku_download PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_download
    PUBLIC shigoku_http shigoku_hls shigoku_proxy shigoku_domain shigoku_flags
           shigoku_thirdparty
    PRIVATE shigoku_ladder shigoku_subprocess Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# shigoku_anilist (+ sync/GraphQL list ops): public GraphQL search plus
# the AniList list pull/push. JSON via the vendored nlohmann header;
# depends on http for the POST and on store for the RemoteEntry
# wire-shape it builds (store.hpp is sqlite-only/curl-free, so this is the one
# new link edge rather than a third shared header — RemoteEntry lives where
# reconcile_pull, its only non-anilist consumer, already needs ListStatus).
# Gated on BOTH curl and sqlite3 now; search/discover/viewer don't need
# sqlite3 themselves, but the module as a whole does.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_anilist STATIC src/anilist.cpp)
  target_include_directories(shigoku_anilist PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_anilist PUBLIC shigoku_http shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_oauth_listener: the socket and HTTP plumbing the two OAuth callback
# listeners share (bind, one request head, one HTML page, the query-string
# parser). A leaf on POSIX sockets; no curl, no sqlite.
# ---------------------------------------------------------------------------
add_library(shigoku_oauth_listener STATIC src/oauth_listener.cpp)
target_include_directories(shigoku_oauth_listener PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_oauth_listener PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_login: the OAuth login core — token
# extract/floor-check/verify/build/save. I/O-free relative to the UI:
# the Verifier seam (anilist::viewer, injected) lets tests fake the network.
# Needs anilist for the real verifier + Viewer type, auth for the token
# store. Gated on both curl and sqlite3 because shigoku_anilist is (it
# now links shigoku_store for RemoteEntry) — the core itself does no direct
# network or database I/O beyond calling the injected verifier.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_login STATIC src/login.cpp)
  target_include_directories(shigoku_login PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_login PUBLIC shigoku_anilist shigoku_auth shigoku_oauth_listener shigoku_subprocess shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_mal_login: MAL's OAuth login core — Authorization Code + PKCE.
# No shigoku_anilist dependency (unlike shigoku_login): MAL's REST client
# is its own module, not GraphQL. Needs shigoku_http for the token-exchange
# POST, shigoku_auth for the .mal block, shigoku_nonce for the PKCE verifier.
# Gated the same as shigoku_login for consistency even though it does not itself need
# sqlite3 — kept in lockstep so the two providers' build gating never silently diverges.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_mal_login STATIC src/mal_login.cpp)
  target_include_directories(shigoku_mal_login PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mal_login
    PUBLIC shigoku_http shigoku_auth shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_nonce)
endif()

# ---------------------------------------------------------------------------
# shigoku_mal: MAL API v2 REST client — get/put list entry + the status-map branch table.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_mal STATIC src/mal.cpp)
  target_include_directories(shigoku_mal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mal
    PUBLIC shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_sync: AniList sync orchestration — dirty- tracking push,
# pull reconcile funnel, 429 backoff ladder. I/O-free relative
# to the UI: the AniListSync ABC (HttpAniListSync, the real one; a scripted
# fake in tests) and Sleeper seam let tests assert the 2s/60s schedule without
# a socket or a real wait. Needs anilist for the transport calls + RemoteEntry,
# auth for the token, store for the dirty work-list / reconcile / mark_synced.
# Gated the same as shigoku_login (transitively shigoku_anilist, shigoku_store).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_sync STATIC src/sync.cpp)
  target_include_directories(shigoku_sync PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_sync PUBLIC shigoku_anilist shigoku_auth shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_mal_mirror: MAL mirror push orchestration — dirty-row walk over mal_id-keyed
# rows, NULL-mal_id skip (the store query), MAL-deleted-entry handling, own snapshot
# (mal_synced_status/progress). Deliberately its OWN module, not
# folded into shigoku_sync. Needs shigoku_mal for the transport calls,
# shigoku_auth for MalAuth, shigoku_store for the dirty work-list / mark_mal_synced.
# Gated the same as the other MAL modules.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_mal_mirror STATIC src/mal_mirror.cpp)
  target_include_directories(shigoku_mal_mirror PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mal_mirror
    PUBLIC shigoku_mal shigoku_mal_catalog shigoku_auth shigoku_store shigoku_domain
           shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_loopback: the OAuth callback listener.
# Raw BSD sockets (same shape as shigoku_proxy: bind 127.0.0.1, accept loop,
# self-dial to wake a blocked accept), std-only beyond shigoku_login (the
# request handler) and shigoku_nonce (the CSRF token). No curl — this module
# never makes outbound HTTP itself, only serves a local listener — but it is
# gated the same as shigoku_login (transitively shigoku_anilist, shigoku_store) is.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_loopback STATIC src/loopback.cpp)
  target_include_directories(shigoku_loopback PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_loopback
    PUBLIC shigoku_login shigoku_oauth_listener shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_nonce Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# shigoku_mal_loopback: the MAL OAuth callback listener.
# Deliberately its own translation unit, not a second route grafted onto
# shigoku_loopback — see mal_loopback.hpp's header comment for why the two
# grant types don't share a handler. The plumbing under the handler is
# shigoku_oauth_listener's; nothing AniList-side is linked.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_mal_loopback STATIC src/mal_loopback.cpp)
  target_include_directories(shigoku_mal_loopback PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mal_loopback
    PUBLIC shigoku_mal_login shigoku_oauth_listener shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_nonce Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# shigoku_cli: CLI dispatch — cli.cpp is the pure parse
# over argv plus the sync/connect/search/pick renderers (pure data -> text);
# play_cli.cpp is the testable search->pick->play flow (main.rs play_flow),
# split out so the exit table unit-tests with a fake provider and
# a scripted picker (no mpv spawn). No process exit / arg parsing; main.cpp owns
# those. cli.cpp needs only header TYPES (login::ConnectResult, sync::
# SyncSummary, SearchHit, the *Error kinds); play_cli.cpp calls player/aniskip/
# store for real, hence those link edges. Gated the same as shigoku_login/sync.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_cli STATIC src/cli.cpp src/play_cli.cpp)
  target_include_directories(shigoku_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  # P35 slice 3: play_cli.cpp's download_flow calls the download core.
  # shigoku_idmap: a hit that carries only a MAL id is filed under the
  # bridged AniList id (play_cli.cpp bind_hit). shigoku_resolve: one with no
  # id is matched to a catalogue entry by title.
  target_link_libraries(shigoku_cli
    PUBLIC shigoku_login shigoku_sync shigoku_player shigoku_aniskip shigoku_store
           shigoku_config shigoku_domain shigoku_flags shigoku_thirdparty shigoku_idmap
    PRIVATE shigoku_download shigoku_resolve)
endif()

# ---------------------------------------------------------------------------
# shigoku_subprocess: run a helper program to completion (stdin fed from
# a buffer, stdout kept, stderr dropped, a wall-clock bound, the child always
# reaped). posix_spawnp + select; no curl, no TUI.
# ---------------------------------------------------------------------------
add_library(shigoku_subprocess STATIC src/subprocess.cpp src/clipboard.cpp)
target_include_directories(shigoku_subprocess PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_subprocess PUBLIC Threads::Threads)

# ---------------------------------------------------------------------------
# shigoku_senshi: senshi.live StreamProvider ABC implementation.
# cap_variant (HLS quality capping) rides shigoku_hls (parse_master_playlist +
# select_variant). senshi_oct.cpp is the stream hop through the site's player
# runtime under Node (shigoku_subprocess); Node itself is a runtime-only
# dependency, nothing here needs it at build time.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_senshi STATIC src/senshi.cpp src/senshi_oct.cpp)
  target_include_directories(shigoku_senshi PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_senshi
    PUBLIC shigoku_http shigoku_hls shigoku_crypto shigoku_domain shigoku_flags shigoku_thirdparty
           shigoku_subprocess)
endif()

# ---------------------------------------------------------------------------
# shigoku_anibd: epeng.animeapps.top StreamProvider — AniList-keyed,
# no search, catalog + apilink hop + player-page scrape. No crypto/proxy. The
# one new primitive is the URL origin/join helper via libcurl's CURLU API, so
# it links curl directly (not just transitively via http).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_anibd STATIC src/anibd.cpp)
  target_include_directories(shigoku_anibd PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_anibd
    PUBLIC shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku::curl)
endif()

# ---------------------------------------------------------------------------
# shigoku_megaplay: megaplay.buzz StreamProvider — MAL-keyed
# (senshi-shaped, no resolve changes), no search, no listing (mints a grid
# from a count hint). Two GETs (embed -> getSources), plus one more (the
# newclient.min.js script) the first time a process sees the getSources `enc`
# envelope (AES-256-CBC opened via shigoku_crypto). Its links carry
# decloak_segments=true, so playback routes through the P12 proxy (wired in
# player.cpp).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_megaplay STATIC src/megaplay.cpp)
  target_include_directories(shigoku_megaplay PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_megaplay
    PUBLIC shigoku_http shigoku_crypto shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_anidbapp: anidb.app StreamProvider — no canonical key (tier-C
# search binds it, detail-page ids give tier-A confidence), 5-stage HTML/JSON
# hop chain, no crypto. Its edge fingerprints the TLS ClientHello, so every
# fetch sets Request::fingerprint = Chrome (impersonate seam in http).
# Links hls for cap_variant (this provider caps its own quality).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_anidbapp STATIC src/anidbapp.cpp)
  target_include_directories(shigoku_anidbapp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_anidbapp
    PUBLIC shigoku_http shigoku_hls shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_hianime: hianime.at StreamProvider — no canonical key (tier-C
# search binds it), a 4-hop HTML/JSON scrape chain ending in a base64+XOR
# embed payload (shigoku_crypto for the base64; the XOR itself is a few lines,
# no libcrypto). No TLS fingerprinting, unlike anidbapp.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_hianime STATIC src/hianime.cpp)
  target_include_directories(shigoku_hianime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_hianime
    PUBLIC shigoku_http shigoku_crypto shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_animehub: 123animehub.cc StreamProvider — no canonical key (tier-C
# search binds it), an HTML/JSON scrape chain ending in a plain HLS master on
# the player host's CDN. No crypto, no fingerprinting; needs only http.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_animehub STATIC src/animehub.cpp)
  target_include_directories(shigoku_animehub PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_animehub
    PUBLIC shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_wasm: a bounded interpreter for small import-free WebAssembly
# modules (i32 integer/memory/control subset). std-only; reanime runs the
# embed's per-request key mixer through it.
# ---------------------------------------------------------------------------
add_library(shigoku_wasm STATIC src/wasm.cpp)
target_include_directories(shigoku_wasm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_wasm PUBLIC shigoku_flags)

# ---------------------------------------------------------------------------
# shigoku_reanime: reanime.cz StreamProvider on flixcloud.cc — AniList-keyed
# (tier A), no search, no listing. The embed's page data is unlocked with
# shigoku_wasm + shigoku_crypto (SHA-256, PBKDF2, AES-256-CBC); its links
# carry an Xor playlist cipher and an audio language, so playback routes
# through the loopback proxy.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_reanime STATIC src/reanime.cpp)
  target_include_directories(shigoku_reanime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_reanime
    PUBLIC shigoku_http shigoku_crypto shigoku_wasm shigoku_domain shigoku_flags
    shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_miruro: miruro.cx StreamProvider — tier-C search whose hits name
# their AniList and MAL ids. The site is SvelteKit: its load data is read out
# of the page's JavaScript value expressions (uneval). Streams sit on
# third-party hosts and are probed for a live master; links carry the stream
# host's Referer and Origin. Plain TLS first, the impersonate handshake on
# a 403.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_miruro STATIC src/miruro.cpp src/uneval.cpp)
  target_include_directories(shigoku_miruro PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_miruro
    PUBLIC shigoku_http shigoku_hls shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_anilibria: AniLibria (AniLiberty API v1) StreamProvider — no
# canonical key (the API carries no MAL/AniList ids; tier-C search binds it),
# pure JSON chain with DIRECT per-quality HLS urls in the release object. No
# crypto, no cloaking, no fingerprinting; needs only http.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_anilibria STATIC src/anilibria.cpp)
  target_include_directories(shigoku_anilibria PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_anilibria
    PUBLIC shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_idmap: the offline MyAnimeList <-> AniList anime id table (generated
# from the manami anime-offline-database, third_party/manami) + binary-search
# lookups. Pure data, no deps.
# ---------------------------------------------------------------------------
add_library(shigoku_idmap STATIC src/idmap.cpp third_party/manami/mal_anilist_map.cpp)
target_include_directories(shigoku_idmap PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_idmap PUBLIC shigoku_flags)

# ---------------------------------------------------------------------------
# shigoku_mal_catalog: MyAnimeList API v2 as the second catalog (search,
# Discover feed, by-id + recommendations) — pure URL builders and JSON ->
# Enrichment mappers in detail::, thin GET transport. Rows are bridged onto
# AniList ids through shigoku_idmap (synthetic negative id on a miss).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_mal_catalog STATIC src/mal_catalog.cpp)
  target_include_directories(shigoku_mal_catalog PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mal_catalog
    PUBLIC shigoku_http shigoku_domain shigoku_idmap shigoku_mal shigoku_flags
           shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_catalog: the catalog dispatcher — AniList first, MAL when AniList
# cannot answer (FailoverState latch + two Backends). The five AppDeps browse
# closures in main.cpp call through it.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_catalog STATIC src/catalog.cpp)
  target_include_directories(shigoku_catalog PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_catalog
    PUBLIC shigoku_anilist shigoku_mal_catalog shigoku_idmap shigoku_http shigoku_domain
           shigoku_flags shigoku_thirdparty)
endif()

# The manga libraries below (sources, flow, store, sync) serve shigoku-manga
# and its tests only; a command-line-only build without tests skips them.
if(WITH_TUI OR SHIGOKU_BUILD_TESTS)
# ---------------------------------------------------------------------------
# shigoku_manga_util: the helpers every manga source shares (url_encode,
# filename_safe, chapter ordering and dedupe, html_unescape, trim). Pure, on
# model.hpp alone; each source links it rather than a sibling source.
# ---------------------------------------------------------------------------
add_library(shigoku_manga_util STATIC src/manga/util.cpp)
target_include_directories(shigoku_manga_util PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_manga_util PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_mangadex: the manga app's MangaDex source — pure parsers +
# URL builders in detail:: (offline golden tests over committed fixtures) +
# a small blocking transport. Shape follows the anime provider pattern.
# JSON via the header-only thirdparty; needs only http.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_mangadex STATIC src/manga/mangadex.cpp)
  target_include_directories(shigoku_mangadex PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mangadex
    PUBLIC shigoku_manga_util shigoku_http shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_weebcentral: the WeebCentral source — string-scan
# parsers over the site's HTMX fragments (offline golden tests over committed
# fixtures) + a small blocking transport with CF-challenge detection.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_weebcentral STATIC src/manga/weebcentral.cpp)
  target_include_directories(shigoku_weebcentral PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_weebcentral
    PUBLIC shigoku_manga_util shigoku_http shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_dynasty: the Dynasty Reader source — two JSON
# parsers over the site's Rails .json endpoints plus one string-scan HTML
# parser (search has no JSON twin) + a small blocking transport.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_dynasty STATIC src/manga/dynasty.cpp)
  target_include_directories(shigoku_dynasty PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_dynasty
    PUBLIC shigoku_manga_util shigoku_http shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_nhentai: the nhentai source — three JSON parsers
# over the v2 FastAPI (search/cdn/gallery) + a blocking transport with the
# adaptive TLS-fingerprint posture (plain first, sticky Chrome escalation on
# 403 through the impersonate seam). nsfw() true: the `nsfw_sources`
# config gate (default off) keeps it invisible until the user opts in.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_nhentai STATIC src/manga/nhentai.cpp)
  target_include_directories(shigoku_nhentai PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_nhentai
    PUBLIC shigoku_manga_util shigoku_http shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_hentainexus: the HentaiNexus source — three string-scan HTML
# parsers, the reader page list's decipher (base64 via shigoku_crypto), and
# a small blocking transport. nsfw() true, like nhentai.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_hentainexus STATIC src/manga/hentainexus.cpp)
  target_include_directories(shigoku_hentainexus PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_hentainexus
    PUBLIC shigoku_manga_util shigoku_http shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_crypto)
endif()

# ---------------------------------------------------------------------------
# shigoku_mangahub: the MangaHub source — GraphQL over the impersonate seam
# (the API edge refuses a plain TLS handshake), plain image/cover GETs.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_mangahub STATIC src/manga/mangahub.cpp)
  target_include_directories(shigoku_mangahub PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mangahub
    PUBLIC shigoku_manga_util shigoku_http shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_manga_flow: the read flow's mechanism half —
# chapter fetch-to-cache (pages.cpp: fetch_to_sink + .part/.complete + node
# rotation), the ViewerBackend seam (viewer.cpp: argv table + spawn/wait),
# and config-lite (mconfig.cpp). No TUI dependency: testable headless.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_manga_flow STATIC
    src/manga/pages.cpp src/manga/viewer.cpp src/manga/mconfig.cpp)
  target_include_directories(shigoku_manga_flow PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_manga_flow
    PUBLIC shigoku_mangadex shigoku_http shigoku_flags shigoku_thirdparty)
endif()

# ---------------------------------------------------------------------------
# shigoku_mstore: manga.db — the library, persistent read progress,
# and the chapter cache the offline-first read flow leans on. Own
# schema, own ladder, own error type; it shares nothing with the anime store
# but the discipline (atomic ladder, no silent-NULL binds). A leaf on
# model.hpp + sqlite3 — no curl, no tui, no http.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_mstore STATIC src/manga/mstore.cpp)
  target_include_directories(shigoku_mstore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_mstore
    PUBLIC shigoku_flags shigoku_thirdparty
    PRIVATE shigoku::sqlite3)
endif()

# ---------------------------------------------------------------------------
# shigoku_manga_sync: the AniList progress push — the pure
# floor/guard rules plus the two list calls behind them. Not a reuse of
# shigoku_sync: that module drains the ANIME store's dirty set, this one moves
# one entry on a mark-read (msync.hpp's header comment has the full why).
# Gated on curl AND sqlite3 because shigoku_anilist is (it links shigoku_store
# for RemoteEntry/ListEntry).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_manga_sync STATIC src/manga/msync.cpp src/manga/msimilar.cpp)
  target_include_directories(shigoku_manga_sync PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_manga_sync
    PUBLIC shigoku_anilist shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty)
endif()
endif()  # WITH_TUI OR SHIGOKU_BUILD_TESTS

# ---------------------------------------------------------------------------
# shigoku_crypto: AES-256-GCM + base64 over OpenSSL's libcrypto, for providers
# whose playlists arrive encrypted (senshi). libcrypto is a hard requirement
# alongside curl (which already pulls it in on every target this port cares
# about); the linking lives here and nowhere else.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  add_library(shigoku_crypto STATIC src/crypto.cpp)
  target_include_directories(shigoku_crypto PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_crypto
    PUBLIC shigoku_flags shigoku_thirdparty
    PRIVATE OpenSSL::Crypto)
endif()

# ---------------------------------------------------------------------------
# shigoku_picker: the command line's selector seam — the numbered prompt's
# rows, and an fzf-compatible picker (fzf, fzf++) spawned with them on stdin.
# A leaf (posix_spawn + pipes, no curl); only the shigoku binary links it.
# ---------------------------------------------------------------------------
add_library(shigoku_picker STATIC src/picker.cpp)
target_include_directories(shigoku_picker PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_picker PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_nonce: 128-bit hex nonce from /dev/urandom (nonce.rs). A leaf
# (std-only). Used for the de-cloak proxy's per-playback token (ROD-447).
# ---------------------------------------------------------------------------
add_library(shigoku_nonce STATIC src/nonce.cpp)
target_include_directories(shigoku_nonce PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_nonce PUBLIC shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_hls: join_url, parse_master_playlist,
# select_variant (providers/hls.rs). String-based join (NOT CURLU — it must
# not normalize ./ and ../), so it needs no curl; depends on domain for
# is_absolute_url/Quality/StreamLink.
# ---------------------------------------------------------------------------
add_library(shigoku_hls STATIC src/hls.cpp)
target_include_directories(shigoku_hls PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_hls PUBLIC shigoku_domain shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_proxy: localhost HLS de-cloaking reverse proxy. Binds
# 127.0.0.1:0, rewrites playlists to tokened loopback refs, byte-strips segment
# decoy prefixes to the first TS sync. fetch_upstream follows redirects by hand
# so every hop re-passes the SSRF guard (hence http); it links curl directly
# for the 32 MiB / identity / manual-redirect fetch the provider client lacks.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_proxy STATIC src/proxy.cpp)
  target_include_directories(shigoku_proxy PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_proxy
    PUBLIC shigoku_domain shigoku_crypto shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_http shigoku_hls shigoku_nonce Threads::Threads shigoku::curl)
endif()

# ---------------------------------------------------------------------------
# shigoku_ladder: a resolved stream's master playlist read the way its player
# reads it (through the proxy when the link is relayed), and a rung taken off
# it — the video variant plus its separate audio rendition. Shared by the
# download core (the transfer and the offer) and the player (capped playback).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_ladder STATIC src/ladder.cpp)
  target_include_directories(shigoku_ladder PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_ladder
    PUBLIC shigoku_http shigoku_hls shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_proxy)
endif()

# ---------------------------------------------------------------------------
# shigoku_player: mpv posix_spawnp + push-based JSON IPC + retry law.
# Pure argv builder + resume rule; the play() path spawns mpv and guards the stream url
# via the fetch guard (hence the http dep). Engages the de-cloak proxy for a flagged
# StreamLink (else a pass-through). JSON via the nlohmann header (IPC line parsing).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_player STATIC src/player.cpp)
  target_include_directories(shigoku_player PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_player
    PUBLIC shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_http shigoku_proxy shigoku_ladder Threads::Threads shigoku_atomic)
endif()

# ---------------------------------------------------------------------------
# shigoku_aniskip: AniSkip OP/ED fetch -> skip.lua + mpv
# --script-opts, keyed on MAL id + numeric episode. Best-effort throughout: any
# failure collapses to plain play, never a hard error. Falls back to a Jikan
# title lookup when enrichment carries no MAL id. Needs shigoku_player
# only for the SkipScript{path,opts} return type.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL)
  add_library(shigoku_aniskip STATIC src/aniskip.cpp)
  target_include_directories(shigoku_aniskip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_aniskip
    PUBLIC shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_http shigoku_player)
endif()

# ---------------------------------------------------------------------------
# shigoku_store: SQLite persistence on the key shapes. Resume
# rule + progress ratchet + watched marks; migration v1 = show + episode_
# progress. Links domain (for the thresholds/ListStatus/label sort) + sqlite3
# ONLY — never http/provider/tui — so the store stays a leaf the render core
# provably cannot reach (the shigoku_tui_render link graph excludes it).
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_SQLITE3)
  add_library(shigoku_store STATIC src/store.cpp)
  target_include_directories(shigoku_store PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(shigoku_store
    PUBLIC shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku::sqlite3)
endif()

# ---------------------------------------------------------------------------
# shigoku_resolve: the pure headless resolve engine + Tier-B/C scorer.
# ---------------------------------------------------------------------------
add_library(shigoku_resolve STATIC
  src/resolve.cpp
  src/resolver.cpp
)
target_include_directories(shigoku_resolve PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_resolve PUBLIC shigoku_domain shigoku_flags shigoku_thirdparty)

# ---------------------------------------------------------------------------
# shigoku_tui_render: cells/term/input/toast/theme/queue/workers +
# views.cpp (the pure browse/detail/grid render). Depends
# ONLY on domain + threads — NEVER http/provider/sqlite — so `draw`/`views`
# provably have no network/store reachable from the render path (enforced by
# THIS target's link graph; app.cpp, which spawns real workers, is deliberately
# a separate target below so that guarantee stays checkable).
# ---------------------------------------------------------------------------
if(WITH_TUI)
add_library(shigoku_tui_render STATIC
  src/tui/cells.cpp
  src/tui/layout.cpp
  src/tui/term.cpp
  src/tui/input.cpp
  src/tui/toast.cpp
  src/tui/views.cpp
  src/tui/character_page.cpp
  # Render-side: the pure Kitty + OSC 1337 emitters, cover geometry,
  # and the startup terminal probe. All terminal/pure — NO curl — so they stay
  # in the purity core (covers.cpp, which fetches, is in the curl-gated
  # shigoku_tui).
  src/tui/kitty.cpp
  src/tui/iterm.cpp
  # The third backend: the SIXEL emitter and the string-backed FILE* its
  # vendored encoder writes through.
  src/tui/sixel.cpp
  src/tui/memstream_compat.cpp
  src/tui/cover_geom.cpp
  src/tui/cover_probe.cpp
  # Discover card-grid pure state + geometry + glyphs (no store/curl — the
  # store-touching on_feed lives in discover_feed.cpp in shigoku_tui below).
  src/tui/discover.cpp
  # Reusable url-keyed multi-cover pool (coordinator + render
  # store) — pure, no curl/store, so it lives in the render core too.
  src/tui/cover_pool.cpp
  # Settings view state (row model, cycling, edit mode) — pure, no
  # curl/store, mutates only a Config (shigoku_config) passed by reference.
  src/tui/settings.cpp
  # AniList connect modal render — pure, no curl; the
  # live OAuth flow (loopback worker, complete_login) is curl-gated in
  # shigoku_tui below, same split as covers.cpp/kitty.cpp.
  src/tui/connect.cpp
  # Discover filter overlay (state + render) — pure, no curl; the
  # GenreCollection fetch worker spawn lives in app.cpp (shigoku_tui below),
  # same split as connect.cpp/settings.cpp.
  src/tui/discover_filters.cpp
  # The download queue's state machine, the picker modal and the Transfers
  # view — pure state and render; the workers and the disk scan are app.cpp's.
  src/tui/transfers.cpp
)
target_include_directories(shigoku_tui_render PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(shigoku_tui_render
  PUBLIC shigoku_domain shigoku_config shigoku_auth shigoku_flags shigoku_thirdparty
  PRIVATE Threads::Threads shigoku_atomic shigoku_sixel_sayaka)
endif()  # WITH_TUI

# ---------------------------------------------------------------------------
# shigoku_tui: app.cpp — tick()/on_key()/run(), the event loop and
# the worker spawns (search/episodes/play). Needs anilist+senshi+player+http
# (curl) to actually fetch, so this target — unlike shigoku_tui_render above —
# is gated on SHIGOKU_HAVE_CURL like every other network-touching module.
# ---------------------------------------------------------------------------
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  if(WITH_TUI)
  # app.cpp (event loop + cover wiring) + covers.cpp (the fetch/decode/resize
  # pipeline — curl-dependent, so it lives here, not in the render core).
  # Also links the P9 store (checkpoint/resume/watched marks from the event
  # loop). app.hpp only forward-declares Store (a pointer in AppDeps), so the
  # render core stays off the sqlite link graph; app.cpp is the only TU that
  # includes store.hpp.
  add_library(shigoku_tui STATIC
    src/tui/app.cpp
    src/tui/app_workers.cpp        # the detached workers app.cpp spawns.
    src/tui/app_draw.cpp           # draw(): the chrome and the cover placement bytes.
    src/tui/covers.cpp
    src/tui/discover_feed.cpp      # P17: DiscoverState::on_feed (upserts catalog_cache).
    src/tui/resolve_transport.cpp  # P15: the resolve walk transport (episodes.rs).
    src/tui/prewarm.cpp)           # P15: the eager sibling-provider warm walk.
  target_include_directories(shigoku_tui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # app.cpp is the tree's second-biggest TU — same 1GB-box OOM cliff (and
    # same knob) as the app_tests target below.
    target_compile_options(shigoku_tui PRIVATE
      --param=ggc-min-expand=10 --param=ggc-min-heapsize=32768)
  endif()
  target_link_libraries(shigoku_tui
    PUBLIC shigoku_tui_render shigoku_domain shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_anilist shigoku_player shigoku_aniskip shigoku_http shigoku_store
            shigoku_resolve shigoku_login shigoku_loopback shigoku_mal_login shigoku_mal_loopback
            shigoku_sync shigoku_mal_mirror shigoku_updatecheck shigoku_download
            shigoku_webp_decode shigoku_avif_decode Threads::Threads shigoku_atomic)

  # --- shigoku-manga: the manga companion app -------------
  # Second executable, same tree, shared static libs (ANALYSIS §4c). mapp.cpp
  # links the pure render core + the MangaDex source; covers.cpp comes from
  # shigoku_tui via selective object pull (mapp references only Covers/
  # make_http_fetch — the anime app.cpp object never links in). Rename knob:
  # SHIGOKU_MANGA_BIN.
  set(SHIGOKU_MANGA_BIN "shigoku-manga" CACHE STRING
      "Output name of the manga companion binary")
  add_library(shigoku_manga_app STATIC src/manga/mapp.cpp)
  target_include_directories(shigoku_manga_app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  # shigoku_mstore is PUBLIC: mapp.hpp carries MangaStore*/LibraryEntry in its
  # state, so every consumer compiles against manga.db's headers (they stay
  # sqlite-free — the C handle lives only in mstore.cpp).
  # shigoku_auth is PUBLIC for the same reason as shigoku_mstore: mapp.hpp
  # carries the Auth record in its state. The AniList transport (msync) and the
  # OAuth halves (login/loopback) are mapp.cpp's business alone.
  target_link_libraries(shigoku_manga_app
    PUBLIC shigoku_tui_render shigoku_mangadex shigoku_manga_flow shigoku_mstore
           shigoku_auth shigoku_flags shigoku_thirdparty
    PRIVATE shigoku_tui shigoku_http shigoku_manga_sync shigoku_login shigoku_loopback
            Threads::Threads shigoku_atomic)

  add_executable(shigoku_manga_bin src/manga/main.cpp)
  set_target_properties(shigoku_manga_bin PROPERTIES OUTPUT_NAME ${SHIGOKU_MANGA_BIN})
  target_compile_definitions(shigoku_manga_bin PRIVATE SHIGOKU_VERSION="${PROJECT_VERSION}")
  target_link_libraries(shigoku_manga_bin PRIVATE
    shigoku_manga_app shigoku_tui shigoku_paths shigoku_http shigoku_mangadex
    shigoku_weebcentral shigoku_dynasty shigoku_nhentai shigoku_hentainexus
    shigoku_mangahub shigoku_manga_flow shigoku_mstore shigoku_manga_sync shigoku_auth
    shigoku_login shigoku_loopback shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)

  # drive-tui (demo binary): bars, animating spinner, key echo, live
  # resize reflow, q/Ctrl-C restore.
  add_executable(drive_tui src/tui/drive_tui.cpp)
  target_link_libraries(drive_tui PRIVATE
    shigoku_tui shigoku_domain shigoku_flags shigoku_thirdparty
    Threads::Threads shigoku_atomic)
  endif()  # WITH_TUI

  # shigoku (P7/P9): the real app — paths -> http client -> senshi -> registry
  # -> store -> tui::run. The §0 acceptance script binary. main.cpp uses the
  # store directly (opens the DB), so link it explicitly (not just transitively).
  add_executable(shigoku src/main.cpp)
  # P27: main.cpp now dispatches the CLI surface, so it calls login/loopback/
  # sync/anilist/player/aniskip directly (the headless paths) in addition to
  # tui::run. SHIGOKU_VERSION feeds the `--version` line (project(VERSION …)).
  target_compile_definitions(shigoku PRIVATE SHIGOKU_VERSION="${PROJECT_VERSION}")
  # WITH_TUI feeds main.cpp's #if: OFF drops the interface bootstrap (and the
  # shigoku_tui link), so the bare invocation prints usage instead.
  target_compile_definitions(shigoku PRIVATE SHIGOKU_WITH_TUI=$<BOOL:${WITH_TUI}>)
  if(WITH_TUI)
    target_link_libraries(shigoku PRIVATE shigoku_tui)
  endif()
  target_link_libraries(shigoku PRIVATE
    shigoku_picker shigoku_megaplay shigoku_senshi shigoku_anibd shigoku_anidbapp
    shigoku_anilibria shigoku_hianime shigoku_animehub shigoku_reanime shigoku_miruro
    shigoku_http shigoku_store shigoku_cli shigoku_anilist shigoku_catalog
    shigoku_mal_catalog shigoku_idmap shigoku_login
    shigoku_loopback shigoku_mal_login shigoku_mal_loopback
    shigoku_sync shigoku_mal_mirror shigoku_auth shigoku_player shigoku_aniskip
    shigoku_updatecheck shigoku_semver shigoku_download
    shigoku_domain shigoku_paths shigoku_config shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
endif()

# ---------------------------------------------------------------------------
# shigoku-view: the SDL micro-viewer. Independent of curl AND
# sqlite (it decodes local files with vendored stb, plus libwebp when
# WITH_WEBP is on) — so it lives OUTSIDE the tui block's
# HAVE_CURL/HAVE_SQLITE3 guard. Two pieces:
#   - viewer_tests: the PURE pager core (pager.cpp), NO SDL — always built and
#     ctest-registered.
#   - shigoku-view binary: gated on SDL via pkg-config, auto-off with a status
#     line (never a hard configure error, per the plan). SDL2 default;
#     -DVIEWER_SDL3=ON selects SDL3. Rename knob: SHIGOKU_VIEW_BIN.
# ---------------------------------------------------------------------------
if(SHIGOKU_BUILD_TESTS)
add_executable(viewer_tests tests/viewer_tests.cpp src/view/pager.cpp src/view/docsrc.cpp
  src/view/archive_names.cpp)
target_include_directories(viewer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(viewer_tests PRIVATE
  shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
add_test(NAME viewer_tests COMMAND viewer_tests)
endif()

set(SHIGOKU_VIEW_BIN "shigoku-view" CACHE STRING "Output name of the manga viewer binary")
option(WITH_VIEWER "Build the shigoku-view binary (needs SDL2/SDL3 via pkg-config)" ON)
option(VIEWER_SDL3 "Build shigoku-view against SDL3 instead of SDL2" OFF)
if(WITH_VIEWER AND PkgConfig_FOUND)
  if(VIEWER_SDL3)
    pkg_check_modules(SDLX IMPORTED_TARGET sdl3)
  else()
    pkg_check_modules(SDLX IMPORTED_TARGET sdl2)
  endif()
  if(SDLX_FOUND)
    set(SHIGOKU_VIEW_SRC src/view/main.cpp src/view/sdl_compat.cpp src/view/pager.cpp
        src/view/docsrc.cpp)
    # macOS: SDL's own "Toggle Full Screen" menu item is wired to a 10.7-only
    # NSWindow selector, so it is greyed out on the systems this port cares
    # about. mac_menu.mm takes that item over and adds the zoom items; it is
    # AppKit-only (no SDL), hence its own ObjC++ TU.
    if(APPLE)
      enable_language(OBJCXX)
      list(APPEND SHIGOKU_VIEW_SRC src/view/mac_menu.mm)
    endif()
    add_executable(shigoku_view_bin ${SHIGOKU_VIEW_SRC})
    set_target_properties(shigoku_view_bin PROPERTIES OUTPUT_NAME ${SHIGOKU_VIEW_BIN})
    target_include_directories(shigoku_view_bin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(shigoku_view_bin PRIVATE
      PkgConfig::SDLX shigoku_webp_decode shigoku_avif_decode shigoku_flags shigoku_thirdparty
      Threads::Threads shigoku_atomic)
    if(APPLE)
      target_link_libraries(shigoku_view_bin PRIVATE "-framework Cocoa")
      # The ObjC++ TU needs nothing past C++17 (enum class + a function
      # pointer), and pinning it there keeps the ObjC++ front end off whatever
      # the C++23 setting above would demand of it.
      set_target_properties(shigoku_view_bin PROPERTIES
        OBJCXX_STANDARD 17 OBJCXX_STANDARD_REQUIRED ON OBJCXX_EXTENSIONS OFF)
    endif()
    if(VIEWER_SDL3)
      target_compile_definitions(shigoku_view_bin PRIVATE VIEWER_SDL3)
    endif()
  else()
    message(STATUS "shigoku-view: SDL not found via pkg-config — skipping the "
                   "binary (viewer_tests still built). `source scripts/env.sh` "
                   "or install SDL2 to enable it.")
  endif()
elseif(WITH_VIEWER)
  message(STATUS "shigoku-view: pkg-config unavailable — skipping the binary "
                 "(viewer_tests still built).")
endif()

# ---------------------------------------------------------------------------
# libmupdf for shigoku-view: PDF/EPUB/FB2/XPS documents. Optional, the
# WITH_WEBP posture (default ON, auto-off with a STATUS line when the library
# is not found, -DWITH_MUPDF=OFF forces it off). Three consumers, all below:
# the selftest, mupdf_tests and the viewer's own document arm.
#
# Detection is a ladder, not a lookup, because mupdf's packaging varies more
# than its API: Debian ships a static libmupdf.a whose pkg-config file
# understates the libraries it needs (and names a freetype2.pc that need not
# exist), MacPorts ships one shared dylib and no .pc at all, upstream builds
# either. So: locate the headers and the library (pkg-config first, then
# find_path/find_library), collect whatever companion libraries exist, and try
# candidate link sets in order until one links a program that registers all
# document handlers — the strongest link test there is, since the handlers
# pull in the JavaScript, HTML and codec dependencies.
# ---------------------------------------------------------------------------
option(WITH_MUPDF "Read PDF/EPUB/FB2/XPS in shigoku-view via libmupdf (auto-off if not found)" ON)

# shigoku_find_mupdf(): sets SHIGOKU_HAVE_MUPDF (and SHIGOKU_MUPDF_RUNG, the
# candidate that linked) in the caller's scope; when found, defines the
# shigoku::mupdf interface target carrying the include dir (SYSTEM, so the
# library's headers are not held to our warning set), the winning link set and
# the HAVE_MUPDF definition. Probe results are cached per candidate
# (SHIGOKU_MUPDF_LINK_*): after moving mupdf, reconfigure in a fresh build dir
# or pass -U 'SHIGOKU_MUPDF_*'.
function(shigoku_find_mupdf)
  set(SHIGOKU_HAVE_MUPDF OFF PARENT_SCOPE)
  set(_inc "")
  set(_lib "")
  set(_pc_static "")
  set(_hints "")
  if(PkgConfig_FOUND)
    pkg_check_modules(MUPDF QUIET mupdf)
  endif()
  if(MUPDF_FOUND)
    set(_inc ${MUPDF_INCLUDE_DIRS})
    set(_lib ${MUPDF_LINK_LIBRARIES})
    set(_hints ${MUPDF_LIBRARY_DIRS} ${MUPDF_STATIC_LIBRARY_DIRS})
    # The static variant carries Libs.private — needed when libmupdf is a .a,
    # harmless extra names when it is shared. CMake resolves only the
    # non-static -l names to paths, so resolve the static ones here: a path
    # gives the linked binary a build rpath into a staged prefix, which a bare
    # -l cannot; names nothing locates pass through for the linker's own
    # search.
    set(_pc_static "")
    foreach(_flag IN LISTS MUPDF_STATIC_LDFLAGS)
      if(_flag MATCHES "^-l(.+)$")
        set(_name "${CMAKE_MATCH_1}")
        find_library(SHIGOKU_MUPDF_PC_${_name} NAMES ${_name} HINTS ${_hints})
        if(SHIGOKU_MUPDF_PC_${_name})
          list(APPEND _pc_static ${SHIGOKU_MUPDF_PC_${_name}})
        else()
          list(APPEND _pc_static ${_flag})
        endif()
      else()
        list(APPEND _pc_static ${_flag})
      endif()
    endforeach()
    list(APPEND _pc_static ${MUPDF_STATIC_LDFLAGS_OTHER})
  else()
    find_path(MUPDF_INCLUDE_DIR mupdf/fitz.h)
    find_library(MUPDF_LIBRARY NAMES mupdf)
    if(NOT MUPDF_INCLUDE_DIR OR NOT MUPDF_LIBRARY)
      message(STATUS "shigoku-view: libmupdf not found — PDF/EPUB support off "
                     "(install libmupdf-dev / the mupdf port, or -DWITH_MUPDF=OFF "
                     "to silence this).")
      return()
    endif()
    set(_inc ${MUPDF_INCLUDE_DIR})
    set(_lib ${MUPDF_LIBRARY})
    get_filename_component(_hints "${MUPDF_LIBRARY}" DIRECTORY)
  endif()
  if(CMAKE_LIBRARY_ARCHITECTURE)
    set(_arch_hints "")
    foreach(_d IN LISTS _hints)
      list(APPEND _arch_hints "${_d}/${CMAKE_LIBRARY_ARCHITECTURE}")
    endforeach()
    list(APPEND _hints ${_arch_hints})
  endif()

  # Companion libraries a static libmupdf may need, by the names distros use.
  # Absent ones are simply not candidates: the list is the data, there is no
  # branch per distro. mupdf-third is upstream's own bundle and gets its own
  # rungs.
  set(_third "")
  find_library(SHIGOKU_MUPDF_DEP_third NAMES mupdf-third HINTS ${_hints})
  if(SHIGOKU_MUPDF_DEP_third)
    set(_third ${SHIGOKU_MUPDF_DEP_third})
  endif()
  set(_companions "")
  foreach(_name mujs gumbo openjp2 jbig2dec jpeg freetype harfbuzz lcms2 z)
    find_library(SHIGOKU_MUPDF_DEP_${_name} NAMES ${_name} HINTS ${_hints})
    if(SHIGOKU_MUPDF_DEP_${_name})
      list(APPEND _companions ${SHIGOKU_MUPDF_DEP_${_name}})
    endif()
  endforeach()
  list(APPEND _companions m)

  # The rungs, in order. pc / pc_plus exist only when a .pc was found; third /
  # third_sys only when libmupdf-third exists; bare is the shared-library
  # case (one dylib that links alone); sys is a static lib plus the system
  # companions.
  set(_rungs "")
  if(_pc_static)
    list(APPEND _rungs pc pc_plus)
  endif()
  list(APPEND _rungs bare)
  if(_third)
    list(APPEND _rungs third third_sys)
  endif()
  list(APPEND _rungs sys)

  include(CheckCXXSourceCompiles)
  set(_probe_src "
#include <mupdf/fitz.h>
int main() {
  fz_context* ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
  if (ctx == nullptr) return 1;
  fz_register_document_handlers(ctx);
  fz_drop_context(ctx);
  return 0;
}
")
  set(_winner "")
  set(_winner_libs "")
  foreach(_r IN LISTS _rungs)
    if(_r STREQUAL "pc")
      set(_libs ${_pc_static})
    elseif(_r STREQUAL "pc_plus")
      set(_libs ${_pc_static} ${_third} ${_companions})
    elseif(_r STREQUAL "bare")
      set(_libs ${_lib})
    elseif(_r STREQUAL "third")
      set(_libs ${_lib} ${_third})
    elseif(_r STREQUAL "third_sys")
      set(_libs ${_lib} ${_third} ${_companions})
    else()
      set(_libs ${_lib} ${_companions})
    endif()
    set(CMAKE_REQUIRED_INCLUDES ${_inc})
    set(CMAKE_REQUIRED_LIBRARIES ${_libs})
    set(CMAKE_REQUIRED_QUIET ON)
    check_cxx_source_compiles("${_probe_src}" SHIGOKU_MUPDF_LINK_${_r})
    if(SHIGOKU_MUPDF_LINK_${_r})
      set(_winner ${_r})
      set(_winner_libs ${_libs})
      break()
    endif()
  endforeach()
  if(NOT _winner)
    message(STATUS "shigoku-view: libmupdf found (${_lib}) but no candidate link "
                   "set links a program against it — PDF/EPUB support off. The "
                   "failing link lines are in CMakeFiles/CMakeConfigureLog.yaml; "
                   "-DWITH_MUPDF=OFF silences this.")
    return()
  endif()

  add_library(shigoku_mupdf INTERFACE)
  target_include_directories(shigoku_mupdf SYSTEM INTERFACE ${_inc})
  target_link_libraries(shigoku_mupdf INTERFACE ${_winner_libs})
  target_compile_definitions(shigoku_mupdf INTERFACE HAVE_MUPDF)
  add_library(shigoku::mupdf ALIAS shigoku_mupdf)
  set(SHIGOKU_HAVE_MUPDF ON PARENT_SCOPE)
  set(SHIGOKU_MUPDF_RUNG ${_winner} PARENT_SCOPE)
  message(STATUS "shigoku-view: libmupdf found, link set '${_winner}' (${_inc})")
endfunction()

set(SHIGOKU_HAVE_MUPDF OFF)
if(WITH_VIEWER AND WITH_MUPDF)
  shigoku_find_mupdf()
endif()

# mupdf_selftest: the run-time half of the probe above. Configure proved that
# a link set links; this proves the linked library loads and works — opens
# a document, counts its pages, renders the first one. Registered with ctest on
# the committed two-page PDF fixture.
if(SHIGOKU_HAVE_MUPDF)
  add_executable(mupdf_selftest src/view/mupdf_selftest.cpp)
  target_link_libraries(mupdf_selftest PRIVATE
    shigoku::mupdf shigoku_flags Threads::Threads shigoku_atomic)
  if(SHIGOKU_BUILD_TESTS)
    add_test(NAME mupdf_selftest
      COMMAND mupdf_selftest "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/docs/two_pages.pdf")
  endif()

  # The viewer itself: MupdfSource behind main.cpp's document arm. HAVE_MUPDF
  # travels with the interface target, so main.cpp's #ifdef is true exactly
  # when the source is compiled in. No target when SDL was not found — the
  # document path is the viewer's, and there is no viewer.
  if(TARGET shigoku_view_bin)
    target_sources(shigoku_view_bin PRIVATE src/view/mupdf_source.cpp)
    target_link_libraries(shigoku_view_bin PRIVATE shigoku::mupdf)
  endif()

  # mupdf_tests: MupdfSource against the committed document fixtures — page
  # geometry, flat-fill pixels, the reflow relayout and the bookmark remap,
  # and the error taxonomy. Links the pure core too (pager + docsrc), so the
  # resize flow is exercised through the real seam rather than a fake. Only
  # this test binary and the selftest touch libmupdf; a -DWITH_MUPDF=OFF
  # build simply has neither.
  if(SHIGOKU_BUILD_TESTS)
    add_executable(mupdf_tests tests/mupdf_tests.cpp src/view/mupdf_source.cpp
      src/view/docsrc.cpp src/view/pager.cpp)
    target_include_directories(mupdf_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(mupdf_tests PRIVATE
      SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    target_link_libraries(mupdf_tests PRIVATE
      shigoku::mupdf shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
    add_test(NAME mupdf_tests COMMAND mupdf_tests)
  endif()
endif()

# ---------------------------------------------------------------------------
# libarchive for shigoku-view: CBZ/CBR/CBT comic
# archives, extracted once into the existing image pager (archive_source.cpp
# — main.cpp never touches libarchive directly). Optional, the WITH_WEBP
# posture (default ON, auto-off with a STATUS line when the library is not
# found, -DWITH_LIBARCHIVE=OFF forces it off).
#
# Detection: pkg-config first (Ubuntu and MacPorts both ship libarchive.pc)
# else find_path/find_library PAIRED FROM THE SAME PREFIX — macOS ships
# a headerless /usr/lib/libarchive.dylib, and pairing by prefix keeps
# MacPorts' own headers with MacPorts' own lib rather than that system one.
# A link probe (archive_read_new + archive_read_support_format_all) also
# floors the version at 3.4.0 (RAR5) via ARCHIVE_VERSION_NUMBER — the
# strongest and only real test, the same reasoning as the mupdf ladder above.
# ---------------------------------------------------------------------------
option(WITH_LIBARCHIVE "Read CBZ/CBR/CBT comic archives in shigoku-view via libarchive (auto-off if not found)" ON)

set(SHIGOKU_HAVE_LIBARCHIVE OFF)
if(WITH_VIEWER AND WITH_LIBARCHIVE)
  set(_la_inc "")
  set(_la_lib "")
  if(PkgConfig_FOUND)
    pkg_check_modules(LIBARCHIVE QUIET libarchive)
  endif()
  if(LIBARCHIVE_FOUND)
    set(_la_inc ${LIBARCHIVE_INCLUDE_DIRS})
    set(_la_lib ${LIBARCHIVE_LINK_LIBRARIES})
  else()
    find_path(LIBARCHIVE_INCLUDE_DIR archive.h)
    if(LIBARCHIVE_INCLUDE_DIR)
      get_filename_component(_la_prefix "${LIBARCHIVE_INCLUDE_DIR}" DIRECTORY)
      set(_la_hints "${_la_prefix}/lib")
      if(CMAKE_LIBRARY_ARCHITECTURE)
        list(APPEND _la_hints "${_la_prefix}/lib/${CMAKE_LIBRARY_ARCHITECTURE}")
      endif()
      find_library(LIBARCHIVE_LIBRARY NAMES archive HINTS ${_la_hints} NO_DEFAULT_PATH)
    endif()
    if(LIBARCHIVE_INCLUDE_DIR AND LIBARCHIVE_LIBRARY)
      set(_la_inc ${LIBARCHIVE_INCLUDE_DIR})
      set(_la_lib ${LIBARCHIVE_LIBRARY})
    endif()
  endif()

  if(_la_inc AND _la_lib)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES ${_la_inc})
    set(CMAKE_REQUIRED_LIBRARIES ${_la_lib})
    set(CMAKE_REQUIRED_QUIET ON)
    check_cxx_source_compiles("
#include <archive.h>
#include <archive_entry.h>
#if ARCHIVE_VERSION_NUMBER < 3004000
#error libarchive too old, need 3.4.0+ for RAR5
#endif
int main() {
  struct archive* a = archive_read_new();
  if (a == nullptr) return 1;
  archive_read_support_format_all(a);
  archive_read_free(a);
  return 0;
}
" SHIGOKU_LIBARCHIVE_LINKS)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
    unset(CMAKE_REQUIRED_QUIET)
    if(SHIGOKU_LIBARCHIVE_LINKS)
      add_library(shigoku_libarchive INTERFACE)
      target_include_directories(shigoku_libarchive SYSTEM INTERFACE ${_la_inc})
      target_link_libraries(shigoku_libarchive INTERFACE ${_la_lib})
      target_compile_definitions(shigoku_libarchive INTERFACE HAVE_LIBARCHIVE)
      add_library(shigoku::libarchive ALIAS shigoku_libarchive)
      set(SHIGOKU_HAVE_LIBARCHIVE ON)
      message(STATUS "shigoku-view: libarchive found (${_la_inc}) — CBZ/CBR/CBT support on")
    else()
      message(STATUS "shigoku-view: libarchive found but too old (need 3.4.0+) or fails "
                     "to link — comic archive support off. The failing link line is in "
                     "CMakeFiles/CMakeConfigureLog.yaml; -DWITH_LIBARCHIVE=OFF silences this.")
    endif()
  else()
    message(STATUS "shigoku-view: libarchive not found — comic archive support off "
                   "(install libarchive-dev / the libarchive port, or -DWITH_LIBARCHIVE=OFF "
                   "to silence this).")
  endif()
endif()

if(SHIGOKU_HAVE_LIBARCHIVE)
  # The viewer itself: ArchiveSource behind main.cpp's Archive arm. No target
  # when SDL was not found — same reasoning as the mupdf wiring above.
  if(TARGET shigoku_view_bin)
    target_sources(shigoku_view_bin PRIVATE src/view/archive_source.cpp
      src/view/archive_names.cpp)
    target_link_libraries(shigoku_view_bin PRIVATE shigoku::libarchive)
  endif()

  # archive_tests: ArchiveSource against the committed cbz/cbt fixtures —
  # sanitized/deduped names, the zip-slip fence, encrypted/truncated/wrong-
  # content errors, and that the temp directory is really gone afterwards.
  # The pure archive_names tables live in viewer_tests, unconditionally.
  if(SHIGOKU_BUILD_TESTS)
    add_executable(archive_tests tests/archive_tests.cpp src/view/archive_source.cpp
      src/view/archive_names.cpp src/view/pager.cpp)
    target_include_directories(archive_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(archive_tests PRIVATE
      SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    target_link_libraries(archive_tests PRIVATE
      shigoku::libarchive shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
    add_test(NAME archive_tests COMMAND archive_tests)
  endif()
endif()

# ---------------------------------------------------------------------------
# smoke: minimal binary proving raw mode + truecolor + terminal restore.
# This is the P0 deliverable; real modules land in later phases.
# ---------------------------------------------------------------------------
add_executable(smoke src/smoke.cpp)
target_link_libraries(smoke PRIVATE shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)

# ---------------------------------------------------------------------------
# Tests: doctest, wired into ctest. One binary at scaffold time; later phases
# add module test binaries via the shigoku_add_test() helper below.
#
# Everything from here to the end of the file is under SHIGOKU_BUILD_TESTS
# (the block is deliberately not re-indented). Test targets that link the
# interface carry their own WITH_TUI gate on top.
# ---------------------------------------------------------------------------
if(SHIGOKU_BUILD_TESTS)
enable_testing()

# shigoku_add_test(<name> <src>...) : a doctest binary registered with ctest,
# carrying our flag set + third-party includes and the domain library.
function(shigoku_add_test name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE
    shigoku_domain shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME ${name} COMMAND ${name})
endfunction()

shigoku_add_test(scaffold_tests tests/scaffold_tests.cpp)
shigoku_add_test(domain_tests tests/domain_tests.cpp)

# picker_tests: the command line's selector seam — numbering / selection
# parsing / PATH search pure, and the spawn against tests/fixtures/stub_fzf.sh
# (an fzf-compatible stand-in that never touches a tty).
add_executable(picker_tests tests/picker_tests.cpp)
target_compile_definitions(picker_tests PRIVATE
  SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
target_link_libraries(picker_tests PRIVATE
  shigoku_picker shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
add_test(NAME picker_tests COMMAND picker_tests)

# config_tests: config.json load/save — total-load defaults, atomic
# save, oversized/corrupt/FIFO handling, concurrency clamp. Pure file I/O, no
# curl/sqlite; links only the leaf shigoku_config.
add_executable(config_tests tests/config_tests.cpp)
target_link_libraries(config_tests PRIVATE
  shigoku_config shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
add_test(NAME config_tests COMMAND config_tests)

# auth_tests: auth.json load/save — total-load defaults, atomic 0600
# save, oversized/corrupt/FIFO handling, control-byte token rejection,
# is_expired boundary. Pure file I/O, no curl/sqlite; links only the leaf
# shigoku_auth.
add_executable(auth_tests tests/auth_tests.cpp)
target_link_libraries(auth_tests PRIVATE
  shigoku_auth shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
add_test(NAME auth_tests COMMAND auth_tests)

# settings_tests: the Settings view state machine — row nav, preset
# cycling (incl. out-of-preset snap-to-zero + provider wheel wrap), toggles,
# edit mode (prefill/append/backspace/commit/cancel, control-char rejection).
# Pure state, no curl/sqlite; links the render core + config.
if(WITH_TUI)
add_executable(settings_tests tests/settings_tests.cpp)
target_link_libraries(settings_tests PRIVATE
  shigoku_tui_render shigoku_config shigoku_domain shigoku_flags shigoku_thirdparty
  Threads::Threads shigoku_atomic)
add_test(NAME settings_tests COMMAND settings_tests)

# connect_tests: the AniList connect modal's pure render — the row-plan
# fit check across a size sweep (no key hint ever silently clips), the
# contained-not-full-bleed float shape, and the cramped-fallback strip. Pure
# state, no curl/sqlite; links only the render core + domain.
add_executable(connect_tests tests/connect_tests.cpp)
target_link_libraries(connect_tests PRIVATE
  shigoku_tui_render shigoku_domain shigoku_flags shigoku_thirdparty
  Threads::Threads shigoku_atomic)
add_test(NAME connect_tests COMMAND connect_tests)
endif()  # WITH_TUI

# resolver_tests / resolve_tests: the pure Tier-B/C scorer and the pure
# resolve engine. No curl/sqlite/tui —
# they link only the leaf shigoku_resolve + domain, so they run everywhere.
add_executable(resolver_tests tests/resolver_tests.cpp)
target_link_libraries(resolver_tests PRIVATE
  shigoku_resolve shigoku_domain shigoku_flags shigoku_thirdparty
  Threads::Threads shigoku_atomic)
add_test(NAME resolver_tests COMMAND resolver_tests)

add_executable(resolve_tests tests/resolve_tests.cpp)
target_link_libraries(resolve_tests PRIVATE
  shigoku_resolve shigoku_domain shigoku_flags shigoku_thirdparty
  Threads::Threads shigoku_atomic)
add_test(NAME resolve_tests COMMAND resolve_tests)

# store_tests: resume rule + watched ratio + recompute + record_finish +
# migration idempotence + the resume DoD, in-memory or a tmp file. Links the
# store lib (+ sqlite); no curl/tui needed (the store is a leaf on domain).
if(SHIGOKU_HAVE_SQLITE3)
  add_executable(store_tests tests/store_tests.cpp)
  target_link_libraries(store_tests PRIVATE
    shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME store_tests COMMAND store_tests)
endif()

# http_tests additionally links the http lib + curl. Only when curl is
# present (the lib itself is gated on SHIGOKU_HAVE_CURL).
if(SHIGOKU_HAVE_CURL)
  add_executable(http_tests tests/http_tests.cpp)
  target_link_libraries(http_tests PRIVATE
    shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME http_tests COMMAND http_tests)
endif()

# download_tests: the headless download core over a scripted
# loopback server — .part/atomic-rename law, Range resume (206 append / 200
# restart / 416 drop), kill-mid-transfer and cancel leave only the .part, no
# 4 MiB cap on the streaming path. Needs curl for the http client.
if(SHIGOKU_HAVE_CURL)
  add_executable(download_tests tests/download_tests.cpp)
  target_link_libraries(download_tests PRIVATE
    shigoku_download shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME download_tests COMMAND download_tests)
  set_tests_properties(download_tests PROPERTIES TIMEOUT 60)

  # download_library_tests: the download tree read back — show folders,
  # tracks, finished and unfinished files, and the delete that tidies the
  # folders it empties. Filesystem only, under the OS tmpdir.
  add_executable(download_library_tests tests/download_library_tests.cpp)
  target_link_libraries(download_library_tests PRIVATE
    shigoku_download shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME download_library_tests COMMAND download_library_tests)
endif()

# semver_tests: pure version-parse/compare table (semver.rs tests).
# No curl/sqlite3 — links shigoku_semver only.
add_executable(semver_tests tests/semver_tests.cpp)
target_link_libraries(semver_tests PRIVATE
  shigoku_semver shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
add_test(NAME semver_tests COMMAND semver_tests)

# updatecheck_tests: cache read/write/parse + is_fresh plus a live-fixture pass
# over fetch_latest/check/latest_fresh through the SHIGOKU_UPDATE_URL seam and a loopback
# OneShotServer (no real GitHub hit). Needs curl for the http client.
if(SHIGOKU_HAVE_CURL)
  add_executable(updatecheck_tests tests/updatecheck_tests.cpp)
  target_link_libraries(updatecheck_tests PRIVATE
    shigoku_updatecheck shigoku_http shigoku_semver shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME updatecheck_tests COMMAND updatecheck_tests)
endif()

# anilist_tests: golden fixture parsing + live-shaped
# HTTP-error/empty tests over a loopback fixture server. SHIGOKU_TEST_FIXTURES_DIR
# points the binary at tests/fixtures regardless of ctest's working directory.
# Gated on both curl and sqlite3 now: shigoku_anilist links shigoku_store.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(anilist_tests tests/anilist_tests.cpp)
  target_compile_definitions(anilist_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(anilist_tests PRIVATE
    shigoku_anilist shigoku_http shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME anilist_tests COMMAND anilist_tests)
endif()

# login_tests: complete_login's extract/floor-check/verify/save state
# machine + authorize_url/normalize_paste/param boundary-anchoring, against
# a fake Verifier (no network). Links login + auth only; gated the same as
# shigoku_login (transitively shigoku_anilist, shigoku_store) is.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(login_tests tests/login_tests.cpp)
  target_link_libraries(login_tests PRIVATE
    shigoku_login shigoku_auth shigoku_anilist shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME login_tests COMMAND login_tests)
endif()

# mal_login_tests: complete_mal_login/refresh_mal_token's
# state machine + PKCE minting/authorize_url/form_encode/parse_token_response,
# against a fake Exchanger (no network). Gated the same as shigoku_mal_login.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(mal_login_tests tests/mal_login_tests.cpp)
  target_link_libraries(mal_login_tests PRIVATE
    shigoku_mal_login shigoku_auth shigoku_domain shigoku_flags
    shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME mal_login_tests COMMAND mal_login_tests)
endif()

# mal_tests: the status-map branch table (both directions)
# + get/put request+response goldens, offline (asserts on the built Request,
# no socket). Gated the same as shigoku_mal.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(mal_tests tests/mal_tests.cpp)
  target_link_libraries(mal_tests PRIVATE
    shigoku_mal shigoku_domain shigoku_flags shigoku_thirdparty)
  add_test(NAME mal_tests COMMAND mal_tests)
endif()

# sync_tests: run_sync/flush_push/push_dirty against a FakeAni/RaceAni
# (no network) + a RecordingSleeper (no real waits) — the 2s/60s schedule,
# 401/429 branching, contended/ROD-498 races. Gated the same as shigoku_login
# (transitively shigoku_anilist, shigoku_store) is.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(sync_tests tests/sync_tests.cpp)
  target_link_libraries(sync_tests PRIVATE
    shigoku_sync shigoku_anilist shigoku_auth shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME sync_tests COMMAND sync_tests)
endif()

# mal_mirror_tests: push_mirror against a FakeMalMirror
# (no network) — NULL-mal_id skip (store-level), dirty-set push + snapshot
# advance, 401/429 branching, MAL-deleted-entry (nullopt) handling, and the
# ROD-498-equivalent guard (MAL's live value moved since our last accepted
# push). Gated the same as shigoku_sync.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(mal_mirror_tests tests/mal_mirror_tests.cpp)
  target_link_libraries(mal_mirror_tests PRIVATE
    shigoku_mal_mirror shigoku_mal shigoku_auth shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME mal_mirror_tests COMMAND mal_mirror_tests)
endif()

# sync_cycle_tests: the whole tracker run over scripted seams — the order its
# halves go in, and the renewed MAL pair's path through it.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(sync_cycle_tests tests/sync_cycle_tests.cpp)
  target_link_libraries(sync_cycle_tests PRIVATE
    shigoku_sync shigoku_mal_mirror shigoku_mal_login shigoku_mal shigoku_anilist
    shigoku_auth shigoku_store shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME sync_cycle_tests COMMAND sync_cycle_tests)
endif()

# cli_tests: the pure CLI surface — parse dispatch, sync/connect/search/
# pick renderers, classify_pick, paste_line, fetch/player error copy + the play_flow
# exit table with a fake provider + scripted picker (no mpv spawn — the exit cases return
# before launch). Links shigoku_cli (→ player/aniskip/store/sync/login). Gated the same.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(cli_tests tests/cli_tests.cpp)
  # shigoku_download directly too (P35 slice 4): the play-prefers-local test
  # plants fixtures via download::ensure_parent_dirs.
  target_link_libraries(cli_tests PRIVATE
    shigoku_cli shigoku_login shigoku_sync shigoku_player shigoku_aniskip shigoku_anilist
    shigoku_auth shigoku_store shigoku_config shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku_download shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME cli_tests COMMAND cli_tests)
endif()

# loopback_tests: the OAuth callback listener end-to-end over real
# loopback sockets (ephemeral port) — relay->callback completes login,
# bad-state warns and keeps waiting, page byte-shape (scrub-first, relay
# carries no scrub), cancel wakes a blocked serve(). Links loopback + login +
# auth + nonce; gated transitively the same as shigoku_loopback.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(loopback_tests tests/loopback_tests.cpp)
  target_link_libraries(loopback_tests PRIVATE
    shigoku_loopback shigoku_login shigoku_auth shigoku_anilist shigoku_store shigoku_nonce
    shigoku_domain shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME loopback_tests COMMAND loopback_tests)
endif()

# mal_loopback_tests: the MAL OAuth callback listener
# end-to-end over real loopback sockets (ephemeral port) — code+state
# completes login, a non-callback path is ignored (no relay hop for this
# grant type), bad-state warns and keeps waiting without reaching the
# exchanger, missing code, cancel wakes a blocked serve(), page shape. No
# sabigoku golden reference. Links mal_loopback + login (query-param parser
# only) + mal_login + auth + nonce; gated transitively the same as
# shigoku_mal_loopback.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(mal_loopback_tests tests/mal_loopback_tests.cpp)
  target_link_libraries(mal_loopback_tests PRIVATE
    shigoku_mal_loopback shigoku_mal_login shigoku_login shigoku_auth shigoku_anilist
    shigoku_store shigoku_nonce shigoku_domain shigoku_flags shigoku_thirdparty Threads::Threads
    shigoku_atomic)
  add_test(NAME mal_loopback_tests COMMAND mal_loopback_tests)
endif()

# anilist_live_smoke: real network hit, gated on SHIGOKU_LIVE=1 at
# runtime (not registered with ctest — scripts/live_smoke.sh drives it).
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(anilist_live_smoke tests/anilist_live_smoke.cpp)
  target_link_libraries(anilist_live_smoke PRIVATE
    shigoku_anilist shigoku_http shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# hls_tests. Pure/offline, no curl needed.
add_executable(hls_tests tests/hls_tests.cpp)
target_link_libraries(hls_tests PRIVATE
  shigoku_hls shigoku_domain shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
add_test(NAME hls_tests COMMAND hls_tests)

# senshi_tests: the ~20-test golden contract, offline (pure helpers + fixture parsing)
# plus a few transport cases over a loopback fixture server.
if(SHIGOKU_HAVE_CURL)
  add_executable(senshi_tests tests/senshi_tests.cpp)
  target_compile_definitions(senshi_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(senshi_tests PRIVATE
    shigoku_senshi shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME senshi_tests COMMAND senshi_tests)
endif()

# subprocess_tests: the helper runner — stdin/stdout/exit code, a missing
# binary, the bound, the output cap, and no wedge on a child that exits
# without reading its input.
add_executable(subprocess_tests tests/subprocess_tests.cpp)
target_link_libraries(subprocess_tests PRIVATE shigoku_subprocess shigoku_thirdparty Threads::Threads)
add_test(NAME subprocess_tests COMMAND subprocess_tests)

# manga_mangadex_tests: URL builders exact-string, the three
# parsers over tests/fixtures/mangadex/, chapter_less / dedupe /
# next_offset pinned rules. Fully offline (no fixture server;
# the transport loop's math is tested pure via detail::next_offset).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_mangadex_tests tests/manga_mangadex_tests.cpp)
  target_compile_definitions(manga_mangadex_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(manga_mangadex_tests PRIVATE
    shigoku_mangadex shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME manga_mangadex_tests COMMAND manga_mangadex_tests)
endif()

# manga_flow_tests: pages fetch-to-cache over a loopback
# fixture server (.part/.complete atomicity, re-entry skip, node rotation),
# the viewer argv table + report parse, config-lite, and the mapp read-flow
# state machine driven through tick() with hand-made events.
if(WITH_TUI AND SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(manga_flow_tests tests/manga_flow_tests.cpp)
  target_link_libraries(manga_flow_tests PRIVATE
    shigoku_manga_app shigoku_manga_flow shigoku_mstore shigoku_tui shigoku_http
    shigoku_mangadex shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME manga_flow_tests COMMAND manga_flow_tests)
endif()

# manga_mangadex_live_smoke: real api.mangadex.org hit, gated on
# SHIGOKU_LIVE=1 at runtime (not registered with ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_mangadex_live_smoke tests/manga_mangadex_live_smoke.cpp)
  target_link_libraries(manga_mangadex_live_smoke PRIVATE
    shigoku_mangadex shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# manga_weebcentral_tests: URL builders exact-string, the three fragment parsers
# over tests/fixtures/weebcentral/, the ULID vet / entity unescape / challenge sniff. Fully offline.
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_weebcentral_tests tests/manga_weebcentral_tests.cpp)
  target_compile_definitions(manga_weebcentral_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(manga_weebcentral_tests PRIVATE
    shigoku_weebcentral shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME manga_weebcentral_tests COMMAND manga_weebcentral_tests)
endif()

# manga_weebcentral_live_smoke: real weebcentral.com hit incl. a page-CDN byte fetch,
# gated on SHIGOKU_LIVE=1 at runtime (not ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_weebcentral_live_smoke tests/manga_weebcentral_live_smoke.cpp)
  target_link_libraries(manga_weebcentral_live_smoke PRIVATE
    shigoku_weebcentral shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# manga_dynasty_tests: URL builders exact-string, the two JSON parsers +
# the search HTML parser over tests/fixtures/dynasty/, the slug
# vet and the permalink→chapter-number rules. Fully offline.
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_dynasty_tests tests/manga_dynasty_tests.cpp)
  target_compile_definitions(manga_dynasty_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(manga_dynasty_tests PRIVATE
    shigoku_dynasty shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME manga_dynasty_tests COMMAND manga_dynasty_tests)
endif()

# manga_dynasty_live_smoke: real dynasty-scans.com hit incl. a WebP page byte fetch,
# gated on SHIGOKU_LIVE=1 at runtime (not ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_dynasty_live_smoke tests/manga_dynasty_live_smoke.cpp)
  target_link_libraries(manga_dynasty_live_smoke PRIVATE
    shigoku_dynasty shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# manga_nhentai_tests: URL builders exact-string, the three
# JSON parsers over tests/fixtures/nhentai/, the id/path vets, the
# gallery≡oneshot adapter and the nsfw_sources gate. Fully offline.
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_nhentai_tests tests/manga_nhentai_tests.cpp)
  target_compile_definitions(manga_nhentai_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(manga_nhentai_tests PRIVATE
    shigoku_nhentai shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME manga_nhentai_tests COMMAND manga_nhentai_tests)
endif()

# manga_hentainexus_tests: the vets and URL builders, the decipher against
# fixed vectors, the HTML parsers over tests/fixtures/hentainexus/, the nsfw
# gate, and the transport over a loopback server. Fully offline.
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_hentainexus_tests tests/manga_hentainexus_tests.cpp)
  target_compile_definitions(manga_hentainexus_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(manga_hentainexus_tests PRIVATE
    shigoku_hentainexus shigoku_crypto shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME manga_hentainexus_tests COMMAND manga_hentainexus_tests)
endif()

# manga_mangahub_tests: the vets, request bodies, and the three parsers over
# tests/fixtures/mangahub/. Fully offline.
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_mangahub_tests tests/manga_mangahub_tests.cpp)
  target_compile_definitions(manga_mangahub_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(manga_mangahub_tests PRIVATE
    shigoku_mangahub shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME manga_mangahub_tests COMMAND manga_mangahub_tests)
endif()

# mstore_tests: the manga.db ladder (fresh create,
# idempotent re-open, foreign-file refusal), the library query's ordering +
# counters, progress round-trips incl. the exact-undo pair, the chapter cache,
# and the pure helpers (split_scoped, next_unread_index, new_chapter_ids).
# Links the store lib (+ sqlite) only — no curl, no tui.
if(SHIGOKU_HAVE_SQLITE3)
  add_executable(mstore_tests tests/mstore_tests.cpp)
  target_link_libraries(mstore_tests PRIVATE
    shigoku_mstore shigoku_flags shigoku_thirdparty
    shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME mstore_tests COMMAND mstore_tests)
endif()

# manga_sync_tests: the AniList push rules — the floor of a display chapter number,
# and push_chapter driven the never-decrease guard, against a scripted MangaListClient
# (no socket: a failed read must be shown to write nothing). Gated like shigoku_manga_sync is.
if(SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(manga_sync_tests tests/manga_sync_tests.cpp)
  target_link_libraries(manga_sync_tests PRIVATE
    shigoku_manga_sync shigoku_anilist shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME manga_sync_tests COMMAND manga_sync_tests)
endif()

# manga_nhentai_live_smoke: real nhentai.net hit incl. the cdn
# pool + a page byte fetch, gated on SHIGOKU_LIVE=1 at runtime (not ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_nhentai_live_smoke tests/manga_nhentai_live_smoke.cpp)
  target_link_libraries(manga_nhentai_live_smoke PRIVATE
    shigoku_nhentai shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# manga_hentainexus_live_smoke: the real site end to end incl. a page and
# a cover fetch, gated on SHIGOKU_LIVE=1 at runtime (not ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_hentainexus_live_smoke tests/manga_hentainexus_live_smoke.cpp)
  target_link_libraries(manga_hentainexus_live_smoke PRIVATE
    shigoku_hentainexus shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# manga_mangahub_live_smoke: real MangaHub API through the impersonate seam
# plus a page and cover fetch, gated on SHIGOKU_LIVE=1 at runtime (not ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(manga_mangahub_live_smoke tests/manga_mangahub_live_smoke.cpp)
  target_link_libraries(manga_mangahub_live_smoke PRIVATE
    shigoku_mangahub shigoku_http shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# senshi_live_smoke: real network hit, gated on SHIGOKU_LIVE=1 at
# runtime (not registered with ctest — scripts/live_smoke.sh drives it).
if(SHIGOKU_HAVE_CURL)
  add_executable(senshi_live_smoke tests/senshi_live_smoke.cpp)
  target_link_libraries(senshi_live_smoke PRIVATE
    shigoku_senshi shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# anibd_tests: pure parsers/guards offline plus transport cases
# (SSRF skip, percent-encoded data param, 403 -> taxonomy)
# over a loopback fixture server. No fixture files (JSON is inline).
if(SHIGOKU_HAVE_CURL)
  add_executable(anibd_tests tests/anibd_tests.cpp)
  target_link_libraries(anibd_tests PRIVATE
    shigoku_anibd shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME anibd_tests COMMAND anibd_tests)
endif()

# anibd_live_smoke: real network resolve against the verified-alive
# upstream, gated on SHIGOKU_LIVE=1 at runtime (not a ctest — driven by hand).
if(SHIGOKU_HAVE_CURL)
  add_executable(anibd_live_smoke tests/anibd_live_smoke.cpp)
  target_link_libraries(anibd_live_smoke PRIVATE
    shigoku_anibd shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# megaplay_tests: pure parsers/guards offline plus transport cases (episodes probe,
# two/three-hop resolve, private-host sub drop, the envelope cache) over
# a loopback fixture server. One fixture file: tests/fixtures/megaplay_newclient.js.
if(SHIGOKU_HAVE_CURL)
  add_executable(megaplay_tests tests/megaplay_tests.cpp)
  target_compile_definitions(megaplay_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(megaplay_tests PRIVATE
    shigoku_megaplay shigoku_http shigoku_crypto shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME megaplay_tests COMMAND megaplay_tests)
endif()

# anidbapp_tests: pure parsers/guards offline (card/slug/entity/year parsing,
# external ids, challenge gate, HLS extraction, episode sort/dedup/offset)
# plus transport cases over a loopback fixture server. No fixture files (HTML/JSON inline).
if(SHIGOKU_HAVE_CURL)
  add_executable(anidbapp_tests tests/anidbapp_tests.cpp)
  target_link_libraries(anidbapp_tests PRIVATE
    shigoku_anidbapp shigoku_resolve shigoku_hls shigoku_http shigoku_domain
    shigoku_flags shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME anidbapp_tests COMMAND anidbapp_tests)
endif()

# anidbapp_live_smoke: real resolve against anidb.app through the REAL
# Chrome-shaped TLS handshake (needs libcurl-impersonate at runtime), gated on
# SHIGOKU_LIVE=1 (not a ctest — driven by hand). A stock ClientHello 403s here.
if(SHIGOKU_HAVE_CURL)
  add_executable(anidbapp_live_smoke tests/anidbapp_live_smoke.cpp)
  target_link_libraries(anidbapp_live_smoke PRIVATE
    shigoku_anidbapp shigoku_hls shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# hianime_tests: pure parsers/guards offline (search card scrape +
# main-sidebar cut, episode-list/servers JSON-envelope unwrap,
# data-hash base64, the __P XOR+JSON decode, entity decode, url
# encode) plus transport cases (episode listing, dub-prefix bisection,
# the two-server resolve hop) over loopback fixture servers. Fixtures captured
# live under tests/fixtures/hianime/ (P47 walk, 2026-09-21).
if(SHIGOKU_HAVE_CURL)
  add_executable(hianime_tests tests/hianime_tests.cpp)
  target_compile_definitions(hianime_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(hianime_tests PRIVATE
    shigoku_hianime shigoku_http shigoku_crypto shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME hianime_tests COMMAND hianime_tests)
endif()

# hianime_live_smoke: real resolve against hianime.at + the
# ZokoAnime embed host, gated on SHIGOKU_LIVE=1 (not a ctest — driven by hand,
# and picked up by scripts/provider_canary.sh).
if(SHIGOKU_HAVE_CURL)
  add_executable(hianime_live_smoke tests/hianime_live_smoke.cpp)
  target_link_libraries(hianime_live_smoke PRIVATE
    shigoku_hianime shigoku_http shigoku_crypto shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# animehub_tests: pure parsers/guards offline (search cards scoped off the
# sidebar, dub-twin folding, query sanitising, the episode-grid envelope,
# label order, zrpart2, the sources JSON) plus transport cases over loopback
# fixture servers. Fixtures under tests/fixtures/animehub/.
if(SHIGOKU_HAVE_CURL)
  add_executable(animehub_tests tests/animehub_tests.cpp)
  target_compile_definitions(animehub_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(animehub_tests PRIVATE
    shigoku_animehub shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME animehub_tests COMMAND animehub_tests)
endif()

# animehub_live_smoke: real search -> episodes -> resolve -> master fetch,
# gated on SHIGOKU_LIVE=1 (not a ctest — driven by hand, and picked up by
# scripts/provider_canary.sh).
if(SHIGOKU_HAVE_CURL)
  add_executable(animehub_live_smoke tests/animehub_live_smoke.cpp)
  target_link_libraries(animehub_live_smoke PRIVATE
    shigoku_animehub shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# reanime_tests: the wasm interpreter (hand-assembled modules + the captured
# flixcloud mixer), the pure parsers (flix servers, page data, token reply,
# field names, subtitle pick) and the full unlock against captured fixtures,
# plus transport cases over a loopback fixture server. Fixtures under
# tests/fixtures/reanime/.
if(SHIGOKU_HAVE_CURL)
  add_executable(reanime_tests tests/reanime_tests.cpp)
  target_compile_definitions(reanime_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(reanime_tests PRIVATE
    shigoku_reanime shigoku_wasm shigoku_crypto shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME reanime_tests COMMAND reanime_tests)
endif()

# reanime_live_smoke: real resolve for Frieren ep 1 (sub and dub), then the
# whole play path through the loopback proxy — master, variant, AES-128 key
# and the first segment, decrypted to MPEG-TS. Gated on SHIGOKU_LIVE=1
# (not a ctest; picked up by scripts/provider_canary.sh).
if(SHIGOKU_HAVE_CURL)
  add_executable(reanime_live_smoke tests/reanime_live_smoke.cpp)
  target_link_libraries(reanime_live_smoke PRIVATE
    shigoku_reanime shigoku_proxy shigoku_hls shigoku_crypto shigoku_http shigoku_domain
    shigoku_flags shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# uneval_tests: the reader for SvelteKit's JavaScript value expressions —
# literals, escapes, numbers, call forms, the hoisting function, the depth
# and expansion limits, and the Miruro fixtures' payloads.
if(SHIGOKU_HAVE_CURL)
  add_executable(uneval_tests tests/uneval_tests.cpp)
  target_compile_definitions(uneval_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(uneval_tests PRIVATE
    shigoku_miruro shigoku_flags shigoku_thirdparty)
  add_test(NAME uneval_tests COMMAND uneval_tests)
endif()

# miruro_tests: the page readers against captured pages (search, watch), the
# candidate order and guards, plus transport cases over a loopback fixture
# server. Fixtures under tests/fixtures/miruro/.
if(SHIGOKU_HAVE_CURL)
  add_executable(miruro_tests tests/miruro_tests.cpp)
  target_compile_definitions(miruro_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(miruro_tests PRIVATE
    shigoku_miruro shigoku_hls shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME miruro_tests COMMAND miruro_tests)
endif()

# miruro_live_smoke: real search -> episodes -> resolve for Frieren ep 1,
# then the master, a variant and the first segment's first bytes with the
# link's headers. Gated on SHIGOKU_LIVE=1 (not a ctest; picked up by
# scripts/provider_canary.sh); exits 77 when Cloudflare challenges the
# address.
if(SHIGOKU_HAVE_CURL)
  add_executable(miruro_live_smoke tests/miruro_live_smoke.cpp)
  target_link_libraries(miruro_live_smoke PRIVATE
    shigoku_miruro shigoku_hls shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# anilibria_tests: pure parsers/guards offline (search/release JSON, ordinal
# labels, quality ladder, cover joins) plus transport cases over a loopback
# fixture server. No fixture files (JSON inline).
if(SHIGOKU_HAVE_CURL)
  add_executable(anilibria_tests tests/anilibria_tests.cpp)
  target_link_libraries(anilibria_tests PRIVATE
    shigoku_anilibria shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME anilibria_tests COMMAND anilibria_tests)
endif()

# anilibria_live_smoke: real search/episodes/resolve against the live
# AniLiberty API, gated on SHIGOKU_LIVE=1 (not a ctest — driven by hand).
if(SHIGOKU_HAVE_CURL)
  add_executable(anilibria_live_smoke tests/anilibria_live_smoke.cpp)
  target_link_libraries(anilibria_live_smoke PRIVATE
    shigoku_anilibria shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# mal_catalog_tests: URL builders, list/detail parsers, every field-mapper
# branch, the client-side filter table and the offline id map. No fixture
# files (JSON inline), no network.
if(SHIGOKU_HAVE_CURL)
  add_executable(mal_catalog_tests tests/mal_catalog_tests.cpp)
  target_link_libraries(mal_catalog_tests PRIVATE
    shigoku_mal_catalog shigoku_idmap shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME mal_catalog_tests COMMAND mal_catalog_tests)
endif()

# mal_catalog_live_smoke: search -> four Discover axes -> by-id against the
# live MAL API v2, gated on SHIGOKU_LIVE=1 (not a ctest). Needs a client id
# (SHIGOKU_MAL_CLIENT_ID or the baked one) and fails loudly without one.
if(SHIGOKU_HAVE_CURL)
  add_executable(mal_catalog_live_smoke tests/mal_catalog_live_smoke.cpp)
  target_link_libraries(mal_catalog_live_smoke PRIVATE
    shigoku_mal_catalog shigoku_idmap shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
endif()

# catalog_tests: the FailoverState latch table and the dispatcher over two
# fake backends (call order, composed error copy, synthetic-id routing).
if(SHIGOKU_HAVE_CURL)
  add_executable(catalog_tests tests/catalog_tests.cpp)
  target_link_libraries(catalog_tests PRIVATE
    shigoku_catalog shigoku_anilist shigoku_mal_catalog shigoku_idmap shigoku_store
    shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME catalog_tests COMMAND catalog_tests)
endif()

# catalog_live_smoke: the dispatcher in auto mode over the production
# backends against the live network — whichever source answers (the canary's
# "is search alive at all" line). Gated on SHIGOKU_LIVE=1 (not a ctest).
if(SHIGOKU_HAVE_CURL)
  add_executable(catalog_live_smoke tests/catalog_live_smoke.cpp)
  target_link_libraries(catalog_live_smoke PRIVATE
    shigoku_catalog shigoku_anilist shigoku_mal_catalog shigoku_idmap shigoku_store
    shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
endif()

# megaplay_live_smoke: real network resolve against the live upstream,
# gated on SHIGOKU_LIVE=1 at runtime (not a ctest — driven by hand).
if(SHIGOKU_HAVE_CURL)
  add_executable(megaplay_live_smoke tests/megaplay_live_smoke.cpp)
  target_link_libraries(megaplay_live_smoke PRIVATE
    shigoku_megaplay shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
endif()

# player_tests: argv goldens + retry law + IPC watcher over a socketpair.
# The lib pulls in http (guard) + curl transitively; link them explicitly too.
# P39 adds the stub-backend walks (stub_mplayer.py / stub_qmplay2.py), hence
# the fixtures dir.
if(SHIGOKU_HAVE_CURL)
  add_executable(player_tests tests/player_tests.cpp)
  target_link_libraries(player_tests PRIVATE
    shigoku_player shigoku_http shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl Threads::Threads shigoku_atomic)
  target_compile_definitions(player_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  add_test(NAME player_tests COMMAND player_tests)
endif()

# aniskip_tests. Need shigoku_player for SkipScript.
if(SHIGOKU_HAVE_CURL)
  add_executable(aniskip_tests tests/aniskip_tests.cpp)
  target_link_libraries(aniskip_tests PRIVATE
    shigoku_aniskip shigoku_player shigoku_http shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME aniskip_tests COMMAND aniskip_tests)
endif()

# proxy_tests: pure codec/scan/rewrite helpers offline, plus fetch_upstream guard/injection,
# the lifecycle stop-wakes-accept and the token gate driven over a real loopback socket.
if(SHIGOKU_HAVE_CURL)
  add_executable(proxy_tests tests/proxy_tests.cpp)
  target_compile_definitions(proxy_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(proxy_tests PRIVATE
    shigoku_proxy shigoku_http shigoku_hls shigoku_nonce shigoku_domain
    shigoku_flags shigoku_thirdparty shigoku::curl Threads::Threads shigoku_atomic)
  add_test(NAME proxy_tests COMMAND proxy_tests)
endif()

# crypto_tests: base64 vectors, AES-256-GCM seal/open round trip, tamper and
# size rejection, the base64 envelope. Offline; libcrypto rides the curl gate.
if(SHIGOKU_HAVE_CURL)
  add_executable(crypto_tests tests/crypto_tests.cpp)
  target_link_libraries(crypto_tests PRIVATE
    shigoku_crypto shigoku_flags shigoku_thirdparty Threads::Threads shigoku_atomic)
  add_test(NAME crypto_tests COMMAND crypto_tests)
endif()

# cells_tests / input_tests / toast_tests / cover_pool_tests: pure
# TUI-core tests (no curl). They link shigoku_tui_render + domain;
# the render/decode/queue paths are offline and build even without curl
# (shigoku_tui itself is curl-gated). cover_pool_tests covers the CoverPool
# coordinator + render store — pure, no store/curl needed either.
# sixel_tests rides the same group: the emitter, its DA1 classifier,
# the backend ranking and the string-backed FILE* seam are all pure and offline.
if(WITH_TUI)
foreach(_p6test cells_tests input_tests toast_tests cover_pool_tests sixel_tests)
  add_executable(${_p6test} tests/${_p6test}.cpp)
  target_link_libraries(${_p6test} PRIVATE
    shigoku_tui_render shigoku_domain shigoku_flags shigoku_thirdparty
    Threads::Threads shigoku_atomic)
  add_test(NAME ${_p6test} COMMAND ${_p6test})
endforeach()
endif()  # WITH_TUI

# app_tests: pure-helper unit layer — pane_split, classify_tier, the
# ProviderError/PlayError -> toast mapping, idle_help's Detail arm. No worker/
# network/pty involved (pty_walk_tests.cpp is the end-to-end layer). Links
# shigoku_tui, so it needs sqlite too.
if(WITH_TUI AND SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(app_tests tests/app_tests.cpp)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # This TU is the biggest in the tree (one Catch2 file over the whole app
    # layer) and GCC's default GC pacing peaks past what a 1GB box has —
    # cc1plus gets OOM-killed. Collect aggressively: ~2x compile time for
    # roughly half the peak RSS. GCC-only knob; clang paces itself fine.
    target_compile_options(app_tests PRIVATE
      --param=ggc-min-expand=10 --param=ggc-min-heapsize=32768)
  endif()
  target_link_libraries(app_tests PRIVATE
    shigoku_tui shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME app_tests COMMAND app_tests)
endif()

# resolve_transport_tests: the EpisodeSession walk transport driven
# end-to-end against a real in-memory Store + a two-fixture registry — store
# write ownership (bind/absence/route/pin), tier-B/C scoring, pin-flip +
# fallback, the staleness guard, and prewarm mint. Links shigoku_tui (transport)
# + store + resolve; curl+sqlite-gated like app_tests.
if(WITH_TUI AND SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(resolve_transport_tests tests/resolve_transport_tests.cpp)
  target_link_libraries(resolve_transport_tests PRIVATE
    shigoku_tui shigoku_store shigoku_resolve shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME resolve_transport_tests COMMAND resolve_transport_tests)
  set_tests_properties(resolve_transport_tests PROPERTIES TIMEOUT 30)
endif()

# covers_tests: kitty emitter goldens, cover geometry, decoded LRU, PNG
# decode + crop/resize, the CoverState decision table, and the CSI 14t parse.
# Links shigoku_tui (covers.cpp — decode/crop/LRU/CoverState) + the render core
# (kitty/cover_geom/cover_probe). curl-gated because covers.cpp pulls http;
# also sqlite-gated (shigoku_tui carries the store).
if(WITH_TUI AND SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(covers_tests tests/covers_tests.cpp)
  target_compile_definitions(covers_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    SHIGOKU_HAVE_WEBP=$<BOOL:${SHIGOKU_HAVE_WEBP}>
    SHIGOKU_HAVE_AVIF=$<BOOL:${SHIGOKU_HAVE_AVIF}>)
  target_link_libraries(covers_tests PRIVATE
    shigoku_avif_decode shigoku_tui shigoku_tui_render shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME covers_tests COMMAND covers_tests)
endif()

# discover_tests: the Discover card-grid STATE suite — feed filing by
# axis, stale/duplicate discard, MAX_FEED_ROWS exhaustion, catalog_cache upsert,
# wanted_fetch, sticky feed error, nav wrap/clamp, cursor/scroll survival, the
# glyph table + format labels. Links shigoku_tui (DiscoverState::on_feed →
# store) + the render core (the pure state/geometry/glyphs) + the store.
if(WITH_TUI AND SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(discover_tests tests/discover_tests.cpp)
  target_link_libraries(discover_tests PRIVATE
    shigoku_tui shigoku_tui_render shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME discover_tests COMMAND discover_tests)

  # transfers_tests: the download queue's transitions, the Transfers view's
  # item list / layout / nav, and render smoke for the view and the picker
  # modal. The code under test is pure; the draw tests build an App, whose
  # members need the full interface library to link.
  add_executable(transfers_tests tests/transfers_tests.cpp)
  target_link_libraries(transfers_tests PRIVATE
    shigoku_tui shigoku_tui_render shigoku_store shigoku_domain shigoku_flags
    shigoku_thirdparty shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic)
  add_test(NAME transfers_tests COMMAND transfers_tests)
endif()

# pty_walk_tests: forkpty()s itself (--child re-invocation) to drive the real event loop
# against a FixtureProvider + stub mpv script, offline. Needs shigoku_tui (curl+sqlite-
# gated, links anilist/player/provider/store transitively) + -lutil for
# forkpty/openpty.
if(WITH_TUI AND SHIGOKU_HAVE_CURL AND SHIGOKU_HAVE_SQLITE3)
  add_executable(pty_walk_tests tests/pty_walk_tests.cpp)
  target_compile_definitions(pty_walk_tests PRIVATE
    SHIGOKU_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
  target_link_libraries(pty_walk_tests PRIVATE
    shigoku_tui shigoku_store shigoku_domain shigoku_flags shigoku_thirdparty
    shigoku::curl shigoku::sqlite3 Threads::Threads shigoku_atomic util)
  add_test(NAME pty_walk_tests COMMAND pty_walk_tests)
  set_tests_properties(pty_walk_tests PROPERTIES TIMEOUT 45)
endif()

# --- Exhaustiveness fence: compile-fail tests -----------------
#
# fence_fail.cpp MUST NOT compile under our flag set. We register two ctest
# cases that invoke the compiler and mark them WILL_FAIL, so a green suite
# proves the fence is live: if either case starts compiling, the fence broke.
set(_fence_flags
  -std=c++23 -Wall -Wextra -Werror -Werror=switch -Werror=switch-enum
  -I${CMAKE_CURRENT_SOURCE_DIR}/third_party
  -fsyntax-only)

add_test(NAME fence_missing_switch_arm
  COMMAND ${CMAKE_CXX_COMPILER} ${_fence_flags}
          -DSHIGOKU_FENCE_CASE=1 ${CMAKE_CURRENT_SOURCE_DIR}/tests/fence_fail.cpp)
set_tests_properties(fence_missing_switch_arm PROPERTIES WILL_FAIL TRUE)

add_test(NAME fence_missing_visit_arm
  COMMAND ${CMAKE_CXX_COMPILER} ${_fence_flags}
          -DSHIGOKU_FENCE_CASE=2 ${CMAKE_CURRENT_SOURCE_DIR}/tests/fence_fail.cpp)
set_tests_properties(fence_missing_visit_arm PROPERTIES WILL_FAIL TRUE)

# The K-2 fence: a switch over WalkOrigin missing the PinFlip arm must not
# compile — proving no future edit can silently fold a pin flip into the
# forced-preferred continuation path (the exact conflation the K-2 bug was).
add_test(NAME fence_missing_walk_origin_arm
  COMMAND ${CMAKE_CXX_COMPILER} ${_fence_flags}
          -DSHIGOKU_FENCE_CASE=3 ${CMAKE_CURRENT_SOURCE_DIR}/tests/fence_fail.cpp)
set_tests_properties(fence_missing_walk_origin_arm PROPERTIES WILL_FAIL TRUE)
endif()  # SHIGOKU_BUILD_TESTS

# ---------------------------------------------------------------------------
# Install: the three binaries, standard destinations. Each is only built under
# its own knob (shigoku itself needs curl+sqlite3; shigoku-manga also needs
# WITH_TUI; shigoku-view also needs WITH_VIEWER + SDL found) — guarding on
# the target actually existing avoids repeating those conditions here.
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
if(TARGET shigoku)
  install(TARGETS shigoku RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(TARGET shigoku_manga_bin)
  install(TARGETS shigoku_manga_bin RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(TARGET shigoku_view_bin)
  install(TARGETS shigoku_view_bin RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
