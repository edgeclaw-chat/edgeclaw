// Tests for edc::ParseTaskSnapshot -- the TUI's view model of the scheduler's
// task-tree snapshot JSON (edc_task_snapshot.hpp).
//
// This parser used to be C code inside the TUI's C bridge (edc_c_task_snapshot_parse,
// which produced a malloc'd tree the caller had to free). It is now a plain C++
// function in the TUI, so it is unit-testable for the first time.
//
// The JSON below is shaped exactly like the producer's output
// (edc_scheduler.c): session_id / session_name / workdir / message_count /
// created_at / groups -> id / kind / member_count / msg_count / orphaned / fg /
// tokens_total / tokens_prompt / tokens_completion / tokens_cached / ctx_tokens /
// tasks -> id / state / leader / active / desc / tokens_* / todos.
#include "edc_task_snapshot.hpp"
#include "edc_task_tree_model.hpp"
#include "edc_task_widget.hpp"
#include "edc_style.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include <iostream>
#include <string>

namespace
{

int g_failures = 0;

constexpr const char *kUpload = "";    // U+F093
constexpr const char *kDownload = "";  // U+F019
constexpr const char *kCacheHit = "";  // U+F49B
constexpr const char *kCtx = "󰆼";       // U+F01BC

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

/* Indexing helpers that cannot crash: a mutation in the parser must make the
 * assertions FAIL, not abort the process on an out-of-range element. */
template <typename T> const T &At(const std::vector<T> &v, size_t i)
{
    static const T kEmpty{};
    return i < v.size() ? v[i] : kEmpty;
}

const char *kFull = R"json({
  "session_id": "s7",
  "session_name": "work",
  "workdir": "/home/u/proj",
  "message_count": 42,
  "created_at": "2026-09-16 05:00:00",
  "groups": [
    {
      "id": "9", "kind": "system", "member_count": 1, "msg_count": 2,
      "orphaned": false, "fg": false, "tokens_total": 30,
      "tokens_prompt": 10, "tokens_completion": 20, "tokens_cached": 5, "ctx_tokens": 2048,
      "ctx_estimated": true,
      "tasks": [
        {
          "id": "777", "state": "LLM_PROCESSING", "leader": true, "active": false,
          "desc": "fold group 1", "tokens_prompt": 10, "tokens_completion": 20,
          "tokens_total": 30, "tokens_cached": 5
        }
      ]
    },
    {
      "id": "1", "kind": "user", "title": "Fix camera rotation", "member_count": 2, "msg_count": 7,
      "orphaned": true, "fg": true, "tokens_total": 100,
      "tokens_prompt": 70, "tokens_completion": 30, "tokens_cached": 21, "ctx_tokens": 4096,
      "ctx_estimated": false,
      "tasks": [
        {
          "id": "11", "state": "IDLE", "leader": true, "active": true,
          "desc": "user work", "input": "please fix it",
          "tokens_prompt": 1, "tokens_completion": 2,
          "tokens_total": 3, "tokens_cached": 4,
          "todos": [
            {"content": "one", "status": "pending", "priority": "high"},
            {"content": "two", "status": "completed", "priority": ""}
          ]
        },
        {
          "id": "12", "state": "COMPLETED", "end": "NONE", "leader": false, "active": false,
          "desc": "", "tokens_prompt": 0, "tokens_completion": 0,
          "tokens_total": 0, "tokens_cached": 0
        }
      ]
    }
  ]
})json";

