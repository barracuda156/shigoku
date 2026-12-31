// discover_filters.cpp — the Discover filter overlay (P38, §9). See
// discover_filters.hpp.

#include "discover_filters.hpp"

#include <algorithm>
#include <cctype>

namespace shigoku::tui {

namespace {

constexpr int kBoxW = 50;
constexpr int kBoxH = 15;
constexpr int kMinCols = 24;

void draw_centered(CellBuffer& buf, const Rect& area, int y, const std::string& line, Rgb fg,
                   Rgb bg, Style style = Style::None) {
  if (y < 0 || y >= area.h) return;
  const int lw = str_width(line);
  const int x = area.x + std::max(0, (area.w - lw) / 2);
  buf.put_str(x, area.y + y, line, fg, bg, style);
}

const char* row_label(FilterRow r) {
  switch (r) {
    case FilterRow::Genre:    return "genre";
    case FilterRow::Year:     return "year";
    case FilterRow::Status:   return "status";
    case FilterRow::MinScore: return "min score";
  }
  return "";  // unreachable (closed enum).
}

std::string status_display(std::string_view s) {
  // A short, cased display form of the raw AniList MediaStatus ("RELEASING"
  // -> "Releasing"); the draft/wire value stays the raw uppercase string.
  if (s.empty()) return "any";
  std::string out(s);
  std::transform(out.begin() + 1, out.end(), out.begin() + 1,
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
  std::replace(out.begin(), out.end(), '_', ' ');
  return out;
}

// The box, or nullopt when the area only has room for the one-line strip.
std::optional<Rect> box_in(const Rect& area) {
  const int bw = std::min(kBoxW, std::max(0, area.w - 4));
  const int bh = std::min(kBoxH, std::max(0, area.h - 2));
  if (bw < kMinCols || bh < 10) return std::nullopt;
  return Rect{area.x + std::max(0, (area.w - bw) / 2), area.y + std::max(0, (area.h - bh) / 2),
              bw, bh};
}

int row_y(std::size_t idx) { return 2 + static_cast<int>(idx) * 2; }

// Where a row's value starts, inside the box.
int value_x(FilterRow r) { return 2 + str_width(row_label(r)) + 2; }

std::string row_value(const DiscoverFilterView& view, FilterRow r) {
  const DiscoverFilters& draft = *view.draft;
  switch (r) {
    case FilterRow::Genre: {
      if (view.genres_loading) return "loading\xE2\x80\xA6";
      if (view.genres_failed) return "can't reach the catalog";
      if (draft.genres.empty()) return "any";
      std::string value;
      for (std::size_t g = 0; g < draft.genres.size(); ++g) {
        if (g > 0) value += ", ";
        value += draft.genres[g];
      }
      return value;
    }
    case FilterRow::Year:
      return draft.year.has_value() ? std::to_string(*draft.year) : "any";
    case FilterRow::Status:
      return draft.status.has_value() ? status_display(*draft.status) : "any";
    case FilterRow::MinScore:
      return draft.min_score.has_value() ? (">" + std::to_string(*draft.min_score)) : "any";
  }
  return {};  // unreachable (closed enum).
}

// What the arrows of the row under the cursor stand around: `text` from
// column x of line y inside the box, an arrow on either side of it.
struct Stepper {
  int x = 0;
  int y = 0;
  std::string text;
  bool on = false;  // Genre: the picker's genre is in the draft.
};

std::optional<Stepper> stepper_of(const DiscoverFilterView& view, const Rect& box) {
  const std::size_t row = std::min(view.row_cursor, kFilterRows.size() - 1);
  const FilterRow r = kFilterRows[row];
  Stepper s;
  s.x = value_x(r);
  s.y = row_y(row);
  if (r == FilterRow::Genre) {
    if (view.genres == nullptr || view.genres->empty()) return std::nullopt;
    const std::string& genre = (*view.genres)[std::min(view.genre_cursor, view.genres->size() - 1)];
    const std::vector<std::string>& picked = view.draft->genres;
    s.on = std::find(picked.begin(), picked.end(), genre) != picked.end();
    s.text = (s.on ? "[x] " : "[ ] ") + genre;
    s.x = 4;
    ++s.y;
  } else {
    s.text = row_value(view, r);
  }
  if (s.y >= box.h) return std::nullopt;
  return s;
}

}  // namespace

DiscoverFilterView view_of(const DiscoverFilterOverlay& overlay) {
  return {&overlay.draft,  overlay.row_cursor,     overlay.genre_cursor,
          &overlay.genres, overlay.genres_loading, overlay.genres_failed};
}

void draw_discover_filters(const DiscoverFilterView& view, const Rect& area, CellBuffer& buf) {
  if (area.w == 0 || area.h == 0 || view.draft == nullptr) return;

  const std::optional<Rect> box = box_in(area);
  if (!box.has_value()) {
    const int row = area.h / 2;
    const Rect strip{area.x, area.y + row, area.w, 1};
    buf.fill(strip, theme::elevated);
    draw_centered(buf, area, row, "discover filters: esc to close", theme::fg2, theme::elevated);
    return;
  }
  const Rect& modal = *box;
  buf.fill(modal, theme::elevated);

  draw_centered(buf, modal, 0, "Discover Filters", theme::hot, theme::elevated, Style::Bold);

  for (std::size_t i = 0; i < kFilterRows.size(); ++i) {
    const FilterRow r = kFilterRows[i];
    const bool active = i == view.row_cursor;
    const int y = row_y(i);
    if (y >= modal.h) break;
    buf.put_str(modal.x + 2, modal.y + y, row_label(r), active ? theme::focus : theme::fg2,
                theme::elevated, active ? Style::Bold : Style::None);
    const int max_val_cols = std::max(0, modal.w - value_x(r) - 2);
    buf.put_str(modal.x + value_x(r), modal.y + y,
                truncate_to_cols(row_value(view, r), max_val_cols), theme::fg, theme::elevated);
  }

  if (const std::optional<Stepper> s = stepper_of(view, modal); s.has_value()) {
    const int y = modal.y + s->y;
    buf.put_str(modal.x + s->x - 1, y, "\xE2\x80\xB9", theme::focus, theme::elevated);
    const bool genre = kFilterRows[view.row_cursor] == FilterRow::Genre;
    const int x = buf.put_str(modal.x + s->x, y, s->text,
                              genre && !s->on ? theme::fg2 : theme::fg, theme::elevated);
    buf.put_str(x, y, "\xE2\x80\xBA", theme::focus, theme::elevated);
  }

  const int hint_y = modal.h - 2;
  draw_centered(buf, modal, hint_y,
               "jk row \xC2\xB7 hl cycle \xC2\xB7 space toggle genre \xC2\xB7 c clear",
               theme::fg2, theme::elevated, Style::Italic);
  draw_centered(buf, modal, hint_y + 1, "enter apply \xC2\xB7 esc cancel", theme::fg2,
               theme::elevated, Style::Italic);
}

std::optional<FilterHit> discover_filter_at(const DiscoverFilterView& view, const Rect& area,
                                            int x, int y) {
  if (view.draft == nullptr) return std::nullopt;
  const std::optional<Rect> box = box_in(area);
  if (!box.has_value()) return std::nullopt;
  const int bx = x - box->x;
  const int by = y - box->y;
  if (bx < 0 || bx >= box->w || by < 0 || by >= box->h - 2) return std::nullopt;

  if (const std::optional<Stepper> s = stepper_of(view, *box); s.has_value() && by == s->y) {
    const int end = s->x + str_width(s->text);
    if (bx == s->x - 1 || bx == s->x - 2) return FilterHit{FilterHit::Part::Prev, view.row_cursor};
    if (bx == end || bx == end + 1) return FilterHit{FilterHit::Part::Next, view.row_cursor};
    if (kFilterRows[view.row_cursor] == FilterRow::Genre) {
      if (bx < s->x || bx > end) return std::nullopt;
      return FilterHit{FilterHit::Part::Genre, view.row_cursor};
    }
  }
  for (std::size_t i = 0; i < kFilterRows.size(); ++i) {
    if (by == row_y(i)) return FilterHit{FilterHit::Part::Row, i};
  }
  return std::nullopt;
}

void cycle_year(std::optional<std::uint32_t>& year, std::int64_t delta,
               std::uint32_t current_year) {
  constexpr std::uint32_t kFloor = 1960;
  if (!year.has_value()) {
    year = delta > 0 ? kFloor : current_year;
    return;
  }
  const std::int64_t next = static_cast<std::int64_t>(*year) + delta;
  if (next < static_cast<std::int64_t>(kFloor) || next > static_cast<std::int64_t>(current_year)) {
    year = std::nullopt;
    return;
  }
  year = static_cast<std::uint32_t>(next);
}

void cycle_status(std::optional<std::string>& status, std::int64_t delta) {
  const std::int64_t n = static_cast<std::int64_t>(kStatusCycle.size());
  if (!status.has_value()) {
    if (delta > 0) {
      status = kStatusCycle.front();
    } else {
      status = kStatusCycle.back();
    }
    return;
  }
  std::int64_t idx = -1;
  for (std::int64_t i = 0; i < n; ++i) {
    if (*status == kStatusCycle[static_cast<std::size_t>(i)]) {
      idx = i;
      break;
    }
  }
  const std::int64_t next = (idx < 0 ? 0 : idx) + delta;
  if (next < 0 || next >= n) {
    status = std::nullopt;
    return;
  }
  status = kStatusCycle[static_cast<std::size_t>(next)];
}

void cycle_min_score(std::optional<std::uint32_t>& score, std::int64_t delta) {
  const std::int64_t n = static_cast<std::int64_t>(kMinScoreCycle.size());
  if (!score.has_value()) {
    if (delta > 0) {
      score = kMinScoreCycle.front();
    } else {
      score = kMinScoreCycle.back();
    }
    return;
  }
  std::int64_t idx = -1;
  for (std::int64_t i = 0; i < n; ++i) {
    if (*score == kMinScoreCycle[static_cast<std::size_t>(i)]) {
      idx = i;
      break;
    }
  }
  const std::int64_t next = (idx < 0 ? 0 : idx) + delta;
  if (next < 0 || next >= n) {
    score = std::nullopt;
    return;
  }
  score = kMinScoreCycle[static_cast<std::size_t>(next)];
}

void toggle_genre(std::vector<std::string>& genres, const std::string& genre) {
  auto it = std::find(genres.begin(), genres.end(), genre);
  if (it != genres.end()) {
    genres.erase(it);
  } else {
    genres.push_back(genre);
  }
}

}  // namespace shigoku::tui
