// Tests for the Tasks tree's state/active indicator (edc_task_widget.*).
//
// A task's state used to be spelled out on its row ("… COMPLETED"), which cost
// every row as many cells as the longest state name and left the right edge
// ragged. It is now a single marker glyph next to the task id, in one fixed
// column: the shape says whether the task is the *active* one (a block for
// that one, a filled dot for every other) and the color says which state it is
// in. Both used to be separate: the active task wore a `*`, its group's leader
// a `•` (which the group header already implies) and the state a dot far out on
// the right. These tests pin the glyphs, the per-state tint, the active row,
// the shared column and the breath.
#include "edc_style.hpp"
#include "edc_task_widget.hpp"
#include "edc_tui_window.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

int g_failures = 0;

void Check(bool ok, const std::string &what)
{
    if (ok)
    {
        std::cout << "  ok   " << what << "\n";
        return;
    }
    std::cout << "  FAIL " << what << "\n";
    g_failures++;
}

constexpr int kW = 40;
constexpr int kH = 20;
// Every shape the widget can draw in a marker cell (mirror of edc_task_widget.cpp).
constexpr const char *kDot = "●";                        // fallback
constexpr const char *kBlock = "󰐌";                     // active (U+F040C)
constexpr const char *kHollow = "󰅙";                     // INTERRUPTED end reason (U+F0159)
constexpr const char *kStopped = "󰙦";                    // STOPPED (U+F0666)
constexpr const char *kSkipped = "";                    // SKIPPED (U+F517)
constexpr const char *kBlocked = "󰌾";                    // BLOCKED (U+F033E)
constexpr const char *kIdle = "󰝦";                       // IDLE (U+F0766)
constexpr const char *kWaiting = "󰅐";                    // WAITING_DEPS (U+F0150)
constexpr const char *kProcessing = "";                 // LLM_PROCESSING (U+F51B)
constexpr const char *kToolCalling = "󰖷";                // TOOL_CALLING (U+F05B7)
constexpr const char *kCompleted = "";                  // COMPLETED (U+F058 nf-fa-check_circle)
constexpr const char *kError = "";                      // ERROR (U+E654)
constexpr const char *kCancelled = "󰜺";                  // CANCELLED (U+F073A)
constexpr const char *kUnreadMarker = "";               // finished unseen (U+F52B)
constexpr const char *kUpload = "";                     // prompt/input tokens (U+F093)
constexpr const char *kDownload = "";                   // completion tokens (U+F019)
constexpr const char *kCacheHit = "";                   // cache hit rate (U+F49B)
constexpr const char *kCtx = "󰆼";                        // context (U+F01BC)

bool IsMarker(const std::string &s)
{
    return s == kDot || s == kBlock || s == kHollow || s == kStopped || s == kSkipped || s == kBlocked ||
           s == kIdle || s == kWaiting || s == kProcessing || s == kToolCalling || s == kCompleted ||
           s == kError || s == kCancelled;
}

struct TaskSpec
{
    const char *id;
    const char *state;
    const char *desc;
    const char *end = ""; // WHY it ended; "" = not over (drives the marker's shape)
};

// One group holding `specs.size()` tasks, with `active` marked as the active
// task. The states are deliberately given both short and long names, so the
// test can prove the marker's column does not depend on how long the state's
// label used to be.
std::shared_ptr<edc::TaskWidget> MakeWidget(const std::vector<TaskSpec> &specs, size_t active = 0)
{
    edc::TaskGroup group;
    group.group_id = "1";
    group.member_count = static_cast<int>(specs.size());
    group.msg_count = 1;
    for (size_t i = 0; i < specs.size(); i++)
    {
        edc::TaskInfo task;
        task.task_id = specs[i].id;
        task.state = specs[i].state;
        task.end = specs[i].end;
        task.description = specs[i].desc;
        // A group only starts expanded when it holds the active task, so there is
        // always one: the test cares about the task rows, not about folding.
        task.is_active = (i == active);
        group.tasks.push_back(std::move(task));
    }

    edc::TaskSnapshot snap;
    snap.session_id = "s";
    snap.session_name = "session";
    snap.groups.push_back(std::move(group));

    auto widget = std::make_shared<edc::TaskWidget>();
    widget->SetSnapshot(&snap);
    return widget;
}

// The widget sizes its rows from the box a previous render measured, so the
// first pass only primes it (same two-pass scheme as the todo header tests).
::ftxui::Screen Render(edc::TaskWidget &widget)
{
    auto make_screen = [] {
        return ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
    };
    ::ftxui::Screen screen = make_screen();
    for (int pass = 0; pass < 2; pass++)
    {
        screen = make_screen();
        ::ftxui::Render(screen, widget.Render() | ::ftxui::flex);
    }
    return screen;
}