void TestParseFullSnapshot()
{
    std::cout << "a full snapshot round-trips\n";

    edc::TaskSnapshot snap;
    Check(edc::ParseTaskSnapshot(kFull, &snap), "parses");
    {
        const edc::TaskInfo *done = nullptr;
        for (const auto &g : snap.groups)
            for (const auto &t : g.tasks)
                if (t.task_id == "12")
                    done = &t;
        Check(done && done->end == "NONE", "the end reason travels with the task");
    }
    Check(snap.session_id == "s7", "session_id");
    Check(snap.session_name == "work", "session_name");
    Check(snap.workdir == "/home/u/proj", "workdir");
    Check(snap.message_count == 42, "message_count");
    Check(snap.created_at == "2026-09-16 05:00:00", "created_at");
    Check(snap.groups.size() == 2, "two groups, in snapshot order");

    const edc::TaskGroup &sys = At(snap.groups, 0);
    Check(sys.kind == edc::GroupKind::System, "the system group is marked as such");
    Check(sys.msg_count == 2 && sys.member_count == 1 && sys.tokens_total == 30, "group counters");
    Check(sys.tokens_prompt == 10 && sys.tokens_completion == 20 && sys.tokens_cached == 5 && sys.ctx_tokens == 2048,
          "the group's usage roll-up (input / output / cached / current context)");
    Check(sys.ctx_estimated, "a context that contains an estimate is flagged as such");
    Check(!sys.fg && !sys.orphaned, "group flags");
    Check(sys.tasks.size() == 1 && At(sys.tasks, 0).todos.empty(), "a task with no todo list");

    const edc::TaskGroup &user = At(snap.groups, 1);
    Check(user.kind == edc::GroupKind::User, "user group kind");
    Check(user.title == "Fix camera rotation", "the LLM-generated title round-trips");
    Check(user.fg && user.orphaned, "fg / orphaned flags");
    Check(user.tokens_prompt == 70 && user.tokens_completion == 30 && user.tokens_cached == 21 && user.ctx_tokens == 4096,
          "the user group's usage roll-up");
    Check(!user.ctx_estimated, "an anchored context is not flagged");
    Check(user.tasks.size() == 2, "both member tasks");

    const edc::TaskInfo &active = At(user.tasks, 0);
    Check(active.task_id == "11" && active.state == "IDLE", "task id + state");
    Check(active.is_leader && active.is_active, "leader / active flags");
    Check(active.description == "user work", "description");
    Check(active.input == "please fix it", "the input the task was created from");
    Check(active.tokens_prompt == 1 && active.tokens_completion == 2 && active.tokens_total == 3 &&
              active.tokens_cached == 4,
          "token counters");
    Check(active.todos.size() == 2, "todo items");
    Check(At(active.todos, 0).content == "one" && At(active.todos, 0).status == "pending" &&
              At(active.todos, 0).priority == "high",
          "first todo item");
    Check(At(active.todos, 1).status == "completed" && At(active.todos, 1).priority.empty(),
          "second todo item (empty priority stays empty)");

    Check(!At(user.tasks, 1).is_leader && !At(user.tasks, 1).is_active, "the second task is neither leader nor active");
}

void TestMissingFieldsDegrade()
{
    std::cout << "missing / unknown fields degrade per field\n";

    edc::TaskSnapshot snap;
    // An older producer may omit `kind`, `todos`, counters, even everything but
    // the id: the display layer must still draw the tree.
    const char *minimal = R"json({"groups":[{"id":"1"},{"id":"2","kind":"weird"}]})json";
    Check(edc::ParseTaskSnapshot(minimal, &snap), "parses a minimal snapshot");
    Check(snap.session_id.empty() && snap.session_name.empty() && snap.workdir.empty(),
          "absent root strings -> empty");
    Check(snap.message_count == 0, "absent message_count -> 0");
    Check(snap.groups.size() == 2, "groups still there");
    Check(At(snap.groups, 0).group_id == "1" && At(snap.groups, 0).kind == edc::GroupKind::User,
          "absent kind -> User");
    Check(At(snap.groups, 1).kind == edc::GroupKind::User, "unknown kind -> User");
    Check(At(snap.groups, 0).tasks.empty() && At(snap.groups, 0).msg_count == 0, "absent arrays/counters -> empty/0");
    Check(!At(snap.groups, 0).fg && !At(snap.groups, 0).orphaned && !At(snap.groups, 0).archived,
          "absent flags -> false (archived included)");
    {
        const char *with_archived = R"json({"groups":[{"id":"5","archived":true}]})json";
        edc::TaskSnapshot a;
        Check(edc::ParseTaskSnapshot(with_archived, &a), "parses an archived group");
        Check(a.groups.size() == 1 && At(a.groups, 0).archived, "archived:true reaches the DTO");
    }
    Check(At(snap.groups, 0).tokens_prompt == 0 && At(snap.groups, 0).tokens_completion == 0 &&
              At(snap.groups, 0).tokens_cached == 0 && At(snap.groups, 0).ctx_tokens == 0,
          "absent group usage -> 0 (an older producer draws no usage line)");

    // Right-shaped but ill-typed values (a string where a number belongs) must
    // not poison the rest of the parse.
    const char *illTyped = R"json({"message_count":"many","groups":[{"id":7,"msg_count":"x"}]})json";
    Check(edc::ParseTaskSnapshot(illTyped, &snap), "parses ill-typed values");
    Check(snap.message_count == 0, "ill-typed number -> 0");
    Check(snap.groups.size() == 1 && At(snap.groups, 0).group_id.empty(), "ill-typed string -> empty");
    Check(At(snap.groups, 0).msg_count == 0, "ill-typed group counter -> 0");
}

/* The header shows "[id] title" even before the LLM title lands: the provisional title comes
 * from the leader's first input, while |title| stays empty so the scheduler STILL generates a
 * real one to replace it. Once a title exists it wins. */
