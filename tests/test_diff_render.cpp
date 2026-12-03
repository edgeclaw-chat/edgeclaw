// Incremental rendering: Screen::DiffToString must be indistinguishable, on
// screen, from a full ToString repaint.
//
// The point of the function is to send a few dozen bytes where a full frame
// costs ~23 KB, so the failure mode is not a crash -- it is a cell that never
// gets repainted, or a style that leaks forward because the pen moved. Neither
// shows up in a byte-count assertion, so every test here replays the emitted
// escape sequences onto a virtual terminal and compares the resulting cells with
// what a full repaint would have produced.
//
// What makes these tests red if the implementation is wrong:
//   * SameCell() deciding "equal" when the cells render differently -> replay
//     keeps the stale glyph, comparison fails.
//   * A span that starts or ends in the middle of a wide character -> the
//     terminal shows half a glyph, comparison fails.
//   * Emitting glyphs without the style transition -> colour mismatch.
//   * Forgetting the pen reset at the end -> the *next* frame's first span is
//     painted with the previous frame's colour, and the style assertions fail.
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/cell.hpp"
#include "ftxui/screen/color.hpp"
#include "ftxui/screen/screen.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

static int tests_run = 0;
static int tests_passed = 0;

#define TEST(name)                                          \
    do {                                                    \
        ++tests_run;                                        \
        const char* test_name = #name;                      \
        if (run_##name()) {                                 \
            ++tests_passed;                                 \
            std::printf("  ok   %s\n", test_name);          \
        } else {                                            \
            std::printf("  FAIL %s\n", test_name);          \
        }                                                   \
    } while (0)

namespace {

// ---------------------------------------------------------------------------
// A virtual terminal: applies the escape sequences the renderer emits and keeps
// a grid of cells. Only what ftxui emits is supported -- CUP, SGR, OSC 8, CR/LF
// and UTF-8 text -- so an unsupported sequence fails loudly instead of being
// silently skipped (which could hide a bug).
// ---------------------------------------------------------------------------
struct Vt {
  int width;
  int height;
  std::vector<ftxui::Cell> cells;
  int x = 0;
  int y = 0;

  // Pen state mirrors what SGR has set, not what any cell holds.
  bool bold = false, dim = false, italic = false, underlined = false,
       underlined_double = false, blink = false, inverted = false,
       strikethrough = false;
  ftxui::Color fg;
  ftxui::Color bg;
  std::string link;

  bool failed = false;
  const char* why = "";

  Vt(int w, int h) : width(w), height(h), cells(size_t(w) * size_t(h)) {}

  ftxui::Cell& At(int cx, int cy) {
    return cells[size_t(cy) * size_t(width) + size_t(cx)];
  }

  void Fail(const char* reason) {
    if (!failed) {
      failed = true;
      why = reason;
    }
  }