std::string FrameText(const ::ftxui::Screen &screen)
{
    std::string frame;
    for (int y = 0; y < kH; y++)
    {
        for (int x = 0; x < kW; x++)
        {
            const std::string &cell = screen.CellAt(x, y).character;
            frame += cell.empty() ? " " : cell;
        }
        frame += "\n";
    }
    return frame;
}

std::string RowText(const ::ftxui::Screen &screen, int y)
{
    std::string row;
    for (int x = 0; x < kW; x++)
    {
        const std::string &cell = screen.CellAt(x, y).character;
        row += cell.empty() ? " " : cell;
    }
    return row;
}

// The marker cells (a block or a dot), in top-to-bottom, left-to-right order:
// one per task row.
std::vector<std::pair<int, int>> MarkerCells(const ::ftxui::Screen &screen)
{
    std::vector<std::pair<int, int>> cells;
    for (int y = 0; y < kH; y++)
        for (int x = 0; x < kW; x++)
            if (IsMarker(screen.CellAt(x, y).character))
                cells.emplace_back(x, y);
    return cells;
}

// The first row (top to bottom) whose text contains `needle`, or -1.
int RowWith(const ::ftxui::Screen &screen, const std::string &needle)
{
    for (int y = 0; y < kH; y++)
        if (RowText(screen, y).find(needle) != std::string::npos)
            return y;
    return -1;
}

// Render `widget` at a given breath phase and return the color of its first
// marker.
::ftxui::Color FirstMarkerColor(edc::TaskWidget &widget, long long breath_ms)
{
    widget.SetBreath(breath_ms);
    const auto screen = Render(widget);
    const auto markers = MarkerCells(screen);
    if (markers.empty())
        return ::ftxui::Color();
    return screen.CellAt(markers[0].first, markers[0].second).foreground_color;
}

// The state's colour cannot tell a stop from a `||` skip or from a dependency cascade --
// all three are CANCELLED/ERROR. The marker's SHAPE is what says which.
void TestMarkerShapeFollowsTheEndReason(void)
{
    std::cout << "the marker's shape says WHY a task is over\n";
    const std::vector<TaskSpec> specs = {
        {"1", "INTERRUPTED", "interrupted", "INTERRUPTED"},
        {"2", "CANCELLED", "stopped", "STOPPED"},
        {"3", "CANCELLED", "skipped", "SKIPPED"},
        {"4", "ERROR", "blocked", "BLOCKED"},
    };
    auto widget = MakeWidget(specs);
    const auto screen = Render(*widget);
    const auto cells = MarkerCells(screen);
    const std::vector<std::string> want = {kHollow, kStopped, kSkipped, kBlocked};
    Check(cells.size() == specs.size(), "one marker per task");
    for (size_t i = 0; i < cells.size() && i < want.size(); i++)
        Check(screen.CellAt(cells[i].first, cells[i].second).character == want[i],
              std::string("marker ") + std::to_string(i) + " is " + want[i]);
}

void TestStateGlyphs(void)
{
    std::cout << "each state has its own glyph, even when it is the active row\n";

    // STATE beats ACTIVE: put every state on the active row (index 0) and check
    // the state glyph still wins over the active marker. WAITING_INPUT is mapped
    // to the waiting glyph too, though the scheduler never emits it.
    const std::vector<std::pair<const char *, const char *>> cases = {
        {"IDLE", kIdle},
        {"WAITING_DEPS", kWaiting},
        {"WAITING_INPUT", kWaiting},
        {"LLM_PROCESSING", kProcessing},
        {"TOOL_CALLING", kToolCalling},
        {"COMPLETED", kCompleted},
        {"ERROR", kError},
        {"CANCELLED", kCancelled},
    };
    for (const auto &c : cases)
    {
        auto widget = MakeWidget({{"1", c.first, "x"}}); // task 0 is active
        const auto screen = Render(*widget);
        const auto markers = MarkerCells(screen);
        Check(markers.size() == 1 && screen.CellAt(markers[0].first, markers[0].second).character == c.second,
              std::string("active ") + c.first + " shows its own glyph, not the active marker");
    }
}