void TestDisplayTitleFallback()
{
    std::cout << "display title: leader input until the LLM title lands\n";

    const char *without_title = R"json({"groups":[{
      "id":"2091","kind":"user",
      "tasks":[{"id":"2091","leader":true,"state":"COMPLETED","input":"+优化相机预览的旋转问题"},
               {"id":"2092","state":"COMPLETED","input":"另一条输入"}]
    }]})json";
    edc::TaskSnapshot snap;
    Check(edc::ParseTaskSnapshot(without_title, &snap), "parses a snapshot with no LLM title");
    Check(At(snap.groups, 0).title.empty(), "the group has no LLM title yet");
    edc::model::TaskTreeModel model;
    model.Apply(&snap);
    Check(model.groups().size() == 1, "one group in the model");
    Check(At(model.groups(), 0).title.empty(), "the model keeps title empty (LLM must still run)");
    Check(At(model.groups(), 0).display_title == "优化相机预览的旋转问题",
          "display title is derived from the leader input, sigil stripped");

    /* A multi-line leader input: only the first non-empty line, truncated. */
    const char *multiline = R"json({"groups":[{"id":"7","kind":"user","tasks":[
      {"id":"7","leader":true,"input":"  \n  第一行标题内容\n第二行"}
    ]}]})json";
    Check(edc::ParseTaskSnapshot(multiline, &snap), "parses a multiline leader input");
    model.Apply(&snap);
    Check(At(model.groups(), 0).display_title == "第一行标题内容",
          "only the first non-empty line becomes the display title");

    /* Sigil followed by spaces: the spaces after the sigil are skipped too. */
    const char *sigil_space = R"json({"groups":[{"id":"8","kind":"user","tasks":[
      {"id":"8","leader":true,"input":"!   spaced out title"}
    ]}]})json";
    Check(edc::ParseTaskSnapshot(sigil_space, &snap), "parses a sigil+spaces leader input");
    model.Apply(&snap);
    Check(At(model.groups(), 0).display_title == "spaced out title",
          "whitespace after the sigil is skipped");

    /* All-blank leader input: no provisional title (the id alone carries the row). */
    const char *blank = R"json({"groups":[{"id":"9","kind":"user","title":"", "tasks":[
      {"id":"9","leader":true,"input":"  \n\t  \n"}
    ]}]})json";
    Check(edc::ParseTaskSnapshot(blank, &snap), "parses an all-blank leader input");
    model.Apply(&snap);
    Check(At(model.groups(), 0).display_title.empty(), "blank input yields no display title");

    /* Once an LLM title lands, it replaces the input-derived one. */
    const char *with_title = R"json({"groups":[{"id":"2091","kind":"user","title":"Camera rotation fix",
      "tasks":[{"id":"2091","leader":true,"input":"+优化相机预览的旋转问题"}]}]})json";
    Check(edc::ParseTaskSnapshot(with_title, &snap), "parses a snapshot with an LLM title");
    model.Apply(&snap);
    Check(At(model.groups(), 0).display_title == "Camera rotation fix",
          "the LLM title wins over the leader input");
}

void TestRejectsGarbage()
{
    std::cout << "garbage is rejected (and never half-applied)\n";

    edc::TaskSnapshot snap;
    snap.groups.resize(1); /* must be cleared when the parse fails */
    Check(!edc::ParseTaskSnapshot("", &snap), "empty input -> false");
    Check(snap.groups.empty(), "a failed parse leaves no groups behind");

    snap.groups.resize(1);
    Check(!edc::ParseTaskSnapshot("{not json", &snap), "malformed JSON -> false");
    Check(snap.groups.empty(), "and none are left behind");

    Check(!edc::ParseTaskSnapshot("null", &snap) || snap.groups.empty(), "a JSON null is not a tree");
}

/* The whole path the sidebar actually runs: JSON -> parse -> widget -> frame.
 * The frame is what the user sees, and A/B never compares frames (see
 * tools/ab/README.md), so this is the only net under this path -- it is why the
 * parse lives in a unit-testable C++ module instead of behind the C bridge. */