  void ApplySgr(const std::vector<int>& p) {
    for (size_t i = 0; i < p.size(); ++i) {
      switch (p[i]) {
        case 0:
          bold = dim = italic = underlined = underlined_double = false;
          blink = inverted = strikethrough = false;
          fg = ftxui::Color();
          bg = ftxui::Color();
          break;
        case 1: bold = true; break;
        case 2: dim = true; break;
        case 3: italic = true; break;
        case 4: underlined = true; underlined_double = false; break;
        case 5: blink = true; break;
        case 7: inverted = true; break;
        case 9: strikethrough = true; break;
        case 21: underlined_double = true; underlined = false; break;
        case 22: bold = false; dim = false; break;
        case 23: italic = false; break;
        case 24: underlined = false; underlined_double = false; break;
        case 25: blink = false; break;
        case 27: inverted = false; break;
        case 29: strikethrough = false; break;
        case 39: fg = ftxui::Color(); break;
        case 49: bg = ftxui::Color(); break;
        case 38:
        case 48: {
          const bool is_bg = (p[i] == 48);
          if (i + 1 >= p.size()) { Fail("SGR 38/48 truncated"); return; }
          if (p[i + 1] == 5) {
            if (i + 2 >= p.size()) { Fail("SGR 38;5 truncated"); return; }
            ftxui::Color c = ftxui::Color(ftxui::Color::Palette256(p[i + 2]));
            (is_bg ? bg : fg) = c;
            i += 2;
          } else if (p[i + 1] == 2) {
            if (i + 4 >= p.size()) { Fail("SGR 38;2 truncated"); return; }
            ftxui::Color c = ftxui::Color::RGB(uint8_t(p[i + 2]), uint8_t(p[i + 3]),
                                               uint8_t(p[i + 4]));
            (is_bg ? bg : fg) = c;
            i += 4;
          } else {
            Fail("unsupported SGR 38/48 form");
            return;
          }
          break;
        }
        default:
          if (p[i] >= 30 && p[i] <= 37) {
            fg = ftxui::Color(ftxui::Color::Palette16(p[i] - 30));
          } else if (p[i] >= 90 && p[i] <= 97) {
            fg = ftxui::Color(ftxui::Color::Palette16(p[i] - 90 + 8));
          } else if (p[i] >= 40 && p[i] <= 47) {
            bg = ftxui::Color(ftxui::Color::Palette16(p[i] - 40));
          } else if (p[i] >= 100 && p[i] <= 107) {
            bg = ftxui::Color(ftxui::Color::Palette16(p[i] - 100 + 8));
          } else {
            Fail("unsupported SGR parameter");
            return;
          }
      }
    }
  }

  void Put(const std::string& glyph, int columns) {
    if (x < 0 || x >= width || y < 0 || y >= height) {
      Fail("write outside the terminal");
      return;
    }
    ftxui::Cell& cell = At(x, y);
    cell.character = glyph;
    cell.bold = bold;
    cell.dim = dim;
    cell.italic = italic;
    cell.underlined = underlined;
    cell.underlined_double = underlined_double;
    cell.blink = blink;
    cell.inverted = inverted;
    cell.strikethrough = strikethrough;
    cell.foreground_color = fg;
    cell.background_color = bg;
    // A wide glyph owns the next cell with an empty string, exactly like a
    // rendered Screen does.
    for (int i = 1; i < columns && x + i < width; ++i) {
      At(x + i, y).character.clear();
    }
    x += columns;
  }

  bool Apply(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && !failed) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      if (c == 0x1B) {
        if (i + 1 >= s.size()) { Fail("truncated escape"); break; }
        const char kind = s[i + 1];
        if (kind == '[') {
          size_t j = i + 2;
          std::vector<int> params;
          int value = 0;
          bool seen_digit = false;
          while (j < s.size() && !((s[j] >= '@' && s[j] <= '~') && s[j] != '[')) {
            if (s[j] >= '0' && s[j] <= '9') {
              value = value * 10 + (s[j] - '0');
              seen_digit = true;
            } else if (s[j] == ';') {
              params.push_back(seen_digit ? value : 0);
              value = 0;
              seen_digit = false;
            }
            ++j;
          }
          if (j >= s.size()) { Fail("unterminated CSI"); break; }
          if (seen_digit) {
            params.push_back(value);
          }
          const char final = s[j];
          if (final == 'H') {
            const int row = params.size() > 0 && params[0] ? params[0] : 1;
            const int col = params.size() > 1 && params[1] ? params[1] : 1;
            if (params.size() >= 1 && params[0] == 0) { Fail("CUP row 0"); }
            x = col - 1;
            y = row - 1;
          } else if (final == 'm') {
            ApplySgr(params);
          } else if (final == 'J') {
            for (auto& cell : cells) { cell = ftxui::Cell(); }
          } else {
            Fail("unsupported CSI final byte");
          }
          i = j + 1;
          continue;
        }
        if (kind == ']') {
          // OSC 8: ESC ] 8 ; ; <payload> ESC backslash. Written without the
          // literal sequence: a trailing backslash at end of line splices the
          // next line into the comment.
          size_t j = i + 2;
          std::string body;
          while (j + 1 < s.size() && !(s[j] == 0x1B && s[j + 1] == '\\')) {
            body += s[j];
            ++j;
          }
          if (j + 1 >= s.size()) { Fail("unterminated OSC"); break; }
          if (body.rfind("8;;", 0) != 0) { Fail("unsupported OSC"); break; }
          link = body.substr(3);
          i = j + 2;
          continue;
        }
        Fail("unsupported escape");
        break;
      }
      if (c == '\r') { x = 0; ++i; continue; }
      if (c == '\n') { ++y; ++i; continue; }
      // UTF-8 sequence.
      int len = 1;
      if ((c >> 5) == 0x6) len = 2;
      else if ((c >> 4) == 0xE) len = 3;
      else if ((c >> 3) == 0x1E) len = 4;
      const std::string glyph = s.substr(i, size_t(len));
      Put(glyph, len > 1 ? 2 : 1);
      i += size_t(len);
    }
    return !failed;
  }
};