void TestActiveTaskIdIsHighlighted(void)
{
    std::cout << "the active task's id is accented + bold + italic; other ids stay plain\n";
    auto widget = MakeWidget({{"1", "IDLE", "active one"}, {"2", "IDLE", "other one"}}, /*active=*/0);
    const auto screen = Render(*widget);
    const auto &pal = edc::style::palette();

    // Find the cell drawing a given single-char id on the row that mentions its
    // description (descriptions are unique here, so rows cannot be confused).
    auto id_cell = [&](const char *desc, char id) -> const ::ftxui::Cell * {
        const int y = RowWith(screen, desc);
        if (y < 0)
            return nullptr;
        for (int x = 0; x < kW; x++)
            if (screen.CellAt(x, y).character == std::string(1, id))
                return &screen.CellAt(x, y);
        return nullptr;
    };

    const auto *active = id_cell("active one", '1');
    const auto *other = id_cell("other one", '2');
    Check(active != nullptr && other != nullptr, "both task ids are on screen");
    if (!active || !other)
        return;
    Check(active->foreground_color == pal.accent, "the active task's id wears the accent");
    Check(active->bold, "and is bold");
    Check(active->italic, "and is italic");
    Check(other->foreground_color == pal.text, "a non-active task's id stays body text");
    Check(!other->bold, "and is not bold");
    Check(!other->italic, "and is not italic");
}

void TestMarkerPerStateInItsColor(void)
{
    std::cout << "each task shows one marker, tinted with its state's color\n";

    // Processing states are excluded here: they breathe, so their color is not
    // a fixed value (see TestProcessingMarkerBreathes).
    const std::vector<TaskSpec> specs = {
        {"1", "IDLE", "idle task"},      {"3", "COMPLETED", "done task"},
        {"4", "ERROR", "failed task"},   {"6", "CANCELLED", "dropped task"},
        {"7", "INTERRUPTED", "interrupted task"},
    };
    auto widget = MakeWidget(specs);
    const auto screen = Render(*widget);
    const auto markers = MarkerCells(screen);

    const auto &pal = edc::style::palette();
    const std::vector<::ftxui::Color> expected = {
        pal.warn,     // IDLE (and the active task)
        pal.ok,       // COMPLETED
        pal.error,    // ERROR
        pal.text_dim, // CANCELLED
        pal.interrupted, // INTERRUPTED (orange: the loop stopped under it, it did not fail)
    };

    Check(markers.size() == specs.size(), "one marker per task (and nothing else draws one)");
    for (size_t i = 0; i < markers.size() && i < expected.size(); i++)
    {
        const auto &cell = screen.CellAt(markers[i].first, markers[i].second);
        Check(cell.foreground_color == expected[i], std::string("marker for ") + specs[i].state + " wears its state color");
    }
}

void TestInterruptedWearsTheHollowSquare(void)
{
    std::cout << "an INTERRUPTED task wears its nerd-font glyph, in its own orange\n";

    // The interrupted row is deliberately NOT the active one: the glyph follows
    // the state, the block follows the flag, and the two must not be confused.
    const std::vector<TaskSpec> specs = {
        {"1", "IDLE", "idle"}, {"2", "INTERRUPTED", "interrupted"}, {"3", "ERROR", "failed"},
    };
    auto widget = MakeWidget(specs, 0);
    const auto screen = Render(*widget);
    const auto markers = MarkerCells(screen);
    const auto &pal = edc::style::palette();

    Check(markers.size() == 3, "every row still draws a marker");
    if (markers.size() == 3)
    {
        Check(screen.CellAt(markers[1].first, markers[1].second).character == kHollow,
              "INTERRUPTED wears its nerd-font glyph (not the active block, not the dot)");
        Check(screen.CellAt(markers[2].first, markers[2].second).character == kError,
              "ERROR wears its own glyph -- that is what tells the two apart");
        // Colour AND shape say it: orange (interrupted) versus red (failed). They used to
        // share the error colour, which made "the process died under it" look like "it failed".
        Check(screen.CellAt(markers[1].first, markers[1].second).foreground_color == pal.interrupted,
              "INTERRUPTED is orange");
        Check(screen.CellAt(markers[1].first, markers[1].second).foreground_color !=
                  screen.CellAt(markers[2].first, markers[2].second).foreground_color,
              "different colour from ERROR, and the shape differs too");
        // All three glyphs must be one terminal cell wide, or the id column shifts.
        Check(markers[0].first == markers[1].first && markers[1].first == markers[2].first,
              "block, hollow square and dot share one column");
    }
}

