#include "clipboard.hpp"

#include <algorithm>
#include <cstdlib>

#include "subprocess.hpp"

namespace shigoku::clipboard {

namespace detail {

std::vector<std::vector<std::string>> helpers() {
#if defined(__APPLE__)
  return {{"pbcopy"}};
#else
  const auto set = [](const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0';
  };
  std::vector<std::vector<std::string>> list;
  if (set("WAYLAND_DISPLAY")) list.push_back({"wl-copy"});
  if (set("DISPLAY")) {
    list.push_back({"xclip", "-selection", "clipboard"});
    list.push_back({"xsel", "--clipboard", "--input"});
  }
  return list;
#endif
}

bool offer(const std::vector<std::string>& helper, std::string_view text) {
  // The X11 and Wayland helpers leave a process behind to serve the text, and
  // it keeps their stdout: point that away, or run() waits on it.
  std::vector<std::string> argv = {"/bin/sh", "-c", "exec \"$@\" >/dev/null 2>&1", "sh"};
  argv.insert(argv.end(), helper.begin(), helper.end());
  const auto r = subprocess::run(argv, text, 2000);
  return r.has_value() && r->exit_code == 0;
}

}  // namespace detail

bool copy(std::string_view text) {
  const std::vector<std::vector<std::string>> list = detail::helpers();
  return std::any_of(list.begin(), list.end(),
                     [&](const auto& helper) { return detail::offer(helper, text); });
}

}  // namespace shigoku::clipboard