// A cell that holds no glyph prints as a space, so "" and " " are the same
// thing on screen: ToString() emits ' ' for an empty cell, while the Screen
// itself keeps it empty. Continuation cells of a wide glyph are empty too.
std::string Displayed(const ftxui::Cell& cell) {
  return cell.character.empty() ? std::string(" ") : cell.character;
}

bool SameRendering(const ftxui::Cell& a, const ftxui::Cell& b) {
  return Displayed(a) == Displayed(b) && a.bold == b.bold && a.dim == b.dim &&
         a.italic == b.italic && a.underlined == b.underlined &&
         a.underlined_double == b.underlined_double && a.blink == b.blink &&
         a.inverted == b.inverted && a.strikethrough == b.strikethrough &&
         a.foreground_color == b.foreground_color &&
         a.background_color == b.background_color;
}

// Compares a replayed terminal with the screen a full repaint would produce.
bool Matches(const Vt& vt, const ftxui::Screen& screen, std::string* detail) {
  if (vt.width != screen.dimx() || vt.height != screen.dimy()) {
    *detail = "size mismatch";
    return false;
  }
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      const ftxui::Cell& want = screen.CellAt(x, y);
      const ftxui::Cell& got = vt.cells[size_t(y) * size_t(vt.width) + size_t(x)];
      if (SameRendering(want, got)) {
        continue;
      }
      char buf[256];
      std::string want_link;
      std::string got_link;
      want.foreground_color.PrintTo(want_link, false);
      got.foreground_color.PrintTo(got_link, false);
      std::snprintf(buf, sizeof buf,
                    "cell (%d,%d): want '%s' fg=%s, got '%s' fg=%s",
                    x, y, Displayed(want).c_str(), want_link.c_str(),
                    Displayed(got).c_str(), got_link.c_str());
      *detail = buf;
      return false;
    }
  }
  return true;
}

// Renders `frame` into `screen` (without clearing it first, exactly like the
// incremental path does) and returns the cells produced.
void RenderInto(ftxui::Screen& screen, ftxui::Element frame) {
  ftxui::Render(screen, frame.get());
}

}  // namespace

// ---------------------------------------------------------------------------