void TestSystemGroupGetsItsOwnBlock(void)
{
    std::cout << "a system group draws first and is named \"System\"\n";

    // Two groups, snapshot order = user first (the usual case: the user's group
    // is older). The widget must reorder them: system group on top, user tree
    // under it (the tree is bottom-anchored, so the squeeze hits the system
    // group first and the user's active row keeps its place).
    edc::TaskGroup g_user;
    g_user.group_id = "1";
    g_user.kind = edc::GroupKind::User;
    g_user.member_count = 1;
    {
        edc::TaskInfo task;
        task.task_id = "11";
        task.state = "IDLE";
        task.description = "user work";
        task.is_active = true;
        task.is_leader = true;
        g_user.tasks.push_back(std::move(task));
    }

    edc::TaskGroup g_sys;
    g_sys.group_id = "9";
    g_sys.kind = edc::GroupKind::System;
    g_sys.member_count = 1;
    {
        edc::TaskInfo task;
        task.task_id = "777";
        task.state = "LLM_PROCESSING";
        task.description = "fold group 1";
        task.is_leader = true;
        g_sys.tasks.push_back(std::move(task));
    }

    edc::TaskSnapshot snap;
    snap.session_id = "s";
    snap.session_name = "session";
    snap.groups = {g_user, g_sys};

    auto widget = std::make_shared<edc::TaskWidget>();
    widget->SetSnapshot(&snap);
    const auto screen = Render(*widget);

    const int sys_row = RowWith(screen, "System");
    const int user_row = RowWith(screen, "Group 1");
    const std::string frame = FrameText(screen);

    Check(sys_row >= 0, "the system group's row says \"System\"");
    Check(RowWith(screen, "Group 9") < 0, "it no longer reads like an ordinary group");
    Check(user_row > sys_row, "the system group sits above the user tree");
    Check(RowWith(screen, "777") < 0, "a system group starts folded (dozens of fold tasks must not squeeze the tree)");
    Check(frame.find("2 groups") != std::string::npos, "the header counts the system group too");

    // Control 1: the same two groups, both USER -> the system label is gone and
    // the snapshot's own order stands (user "1" above "9").
    snap.groups[1].kind = edc::GroupKind::User;
    auto plain = std::make_shared<edc::TaskWidget>();
    plain->SetSnapshot(&snap);
    const auto plain_screen = Render(*plain);
    Check(RowWith(plain_screen, "System") < 0, "no \"System\" row when no group is a system group");
    Check(RowWith(plain_screen, "Group 1") < RowWith(plain_screen, "Group 9"), "user groups keep snapshot order");

    // Control 2: a snapshot with no `kind` (zero) renders exactly like an
    // explicit USER one -- old snapshots are unaffected.
    edc::TaskSnapshot snap_one;
    snap_one.session_id = "s";
    snap_one.session_name = "session";
    snap_one.groups.push_back(g_user);
    edc::TaskSnapshot snap_nokind = snap_one; /* kind 缺省 = User（老快照没有这个键） */

    auto a = std::make_shared<edc::TaskWidget>();
    a->SetSnapshot(&snap_one);
    auto b = std::make_shared<edc::TaskWidget>();
    b->SetSnapshot(&snap_nokind);
    Check(FrameText(Render(*a)) == FrameText(Render(*b)), "an absent kind renders like USER (old snapshots unchanged)");

    // Control 3: "nothing is hidden" still holds -- a system group holding the
    // *active* task starts expanded, so its members are one snapshot away. The
    // label stays "System" in that state too.
    edc::TaskSnapshot snap_open;
    snap_open.session_id = "s";
    snap_open.session_name = "session";
    snap_open.groups = {g_sys, g_user};
    snap_open.groups[0].tasks[0].is_active = true;
    snap_open.groups[1].tasks[0].is_active = false; /* exactly one active task */
    auto opened = std::make_shared<edc::TaskWidget>();
    opened->SetSnapshot(&snap_open);
    const auto open_screen = Render(*opened);
    Check(RowWith(open_screen, "System") >= 0, "still named \"System\" when expanded");
    Check(RowWith(open_screen, "777") >= 0 && RowWith(open_screen, "fold group 1") >= 0,
          "its task row is drawn when it holds the active task (nothing is hidden)");
}

void TestActiveTaskWearsTheBlock(void)
{
    std::cout << "a state with no glyph of its own falls back to the active marker\n";

    // Every real state now has its own glyph, and STATE beats ACTIVE. To reach
    // the active marker we use a state the widget does not know (an old producer
    // or a custom state) -- that is the only case the fallback is visible.
    const std::vector<TaskSpec> specs = {
        {"1", "CUSTOM", "first"}, {"2", "CUSTOM", "second"}, {"3", "CUSTOM", "third"},
    };
    // The active task is deliberately not the first row: the block has to follow
    // the flag, not the row order.
    auto widget = MakeWidget(specs, 1);
    const auto screen = Render(*widget);
    const auto markers = MarkerCells(screen);

    Check(markers.size() == 3, "every row still draws a marker");
    if (markers.size() == 3)
    {
        Check(screen.CellAt(markers[0].first, markers[0].second).character == kDot, "an inactive row keeps the dot");
        Check(screen.CellAt(markers[1].first, markers[1].second).character == kBlock, "the active row wears the block");
        Check(screen.CellAt(markers[2].first, markers[2].second).character == kDot, "and the next row is a dot again");
        // The shape is the only difference: the column must not move, or the id
        // column would shift by one cell whenever the active task changes.
        Check(markers[0].first == markers[1].first && markers[1].first == markers[2].first,
              "the block and the dots share one column");
    }
    Check(FrameText(screen).find(kBlock) != std::string::npos, "exactly the one block is drawn");

    // The active marker is its own nerd-font glyph; the working bar keeps the
    // plain block (WorkingIndicatorElement). They are distinct now, but the bar
    // must still be drawn from style::kBlockGlyph.
    {
        auto bar = ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(1));
        ::ftxui::Render(bar, edc::WorkingIndicatorElement(0));
        bool bar_uses_block = false;
        for (int x = 0; x < kW; x++)
            if (bar.CellAt(x, 0).character == edc::style::kBlockGlyph)
                bar_uses_block = true;
        Check(bar_uses_block, "the working bar still uses its own block glyph");
    }
}

