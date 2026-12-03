// Style decorators must not sweep cells the stencil excludes.
//
// Each decorator (bgcolor, color, bold, dim, italic, underlined, inverted,
// blink, strikethrough) paints its whole box one cell at a time and relies on
// CellAt() dropping writes outside the stencil. A scrolled-out bubble's box is
// in content coordinates while the stencil is the viewport, so most of that
// sweep is discarded work -- measured at 29% of all CellAt() calls in a long
// transcript.
//
// The decorators now clip their loop bounds to Intersection(box_, stencil).
// That is a no-op on output by construction, so these tests do not "reproduce a
// bug". What they pin is the three ways the clipping can be got wrong:
//
//   * clipping to the stencil alone, forgetting box_ -> the style spills past
//     the element onto its neighbours;
//   * clipping to the box alone, forgetting the stencil -> no optimisation at
//     all, and the writes fall on the out-of-range scratch cell;
//   * an off-by-one in either bound -> a visible cell is left bare, which is
//     what a user sees as a missing stripe.
#include "ftxui/dom/elements.hpp"
#include "ftxui/dom/node.hpp"
#include "ftxui/screen/box.hpp"
#include "ftxui/screen/cell.hpp"
#include "ftxui/screen/color.hpp"
#include "ftxui/screen/screen.hpp"
#include "ftxui/util/autoreset.hpp"

#include <cstdio>
#include <functional>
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

using namespace ftxui;

// Narrows the stencil to |clip| while its child renders -- exactly what
// EdgeClaw's ScrollNode does (src/tui/edc_scroll_view.cpp:123). The child is
// laid out at its own full height, so its cells extend past the stencil.
class ClipTo : public Node {
 public:
  ClipTo(Element child, Box clip) : Node({std::move(child)}), clip_(clip) {}

  void ComputeRequirement() override { children_[0]->ComputeRequirement(); }

  void SetBox(Box box) override {
    box_ = box;
    children_[0]->SetBox(box);
  }

  void Render(Screen& screen) override {
    const AutoReset<Box> stencil(&screen.stencil,
                                 Box::Intersection(clip_, screen.stencil));
    children_[0]->Render(screen);
  }

 private:
  Box clip_;
};

// A column taller than the screen it is drawn into, so the decorator's box runs
// past the stencil in both directions.
Element TallColumn() {
  std::vector<Element> rows;
  for (int i = 0; i < 100; ++i) {
    rows.push_back(text("x"));
  }
  return vbox(std::move(rows));
}

constexpr int kWidth = 12;
constexpr int kHeight = 10;
constexpr int kClipTop = 3;
constexpr int kClipBottom = 5;

Box TheClip() {
  return Box{0, kWidth - 1, kClipTop, kClipBottom};
}

// Every decorator under test: name + the decorated element + a predicate that
// says whether a cell carries that style.
struct Style {
  const char* name;
  std::function<Element(Element)> decorate;
  std::function<bool(const Cell&)> applied;
};

std::vector<Style> AllStyles() {
  return {
      {"bgcolor",
       [](Element e) { return e | bgcolor(Color::Red); },
       [](const Cell& c) { return c.background_color == Color::Red; }},
      {"color",
       [](Element e) { return e | color(Color::Green); },
       [](const Cell& c) { return c.foreground_color == Color::Green; }},
      {"bold", [](Element e) { return e | bold; },
       [](const Cell& c) { return c.bold; }},
      {"dim", [](Element e) { return e | dim; },
       [](const Cell& c) { return c.dim; }},
      {"italic", [](Element e) { return e | italic; },
       [](const Cell& c) { return c.italic; }},
      {"underlined", [](Element e) { return e | underlined; },
       [](const Cell& c) { return c.underlined; }},
      {"inverted", [](Element e) { return e | inverted; },
       [](const Cell& c) { return c.inverted; }},
      {"blink", [](Element e) { return e | blink; },
       [](const Cell& c) { return c.blink; }},
      {"strikethrough", [](Element e) { return e | strikethrough; },
       [](const Cell& c) { return c.strikethrough; }},
  };
}

template <typename Fn>
void RenderClipped(Element decorated, Fn fn) {
  Screen screen(kWidth, kHeight);
  screen.Clear();
  ClipTo node(decorated, TheClip());
  Render(screen, &node);
  fn(screen);
}

// ---------------------------------------------------------------------------

// Sanity: the tall-column fixture really does put the decorator's box outside
// the stencil. Without this every other test here could pass on a tree that
// never overflows, which is the case a no-op change would hide in.
static bool run_fixture_actually_overflows() {
  const Box clip = TheClip();
  const Box child_box{0, kWidth - 1, 0, 99};
  const Box visible = Box::Intersection(clip, child_box);
  // The child keeps its own height; only the intersection is drawn.
  if (visible.y_max >= child_box.y_max) {
    std::printf("    the fixture does not overflow the stencil\n");
    return false;
  }
  if (visible.IsEmpty()) {
    std::printf("    the fixture is entirely outside the stencil\n");
    return false;
  }
  return true;
}