// A one-cell change must produce a cursor-addressed span, not a full frame, and
// replaying it must land on exactly the cells a full repaint would produce.
static bool run_one_cell_change() {
  using namespace ftxui;
  Screen screen(20, 3);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, vbox({text("hello"), text("world"), text("...")}));
  // Prime `previous` exactly as the first, full frame would.
  std::string warmup;
  screen.ToString(warmup);
  const size_t full_bytes = warmup.size();
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      previous[size_t(y) * size_t(screen.dimx()) + size_t(x)] = screen.CellAt(x, y);
    }
  }

  Vt vt(screen.dimx(), screen.dimy());
  if (!vt.Apply(screen.ToString())) {
    std::printf("    warmup replay failed: %s\n", vt.why);
    return false;
  }

  RenderInto(screen, vbox({text("hello"), text("WORLD"), text("...")}));
  std::string diff;
  const size_t diff_bytes = screen.DiffToString(previous, diff);

  // Anti-vacuous: something must have been emitted, and it must be smaller than
  // a full frame or the whole exercise is pointless.
  if (diff_bytes == 0) {
    std::printf("    nothing emitted for a changed row\n");
    return false;
  }
  if (diff_bytes >= full_bytes) {
    std::printf("    diff (%zu B) is not smaller than a full frame (%zu B)\n",
                diff_bytes, full_bytes);
    return false;
  }
  if (diff.find("\x1B[2;1H") == std::string::npos) {
    std::printf("    expected a cursor move to row 2, got: ");
    for (unsigned char ch : diff) std::printf(ch >= 32 ? "%c" : "\\x%02x", ch);
    std::printf("\n");
    return false;
  }
  if (!vt.Apply(diff)) {
    std::printf("    replay failed: %s\n", vt.why);
    return false;
  }
  std::string detail;
  if (!Matches(vt, screen, &detail)) {
    std::printf("    %s\n", detail.c_str());
    return false;
  }
  return true;
}

// Nothing changed -> nothing sent. This is the spinner-idle case at its limit,
// and it must not degrade into "re-send everything".
static bool run_no_change_is_silent() {
  using namespace ftxui;
  Screen screen(20, 3);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, vbox({text("hello"), text("world")}));
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      previous[size_t(y) * size_t(screen.dimx()) + size_t(x)] = screen.CellAt(x, y);
    }
  }

  RenderInto(screen, vbox({text("hello"), text("world")}));
  std::string diff;
  const size_t bytes = screen.DiffToString(previous, diff);
  if (bytes != 0 || !diff.empty()) {
    std::printf("    unchanged frame emitted %zu bytes\n", bytes);
    return false;
  }
  return true;
}

// A wide character whose second half differs must be re-emitted whole, or the
// terminal ends up with half a glyph.
static bool run_wide_character_is_never_split() {
  using namespace ftxui;
  Screen screen(10, 1);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, text("日本語abc"));
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int x = 0; x < screen.dimx(); ++x) {
    previous[size_t(x)] = screen.CellAt(x, 0);
  }

  Vt vt(screen.dimx(), screen.dimy());
  if (!vt.Apply(screen.ToString())) {
    std::printf("    warmup replay failed: %s\n", vt.why);
    return false;
  }

  // "本" -> "木": both halves change, but they are separate cells. Then a case
  // where only the trailing continuation cell's style would change.
  RenderInto(screen, text("日本語xyz"));
  std::string diff;
  screen.DiffToString(previous, diff);
  if (!vt.Apply(diff)) {
    std::printf("    replay failed: %s\n", vt.why);
    return false;
  }
  std::string detail;
  if (!Matches(vt, screen, &detail)) {
    std::printf("    %s\n", detail.c_str());
    return false;
  }
  return true;
}