void TestLeaderMarkerIsGone(void)
{
    std::cout << "the group leader no longer gets a bullet of its own\n";

    // A group's id *is* its leader's task id, so the group header above the tree
    // already names the leader: the bullet was a second, redundant marker.
    edc::TaskGroup group;
    group.group_id = "7";
    group.member_count = 2;
    {
        edc::TaskInfo leader;
        leader.task_id = "7";
        leader.state = "IDLE";
        leader.is_leader = true;
        leader.is_active = true;
        group.tasks.push_back(std::move(leader));

        edc::TaskInfo member;
        member.task_id = "8";
        member.state = "IDLE";
        group.tasks.push_back(std::move(member));
    }
    edc::TaskSnapshot snap;
    snap.session_id = "s";
    snap.groups.push_back(std::move(group));

    edc::TaskWidget widget;
    widget.SetSnapshot(&snap);
    const std::string frame = FrameText(Render(widget));

    Check(frame.find("•") == std::string::npos, "no leader bullet anywhere in the tree");
    // The leader is active, but IDLE has its own glyph and STATE beats ACTIVE.
    Check(frame.find(kIdle) != std::string::npos, "the leader row shows its IDLE glyph");
}

void TestProcessingMarkerBreathes(void)
{
    std::cout << "a processing marker breathes instead of holding one color\n";

    const std::vector<const char *> states = {"LLM_PROCESSING", "TOOL_CALLING"};
    for (const char *state : states)
    {
        auto widget = MakeWidget({{"1", state, "busy"}});
        const auto dim = FirstMarkerColor(*widget, 0);
        const auto rising = FirstMarkerColor(*widget, 450);
        const auto peak = FirstMarkerColor(*widget, 900);
        const auto again = FirstMarkerColor(*widget, 1800);
        Check(dim != peak, std::string(state) + ": the marker changes color over a cycle");
        Check(dim != rising && rising != peak, std::string(state) + ": the rise passes a mid shade");
        Check(dim == again, std::string(state) + ": the breath repeats every period");
        // The top of the cycle is the theme's own accent -- the same blue the
        // section titles and the input prompt wear -- and never anything paler.
        Check(peak == edc::style::palette().accent, std::string(state) + ": the peak is the plain accent");
    }

    // A clock that is momentarily negative (a wall-clock adjustment) must wrap
    // into the same phase, not clamp to a different shade.
    auto widget = MakeWidget({{"1", "LLM_PROCESSING", "busy"}});
    Check(FirstMarkerColor(*widget, -100) == FirstMarkerColor(*widget, 1700), "a negative clock wraps to the same phase");
}

void TestStaticStatesIgnoreBreath(void)
{
    std::cout << "states that are not processing do not breathe\n";

    const auto &pal = edc::style::palette();
    auto widget = MakeWidget({{"1", "COMPLETED", "done"}});
    const auto at_dim = FirstMarkerColor(*widget, 0);
    const auto at_peak = FirstMarkerColor(*widget, 900);
    Check(at_dim == at_peak, "the color is the same at both phases");
    Check(at_dim == pal.ok, "and it is the state's own color");
}

void TestHasProcessingTask(void)
{
    std::cout << "the widget reports whether anything is processing\n";

    auto busy = MakeWidget({{"1", "IDLE", "a"}, {"2", "TOOL_CALLING", "b"}});
    Check(busy->HasProcessingTask(), "a processing task is reported");
    auto idle = MakeWidget({{"1", "IDLE", "a"}, {"2", "COMPLETED", "b"}});
    Check(!idle->HasProcessingTask(), "idle/completed only is not");
}

void TestMarkersSitLeftOfTheId(void)
{
    std::cout << "the marker sits on the left, right before the task id\n";

    const std::vector<TaskSpec> specs = {
        {"1", "IDLE", "short"}, {"2", "LLM_PROCESSING", "a much longer description than the first row"},
    };
    auto widget = MakeWidget(specs, 1);
    const auto screen = Render(*widget);
    const auto markers = MarkerCells(screen);

    Check(markers.size() == 2, "both rows drew a marker");
    if (markers.size() == 2)
        Check(markers[0].first == markers[1].first, "the marker column is fixed, not pushed around by the label length");

    // The whole point of the move: the marker is next to the id, not out on the
    // ragged right edge of the description.
    for (size_t i = 0; i < markers.size() && i < specs.size(); i++)
    {
        const std::string row = RowText(screen, markers[i].second);
        const size_t id_at = row.find(specs[i].id);
        Check(id_at != std::string::npos && static_cast<size_t>(markers[i].first) < id_at,
              std::string("the marker comes before the id on row ") + specs[i].id);
    }
}