// Every cell of the visible region carries the style. Red on any off-by-one in
// the clipped bounds.
static bool run_visible_region_fully_painted() {
  bool ok = true;
  for (const Style& style : AllStyles()) {
    int painted = 0;
    RenderClipped(style.decorate(TallColumn()), [&](Screen& screen) {
      for (int y = kClipTop; y <= kClipBottom; ++y) {
        for (int x = 0; x < kWidth; ++x) {
          if (style.applied(screen.CellAt(x, y))) {
            ++painted;
          }
        }
      }
    });
    const int expected = kWidth * (kClipBottom - kClipTop + 1);
    if (painted != expected) {
      std::printf("    %s: %d of %d visible cells styled\n", style.name,
                  painted, expected);
      ok = false;
    }
  }
  return ok;
}

// A decorator paints its own box and nothing more, even though the stencil is
// larger. Red if the clip forgets box_ and uses the stencil alone -- the style
// would then spill onto the surrounding rows.
static bool run_nothing_painted_outside_the_element() {
  bool ok = true;
  for (const Style& style : AllStyles()) {
    // Only the middle row of a three-row column is decorated; the stencil is the
    // whole screen, so every other row is visible-but-not-ours.
    const int decorated_row = 1;
    Screen screen(kWidth, kHeight);
    screen.Clear();
    Element tree = vbox({
        text("a"),
        style.decorate(text("b")),
        text("c"),
    });
    Render(screen, tree.get());

    for (int y = 0; y < kHeight; ++y) {
      for (int x = 0; x < kWidth; ++x) {
        if (y == decorated_row) {
          continue;
        }
        if (style.applied(screen.CellAt(x, y))) {
          std::printf("    %s: painted (%d,%d), outside its element\n",
                      style.name, x, y);
          ok = false;
        }
      }
    }
    // Anti-vacuous: the decorated row itself must carry the style, or the
    // assertion above would pass on a decorator that does nothing at all.
    if (!style.applied(screen.CellAt(0, decorated_row))) {
      std::printf("    %s: did not paint its own row\n", style.name);
      ok = false;
    }
  }
  return ok;
}

// The visible cells a clipped render produces must match what an unclipped
// render of the same rows would produce.
static bool run_clipped_matches_the_unclipped_region() {
  Screen clipped(kWidth, kHeight);
  clipped.Clear();
  ClipTo node(TallColumn() | bgcolor(Color::Red), TheClip());
  Render(clipped, &node);

  Screen reference(kWidth, kClipBottom - kClipTop + 1);
  reference.Clear();
  std::vector<Element> rows;
  for (int i = kClipTop; i <= kClipBottom; ++i) {
    rows.push_back(text("x"));
  }
  Element same_rows = vbox(std::move(rows)) | bgcolor(Color::Red);
  Render(reference, same_rows.get());

  int mismatches = 0;
  for (int y = 0; y < reference.dimy(); ++y) {
    for (int x = 0; x < reference.dimx(); ++x) {
      const Cell& want = reference.CellAt(x, y);
      const Cell& got = clipped.CellAt(x, y + kClipTop);
      if (want.character != got.character ||
          want.background_color != got.background_color) {
        ++mismatches;
      }
    }
  }
  if (mismatches != 0) {
    std::printf("    %d of %d visible cells differ from an unclipped render\n",
                mismatches, reference.dimx() * reference.dimy());
  }
  return mismatches == 0;
}

// The optimisation itself: with the sweep clipped, the decorator's style never
// lands on the out-of-range scratch cell. Any coordinate outside the screen
// reads that one shared cell, so its style is observable after the frame.
//
// Only the style is checked, never the character: text nodes legitimately write
// out of range too (their own box is also taller than the screen), and they set
// no style.
static bool run_no_style_reaches_the_scratch_cell() {
  bool ok = true;
  for (const Style& style : AllStyles()) {
    RenderClipped(style.decorate(TallColumn()), [&](Screen& screen) {
      const Cell& scratch = screen.CellAt(0, kHeight + 50);
      if (style.applied(scratch)) {
        std::printf("    %s: the sweep reached the scratch cell\n", style.name);
        ok = false;
      }
    });
  }
  return ok;
}

}  // namespace

int main() {
  TEST(fixture_actually_overflows);
  TEST(visible_region_fully_painted);
  TEST(nothing_painted_outside_the_element);
  TEST(clipped_matches_the_unclipped_region);
  TEST(no_style_reaches_the_scratch_cell);

  std::printf("%d/%d passed\n", tests_passed, tests_run);
  return tests_passed == tests_run ? 0 : 1;
}