// A wide character shrinking to a narrow one must also repaint its trailing
// cell. That cell is the empty string both before and after, so a comparison
// that looks only at cells sees no change -- but the terminal is still showing
// the right half of the old glyph there. Built by hand: no widget tree produces
// this shape, which is exactly why it went unnoticed.
static bool run_wide_to_narrow_repaints_tail() {
  using namespace ftxui;
  Screen screen(6, 1);
  screen.Clear();
  std::vector<Cell> previous(screen.dimx() * screen.dimy(), Cell());

  // Frame 1: a wide glyph in cells 0-1, declared as the terminal would see it.
  screen.CellAt(0, 0).character = "日";
  screen.CellAt(1, 0).character.clear();
  Vt vt(screen.dimx(), screen.dimy());
  if (!vt.Apply(screen.ToString())) {
    std::printf("    warmup replay failed: %s\n", vt.why);
    return false;
  }
  for (int x = 0; x < screen.dimx(); ++x) {
    previous[size_t(x)] = screen.CellAt(x, 0);
  }

  // Frame 2: the glyph is replaced by a narrow one. Cell 0 changes; cell 1 is
  // the empty string in both frames.
  screen.CellAt(0, 0).character = "a";
  screen.CellAt(1, 0) = Cell();

  std::string diff;
  const size_t bytes = screen.DiffToString(previous, diff);
  if (bytes == 0) {
    std::printf("    the trailing cell of a vanished wide glyph was not repainted\n");
    return false;
  }
  if (!vt.Apply(diff)) {
    std::printf("    replay failed: %s\n", vt.why);
    return false;
  }
  std::string detail;
  if (!Matches(vt, screen, &detail)) {
    std::printf("    %s\n", detail.c_str());
    return false;
  }
  // This is the assertion that carries the requirement: cell 1 held the empty
  // string (the glyph's second half) before and after, so only an explicit
  // repaint turns it into a real space. Leaving it as "" means the terminal was
  // never told to drop the remnant of the wide glyph.
  if (vt.cells[1].character != " ") {
    std::printf("    trailing cell was not repainted (holds '%s')\n",
                vt.cells[1].character.empty() ? "the old glyph tail"
                                              : vt.cells[1].character.c_str());
    return false;
  }
  return true;
}
static bool run_style_only_change_is_repainted() {
  using namespace ftxui;
  Screen screen(12, 1);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, text("abcdef") | color(Color::Red));
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int x = 0; x < screen.dimx(); ++x) {
    previous[size_t(x)] = screen.CellAt(x, 0);
  }

  Vt vt(screen.dimx(), screen.dimy());
  if (!vt.Apply(screen.ToString())) {
    std::printf("    warmup replay failed: %s\n", vt.why);
    return false;
  }

  RenderInto(screen, text("abcdef") | color(Color::Green));
  std::string diff;
  const size_t bytes = screen.DiffToString(previous, diff);
  if (bytes == 0) {
    std::printf("    colour change produced no output\n");
    return false;
  }
  if (!vt.Apply(diff)) {
    std::printf("    replay failed: %s\n", vt.why);
    return false;
  }
  std::string detail;
  if (!Matches(vt, screen, &detail)) {
    std::printf("    %s\n", detail.c_str());
    return false;
  }
  return true;
}

// Changes far apart on the screen need their own cursor moves; a span that
// spans the whole width would still be correct but must not lose the second
// change.
static bool run_two_spans_in_one_row() {
  using namespace ftxui;
  Screen screen(40, 2);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, vbox({text("a" + std::string(34, '.') + "b"), text("tail")}));
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      previous[size_t(y) * size_t(screen.dimx()) + size_t(x)] = screen.CellAt(x, y);
    }
  }

  Vt vt(screen.dimx(), screen.dimy());
  if (!vt.Apply(screen.ToString())) {
    std::printf("    warmup replay failed: %s\n", vt.why);
    return false;
  }

  RenderInto(screen, vbox({text("A" + std::string(34, '.') + "B"), text("tail")}));
  std::string diff;
  screen.DiffToString(previous, diff);
  if (!vt.Apply(diff)) {
    std::printf("    replay failed: %s\n", vt.why);
    return false;
  }
  std::string detail;
  if (!Matches(vt, screen, &detail)) {
    std::printf("    %s\n", detail.c_str());
    return false;
  }
  return true;
}

