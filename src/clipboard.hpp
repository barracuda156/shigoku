// clipboard.hpp — put text on the desktop's clipboard through the helper the
// system has for it: pbcopy, wl-copy, xclip or xsel.

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace shigoku::clipboard {

// Try each helper that fits this session until one takes the text. False when
// none did. Blocks for the helper's run, two seconds each at most.
[[nodiscard]] bool copy(std::string_view text);

namespace detail {
// The command lines copy() tries, in order.
[[nodiscard]] std::vector<std::vector<std::string>> helpers();
// Feed `text` to one helper; true when it exits with 0.
[[nodiscard]] bool offer(const std::vector<std::string>& helper, std::string_view text);
}  // namespace detail

}  // namespace shigoku::clipboard