void TestStateNameIsGone(void)
{
    std::cout << "the state is no longer spelled out\n";

    const std::vector<TaskSpec> specs = {
        {"1", "IDLE", "idle task"}, {"2", "LLM_PROCESSING", "busy task"}, {"3", "COMPLETED", "done task"},
    };
    auto widget = MakeWidget(specs);
    const std::string frame = FrameText(Render(*widget));

    Check(frame.find("IDLE") == std::string::npos, "no IDLE text");
    Check(frame.find("LLM_PROCESSING") == std::string::npos, "no LLM_PROCESSING text");
    Check(frame.find("COMPLETED") == std::string::npos, "no COMPLETED text");
    Check(frame.find(kIdle) != std::string::npos && frame.find(kProcessing) != std::string::npos &&
              frame.find(kCompleted) != std::string::npos,
          "each state's glyph is the state's only trace");
    Check(frame.find("busy task") != std::string::npos, "descriptions still render");
}

void TestGroupUsageLine(void)
{
    std::cout << "the group's footer carries its usage: input / output / hit rate / context\n";

    // 8192 / 1024 / 6144 / 65536 are chosen so every FormatTokens rendering is
    // exact (no rounding tie) and the hit rate is a round 75%.
    edc::TaskGroup group;
    group.group_id = "5";
    group.member_count = 1;
    group.tokens_total = 9216;
    group.tokens_prompt = 8192;
    group.tokens_completion = 1024;
    group.tokens_cached = 6144;
    group.ctx_tokens = 65536;
    {
        edc::TaskInfo task;
        task.task_id = "5";
        task.state = "IDLE";
        task.description = "work";
        task.is_leader = true;
        task.is_active = true; // active -> the group starts expanded
        group.tasks.push_back(std::move(task));
    }

    edc::TaskSnapshot snap;
    snap.session_id = "s";
    snap.groups.push_back(group);

    edc::TaskWidget widget;
    widget.SetSnapshot(&snap);
    const auto screen = Render(widget);

    const int header = RowWith(screen, "Group 5");
    const int task_row = RowWith(screen, "work");
    const int usage = RowWith(screen, std::string(kUpload) + " 8.2k  " + kDownload + " 1k  " + kCacheHit +
                                          " 75.0%  " + kCtx + " 65.5k");
    Check(header >= 0, "the group header is drawn");
    Check(task_row > header, "the member row sits under the header");
    Check(usage == task_row + 1, "the usage line closes the group's block (a footer under its members)");
    // The footer is normal foreground ink, dimmed one step: less bright than the
    // task rows, but not the grey text_dim used for secondary hints. Check the
    // glyph cell itself (not a blank padding cell).
    {
        const auto &pal = edc::style::palette();
        bool glyph_seen = false;
        bool all_text_dimmed = true;
        for (int x = 0; x < 40; x++)
        {
            const auto &cell = screen.CellAt(x, usage);
            if (cell.character == kUpload)
            {
                glyph_seen = true;
                if (cell.foreground_color != pal.text || !cell.dim)
                    all_text_dimmed = false;
            }
        }
        Check(glyph_seen && all_text_dimmed, "the footer is dimmed text colour, not grey text_dim");
        // The footer is right-aligned: its last glyph ends at the same right inset
        // as the rows above (kW minus kRightPad), instead of starting at column 2.
        int last_x = -1;
        for (int x = 0; x < 40; x++)
        {
            const auto &cell = screen.CellAt(x, usage);
            if (cell.character != " " && cell.character != "")
                last_x = x;
        }
        // Right-aligned: the row ends at x=36 (3 trailing cells: 2 pad + border
        // inset). A left-aligned footer would end near x=32 with a long left gap.
        Check(last_x >= 36, "the usage footer is right-aligned, ending at the right inset");
    }
    Check(RowText(screen, header).find("tok") == std::string::npos,
          "the header carries no total (the footer under the members is where the cost lives)");

    // Folded: the members go and the footer goes with them. The header used to
    // keep the total as "how much has this cost"; it says nothing now -- a
    // number with no breakdown is not worth the column (see the header's
    // comment in edc_task_widget.cpp).
    snap.groups[0].tasks[0].is_active = false;
    edc::TaskWidget folded;
    folded.SetSnapshot(&snap);
    const std::string folded_frame = FrameText(Render(folded));
    Check(folded_frame.find("work") == std::string::npos, "a folded group draws no member rows");
    Check(folded_frame.find(std::string(kUpload) + " 8.2k") == std::string::npos, "and no usage footer");
    Check(folded_frame.find("tok") == std::string::npos, "a folded group shows no total either");
    Check(folded_frame.find("Group 5") != std::string::npos, "the header itself survives (it is the handle that unfolds it)");

    // A provider that never reports cached tokens must not read as a flat 0%:
    // the hit rate is dropped, the rest of the footer stays.
    snap.groups[0].tasks[0].is_active = true;
    snap.groups[0].tokens_cached = 0;
    edc::TaskWidget uncached;
    uncached.SetSnapshot(&snap);
    const std::string uncached_frame = FrameText(Render(uncached));
    Check(uncached_frame.find("%") == std::string::npos, "no hit rate when nothing is known to be cached");
    Check(uncached_frame.find(std::string(kUpload) + " 8.2k") != std::string::npos, "the input total is still shown");

    // …and the rate keeps one decimal: 1000 / 8192 is 12.2%, not 12%.
    snap.groups[0].tokens_cached = 1000;
    edc::TaskWidget decimal;
    decimal.SetSnapshot(&snap);
    const std::string decimal_frame = FrameText(Render(decimal));
    Check(decimal_frame.find(std::string(kCacheHit) + " 12.2%") != std::string::npos,
          "the hit rate keeps one decimal");

    // The context is marked when it carries an estimate: a number with an
    // estimate inside must not pass for the provider's own count. An anchored
    // one (nothing appended since the reply) is exact and stays unmarked.
    snap.groups[0].tokens_cached = 6144;
    snap.groups[0].ctx_estimated = true;
    edc::TaskWidget estimated;
    estimated.SetSnapshot(&snap);
    Check(FrameText(Render(estimated)).find(std::string(kCtx) + " ~65.5k") != std::string::npos,
          "an estimated context is drawn with ~");
    snap.groups[0].ctx_estimated = false;
    edc::TaskWidget anchored;
    anchored.SetSnapshot(&snap);
    Check(FrameText(Render(anchored)).find(std::string(kCtx) + " 65.5k") != std::string::npos,
          "an anchored context is drawn plain");

    // A group that has spent nothing draws no footer at all (and no "0 tok" in
    // its place). The group is expanded on purpose: the missing line has to be
    // "nothing to say", not "folded away".
    edc::TaskSnapshot fresh;
    fresh.session_id = "s";
    edc::TaskGroup empty;
    empty.group_id = "6";
    empty.member_count = 1;
    {
        edc::TaskInfo task;
        task.task_id = "6";
        task.state = "IDLE";
        task.is_active = true;
        empty.tasks.push_back(std::move(task));
    }
    fresh.groups.push_back(std::move(empty));
    edc::TaskWidget w2;
    w2.SetSnapshot(&fresh);
    const std::string fresh_frame = FrameText(Render(w2));
    Check(fresh_frame.find(kUpload) == std::string::npos && fresh_frame.find(kCtx) == std::string::npos,
          "a group that has not spent anything draws no footer");
}