void TestParsedSnapshotRenders()
{
    std::cout << "a parsed snapshot reaches the frame\n";

    edc::TaskSnapshot snap;
    Check(edc::ParseTaskSnapshot(kFull, &snap), "parses (render case)");

    edc::TaskWidget widget;
    widget.SetSnapshot(&snap);

    // The widget sizes its rows from the box a previous render measured, so the
    // first pass only primes it (same two-pass scheme as test_task_widget).
    constexpr int kW = 40;
    constexpr int kH = 20;
    /* kW/kH are captured explicitly: MSVC in C++ mode refuses an implicit capture of a local
     * constexpr in a lambda with no capture-default (error C3493), where gcc and clang treat
     * it as a constant expression and do not require a capture. */
    auto make_screen = [kW, kH] {
        return ::ftxui::Screen::Create(::ftxui::Dimension::Fixed(kW), ::ftxui::Dimension::Fixed(kH));
    };
    ::ftxui::Screen screen = make_screen();
    for (int pass = 0; pass < 2; pass++)
    {
        screen = make_screen();
        ::ftxui::Render(screen, widget.Render() | ::ftxui::flex);
    }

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

    Check(frame.find("Fix camera rotation") != std::string::npos, "the user group's LLM title is drawn");

    // The group id is a command handle (/group <id>, /task new -g <id>) that leads the row, but
    // it is NOT singled out: it wears the SAME colour and weight as the title. The foreground
    // group's whole row is drawn in the theme accent, so id == title == accent here. The point
    // of the assertion is id == title (no special-casing), not any particular hue.
    /* Find the group-id prefix specifically: a '[' followed by '1' and ']' on the same row.
     * The session meta row also has a '[' ("work [s7]"), so matching the first '[' would grab
     * the wrong cell. */
    size_t id_row = std::string::npos;
    size_t id_col = std::string::npos;
    for (int y = 0; y < kH && id_row == std::string::npos; y++)
        for (int x = 0; x + 2 < kW; x++)
            if (screen.CellAt(x, y).character == "[" && screen.CellAt(x + 1, y).character == "1" &&
                screen.CellAt(x + 2, y).character == "]")
            {
                id_row = static_cast<size_t>(y);
                id_col = static_cast<size_t>(x);
                break;
            }
    Check(id_row != std::string::npos, "the id prefix row is located");
    if (id_row != std::string::npos)
    {
        const auto id_cell = screen.CellAt(static_cast<int>(id_col), static_cast<int>(id_row));
        Check(id_cell.foreground_color == edc::style::palette().accent,
              "the foreground group (id + title) wears the theme accent");

        // First cell of the title ("Fix camera rotation") on the same row.
        size_t title_col = std::string::npos;
        for (int x = 0; x < kW; x++)
            if (screen.CellAt(x, static_cast<int>(id_row)).character == "F")
            {
                title_col = static_cast<size_t>(x);
                break;
            }
        Check(title_col != std::string::npos, "the title start column is located");
        if (title_col != std::string::npos)
        {
            const auto title_cell = screen.CellAt(static_cast<int>(title_col), static_cast<int>(id_row));
            Check(id_cell.foreground_color == title_cell.foreground_color,
                  "the group id wears the SAME colour as the title");
            Check(id_cell.dim == title_cell.dim, "the id is not dimmed relative to the title");
            Check(id_cell.bold == title_cell.bold && id_cell.bold,
                  "the group id has the SAME bold weight as the title");
            Check(id_col < title_col, "the group id sits to the LEFT of the title");
        }
    }
    Check(frame.find("[1]") != std::string::npos, "the numeric id is shown");
    Check(frame.find("System") != std::string::npos, "the system group's header reads \"System\"");
    Check(frame.find("Group 9") == std::string::npos, "it does not read as an ordinary group");
    Check(frame.find("11") != std::string::npos, "task 11's row is drawn");
    Check(frame.find("777") == std::string::npos,
          "the system group starts folded (its fold tasks are one click away, not in the tree)");
    Check(frame.find("2 groups") != std::string::npos && frame.find("3 tasks") != std::string::npos,
          "the header counts both groups and all three tasks");
    Check(frame.find(std::string(kUpload) + " 70") != std::string::npos &&
              frame.find(std::string(kDownload) + " 30") != std::string::npos,
          "the group's usage line reaches the frame (input / output)");
    Check(frame.find(std::string(kCacheHit) + " 30.0%") != std::string::npos,
          "and the hit rate derived from cached / input");
    Check(frame.find(std::string(kCtx) + " 4.1k") != std::string::npos,
          "and the current context width (anchored: no mark)");
    /* The estimated mark (`ctx ~…`) is covered by test_task_widget's footer case:
     * a folded group draws no footer, and the system group is folded here. */
}

} // namespace

int main()
{
    TestParseFullSnapshot();
    TestMissingFieldsDegrade();
    TestDisplayTitleFallback();
    TestRejectsGarbage();
    TestParsedSnapshotRenders();

    if (g_failures == 0)
    {
        std::cout << "\nall passed\n";
        return 0;
    }
    std::cout << "\n" << g_failures << " FAILED\n";
    return 1;
}