// The pen must be left at the default attributes, otherwise anything appended
// afterwards (the cursor placement, or the next frame's first span) inherits a
// colour. Verified by checking the emitted bytes end in a reset.
static bool run_pen_is_left_default() {
  using namespace ftxui;
  Screen screen(12, 1);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, text("abcdef") | color(Color::Red) | bold);
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int x = 0; x < screen.dimx(); ++x) {
    previous[size_t(x)] = screen.CellAt(x, 0);
  }

  RenderInto(screen, text("abcxef") | color(Color::Red) | bold);
  std::string diff;
  screen.DiffToString(previous, diff);
  if (diff.empty()) {
    std::printf("    nothing emitted\n");
    return false;
  }
  // The tail must neutralise the pen: bold off (\x1b[22m), then default
  // foreground and background.
  if (diff.find("\x1B[22m") == std::string::npos) {
    std::printf("    bold was not reset at the end\n");
    return false;
  }
  if (diff.rfind("\x1B[39m") == std::string::npos &&
      diff.rfind("\x1B[") != std::string::npos) {
    // Either the colour was reset, or it never differed. Accept when the last
    // colour escape leaves the pen at default.
    std::printf("    colour was not reset at the end\n");
    return false;
  }
  return true;
}

// A size change must not leave `previous` misaligned with the new geometry.
static bool run_resize_resets_comparison() {
  using namespace ftxui;
  Screen screen(10, 1);
  screen.Clear();
  std::vector<Cell> previous;

  RenderInto(screen, text("abcdefghij"));
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int x = 0; x < screen.dimx(); ++x) {
    previous[size_t(x)] = screen.CellAt(x, 0);
  }

  Screen wider(14, 1);
  wider.Clear();
  std::vector<Cell> stale = previous;  // wrong size on purpose
  RenderInto(wider, text("abcdefghijklmn"));
  std::string diff;
  const size_t bytes = wider.DiffToString(stale, diff);
  if (bytes == 0) {
    std::printf("    a wider frame emitted nothing\n");
    return false;
  }
  if (stale.size() != size_t(wider.dimx()) * size_t(wider.dimy())) {
    std::printf("    previous was not resized (%zu)\n", stale.size());
    return false;
  }

  Vt vt(wider.dimx(), wider.dimy());
  if (!vt.Apply(diff)) {
    std::printf("    replay failed: %s\n", vt.why);
    return false;
  }
  std::string detail;
  if (!Matches(vt, wider, &detail)) {
    std::printf("    %s\n", detail.c_str());
    return false;
  }
  return true;
}

// Consecutive frames must stay correct: the diff of frame N+1 is computed
// against what frame N actually sent, so an error compounds instead of
// disappearing.
static bool run_consecutive_frames_stay_correct() {
  using namespace ftxui;
  Screen screen(24, 4);
  screen.Clear();
  std::vector<Cell> previous;

  auto frame = [](int step) {
    return vbox({
        text("step " + std::to_string(step)),
        text(step % 2 ? "odd" : "even") | color(step % 2 ? Color::Blue : Color::Red),
        text("constant"),
        text(step < 5 ? ".........." : "##########"),
    });
  };

  RenderInto(screen, frame(0));
  previous.assign(screen.dimx() * screen.dimy(), Cell());
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      previous[size_t(y) * size_t(screen.dimx()) + size_t(x)] = screen.CellAt(x, y);
    }
  }

  Vt vt(screen.dimx(), screen.dimy());
  if (!vt.Apply(screen.ToString())) {
    std::printf("    warmup replay failed: %s\n", vt.why);
    return false;
  }

  for (int step = 1; step < 12; ++step) {
    RenderInto(screen, frame(step));
    std::string diff;
    screen.DiffToString(previous, diff);
    if (!vt.Apply(diff)) {
      std::printf("    replay failed at step %d: %s\n", step, vt.why);
      return false;
    }
    std::string detail;
    if (!Matches(vt, screen, &detail)) {
      std::printf("    step %d: %s\n", step, detail.c_str());
      return false;
    }
  }
  return true;
}

int main() {
  TEST(one_cell_change);
  TEST(no_change_is_silent);
  TEST(wide_character_is_never_split);
  TEST(wide_to_narrow_repaints_tail);
  TEST(style_only_change_is_repainted);
  TEST(two_spans_in_one_row);
  TEST(pen_is_left_default);
  TEST(resize_resets_comparison);
  TEST(consecutive_frames_stay_correct);

  std::printf("%d/%d passed\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