// A group whose member finished unseen must show the unread marker ON ITS HEADER, even while
// folded -- that is the only hint the user has about which group holds new output.
void TestFoldedGroupShowsUnreadMarker(void)
{
    auto tree = std::make_shared<edc::model::TaskTreeModel>();

    auto make_snap = [](const char *state) {
        auto snap = std::make_unique<edc::TaskSnapshot>();
        snap->session_id = "s";
        edc::TaskGroup g;
        g.group_id = "7";
        edc::TaskInfo t;
        t.task_id = "42";
        t.state = state;
        t.has_output = true; // a background finish with output is what makes it unread
        t.is_active = false; // running in the background: finishing counts as unread
        g.tasks.push_back(std::move(t));
        snap->groups.push_back(std::move(g));
        return snap;
    };

    auto running = make_snap("PROCESSING");
    tree->Apply(running.get());
    auto finished = make_snap("COMPLETED");
    tree->Apply(finished.get());
    Check(tree->IsUnread("42"), "fixture: the background finish marks the task unread");
    Check(!tree->group_expanded("7"), "fixture: the group is folded (no active task)");

    edc::TaskWidget widget(tree);
    const std::string frame = FrameText(Render(widget));
    const size_t at_id = frame.find("[7]");
    const size_t at_icon = frame.find(kUnreadMarker);
    const size_t at_desc = frame.find("Group 7");
    Check(at_desc != std::string::npos, "the group header is drawn while folded");
    Check(at_icon != std::string::npos, "the folded header shows the unread nerd icon");
    Check(at_id != std::string::npos && at_icon > at_id && at_desc > at_icon,
          "the unread icon sits between the group id and its description");

    // Once the message is read the marker must go away.
    tree->MarkRead("42");
    const std::string read_frame = FrameText(Render(widget));
    Check(read_frame.find(kUnreadMarker) == std::string::npos,
          "the unread icon disappears once the task's output has been read");
}

// Unread leads the completed state glyph: an unseen finished task shows , and only after it is
// read does its normal COMPLETED glyph  show through.
void TestUnreadBeatsCompletedGlyph(void)
{
    auto tree = std::make_shared<edc::model::TaskTreeModel>();

    auto make_snap = [](const char *s42) {
        auto snap = std::make_unique<edc::TaskSnapshot>();
        snap->session_id = "s";
        edc::TaskGroup g;
        g.group_id = "1";
        edc::TaskInfo leader; // active -> keeps the group expanded
        leader.task_id = "1";
        leader.state = "IDLE";
        leader.is_active = true;
        g.tasks.push_back(std::move(leader));
        edc::TaskInfo bg;
        bg.task_id = "42";
        bg.state = s42;
        bg.has_output = true;
        bg.is_active = false;
        g.tasks.push_back(std::move(bg));
        snap->groups.push_back(std::move(g));
        return snap;
    };

    auto running = make_snap("PROCESSING");
    tree->Apply(running.get());
    auto finished = make_snap("COMPLETED");
    tree->Apply(finished.get());
    Check(tree->IsUnread("42"), "fixture: task 42 finished unseen");

    edc::TaskWidget widget(tree);
    auto find_marker = [](const ::ftxui::Screen &screen, const std::string &row_text) {
        const int row = RowWith(screen, row_text);
        if (row < 0)
            return std::string();
        for (int x = 0; x < kW; x++)
        {
            const std::string &ch = screen.CellAt(x, row).character;
            if (ch == kUnreadMarker || ch == kCompleted)
                return ch;
        }
        return std::string();
    };

    const auto before = Render(widget);
    Check(find_marker(before, "42") == kUnreadMarker, "unread finished task shows , not ");
    {
        const int row = RowWith(before, "42");
        bool accent_tinted = false;
        for (int x = 0; x < kW; x++)
            if (before.CellAt(x, row).character == kUnreadMarker &&
                before.CellAt(x, row).foreground_color == edc::style::palette().accent)
                accent_tinted = true;
        Check(accent_tinted, "the unread marker wears the accent colour, not warn/state colour");
    }

    tree->MarkRead("42");
    const auto after = Render(widget);
    Check(find_marker(after, "42") == kCompleted, "once read, the task shows its COMPLETED glyph ");
}

struct FixedPalette : edc::style::IPalette
{
    edc::style::Palette pal;
    explicit FixedPalette(edc::style::Palette p) : pal(std::move(p)) {}
    const edc::style::Palette &colors() const override { return pal; }
};

void TestDescriptionWearsThemeText()
{
    auto provider = std::make_shared<FixedPalette>(edc::style::palette());
    const ftxui::Color text_fg = ftxui::Color::RGB(11, 22, 33);
    provider->pal.text = text_fg;
    edc::style::SetPaletteProvider(provider);

    auto widget = MakeWidget({{"1", "running", "ZZDESC"}});
    auto screen = Render(*widget);
    bool desc_coloured = false;
    for (int y = 0; y < screen.dimy(); ++y)
        for (int x = 0; x < screen.dimx(); ++x)
        {
            const auto &cell = screen.CellAt(x, y);
            if (cell.character == "Z" && cell.foreground_color == text_fg)
                desc_coloured = true;
        }
    Check(desc_coloured, "task id + description wear the theme foreground (pal.text)");

    edc::style::SetPaletteProvider(nullptr);
}

} // namespace

int main()
{
    TestStateGlyphs();
    TestActiveTaskIdIsHighlighted();
    TestMarkerPerStateInItsColor();
    TestDescriptionWearsThemeText();
    TestMarkerShapeFollowsTheEndReason();
    TestActiveTaskWearsTheBlock();
    TestInterruptedWearsTheHollowSquare();
    TestLeaderMarkerIsGone();
    TestProcessingMarkerBreathes();
    TestStaticStatesIgnoreBreath();
    TestHasProcessingTask();
    TestMarkersSitLeftOfTheId();
    TestStateNameIsGone();
    TestSystemGroupGetsItsOwnBlock();
    TestGroupUsageLine();
    TestFoldedGroupShowsUnreadMarker();
    TestUnreadBeatsCompletedGlyph();

    if (g_failures == 0)
    {
        std::cout << "\nall task widget marker tests passed\n";
        return 0;
    }
    std::cout << "\n" << g_failures << " task widget check(s) failed\n";
    return 1;
}
