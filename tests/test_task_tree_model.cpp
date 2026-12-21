// Tests for the sidebar model's finish detection (edc_task_tree_model.*).
//
// "A task finished" is not an event the kernel sends: every state change already
// reaches the frontend as a fresh task tree, so the model compares the new state with
// the one it saw last time. These tests pin what counts as a finish worth announcing
// and what does not:
//
//   - only the transition from a live state into COMPLETED / CANCELLED / ERROR, and only when
//     the task actually produced output (a task cancelled while waiting on a dep never ran,
//     has no output, and must not be announced);
//   - never the first sighting of a task (opening a session must not replay history);
//   - never INTERRUPTED (that lands on every unfinished task at shutdown);
//   - never a system group's task (fold / curation are internal);
//   - never the active task (its reply is already in the chat pane);
//   - a finish is reported once, and the unread mark survives later refreshes.
#include "edc_task_snapshot.hpp"
#include "edc_task_tree_model.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace
{

int g_failures = 0;

void Check(bool ok, const std::string &what)
{
    if (!ok)
    {
        std::cerr << "FAIL: " << what << "\n";
        g_failures++;
    }
    else
    {
        std::cout << "  ok: " << what << "\n";
    }
}

edc::TaskInfo Task(const std::string &id, const std::string &state, bool active = false, bool has_output = true)
{
    edc::TaskInfo t;
    t.task_id = id;
    t.state = state;
    t.is_active = active;
    t.has_output = has_output;
    return t;
}

/* One group holding |tasks|, kind User unless asked otherwise. */
edc::TaskSnapshot Snap(edc::GroupKind kind, const std::vector<edc::TaskInfo> &tasks)
{
    edc::TaskSnapshot s;
    s.session_id = "sess-1";
    s.session_name = "Unit";
    edc::TaskGroup g;
    g.group_id = "1";
    g.kind = kind;
    g.tasks = tasks;
    g.member_count = (int)tasks.size();
    s.groups.push_back(g);
    return s;
}

bool SameList(const std::vector<std::string> &got, const std::vector<std::string> &want)
{
    if (got.size() != want.size())
        return false;
    for (size_t i = 0; i < got.size(); i++)
        if (got[i] != want[i])
            return false;
    return true;
}

} // namespace

int main()
{
    using edc::GroupKind;
    using edc::model::TaskTreeModel;

    {
        std::cout << "live -> COMPLETED is a finish, reported once\n";
        TaskTreeModel m;

        edc::TaskSnapshot running = Snap(GroupKind::User, {Task("3", "LLM_PROCESSING")});
        m.Apply(&running);
        Check(m.TakeFinished().empty(), "nothing finished while it was running");
        Check(!m.IsUnread("3"), "and it is not unread");

        edc::TaskSnapshot done = Snap(GroupKind::User, {Task("3", "COMPLETED")});
        m.Apply(&done);
        Check(SameList(m.TakeFinished(), {"3"}), "the finish is reported");
        Check(m.TakeFinished().empty(), "and only once");
        Check(m.IsUnread("3"), "it is marked unread");

        /* A later refresh with the same state must not repeat it, nor drop the mark. */
        m.Apply(&done);
        Check(m.TakeFinished().empty(), "a refresh with the same state reports nothing");
        Check(m.IsUnread("3"), "the unread mark survives the refresh");

        m.MarkRead("3");
        Check(!m.IsUnread("3"), "MarkRead drops it");
    }

    {
        std::cout << "the first sighting of a finished task is not a finish\n";
        TaskTreeModel m;
        edc::TaskSnapshot already = Snap(GroupKind::User, {Task("7", "COMPLETED")});
        m.Apply(&already);
        Check(m.TakeFinished().empty(), "opening a session does not replay its history");
        Check(!m.IsUnread("7"), "and nothing is marked unread");
    }

    {
        std::cout << "the active task's finish is not announced\n";
        TaskTreeModel m;
        edc::TaskSnapshot running = Snap(GroupKind::User, {Task("5", "TOOL_CALLING", true)});
        m.Apply(&running);
        edc::TaskSnapshot done = Snap(GroupKind::User, {Task("5", "COMPLETED", true)});
        m.Apply(&done);
        Check(m.TakeFinished().empty(), "its reply is already in the chat pane");
        Check(!m.IsUnread("5"), "so it is not unread either");
    }

    {
        std::cout << "a system group's task is not announced\n";
        TaskTreeModel m;
        edc::TaskSnapshot running = Snap(GroupKind::System, {Task("9", "LLM_PROCESSING")});
        m.Apply(&running);
        edc::TaskSnapshot done = Snap(GroupKind::System, {Task("9", "COMPLETED")});
        m.Apply(&done);
        Check(m.TakeFinished().empty(), "fold / curation are internal work");
        Check(!m.IsUnread("9"), "and never marked");
    }

    {
        std::cout << "CANCELLED and ERROR are announced; INTERRUPTED is not\n";
        TaskTreeModel m;
        edc::TaskSnapshot running =
            Snap(GroupKind::User, {Task("a", "LLM_PROCESSING"), Task("b", "LLM_PROCESSING"),
                                   Task("c", "LLM_PROCESSING")});
        m.Apply(&running);
        edc::TaskSnapshot mixed =
            Snap(GroupKind::User, {Task("a", "CANCELLED"), Task("b", "ERROR"), Task("c", "INTERRUPTED")});
        m.Apply(&mixed);
        Check(SameList(m.TakeFinished(), {"a", "b"}), "the stopped and the failed task, in tree order");
        Check(m.IsUnread("a") && m.IsUnread("b"), "both marked unread");
        Check(!m.IsUnread("c"), "the interrupted one is left for the startup notice");
    }

    {
        std::cout << "a task cancelled while waiting on a dep has no output, so no unread\n";
        /* This is the real bug: a task still in WAITING_DEPS whose dependency was stopped gets
         * cascaded to CANCELLED. It never ran and produced no output -- there is nothing to
         * read, so the sidebar must not flash an unread marker for it. */
        TaskTreeModel m;
        edc::TaskSnapshot waiting = Snap(GroupKind::User, {Task("d", "WAITING_DEPS", false, false)});
        m.Apply(&waiting);
        edc::TaskSnapshot cancelled = Snap(GroupKind::User, {Task("d", "CANCELLED", false, false)});
        m.Apply(&cancelled);
        Check(m.TakeFinished().empty(), "a never-run cancelled task is not a finish");
        Check(!m.IsUnread("d"), "and carries no unread marker");

        /* The same state flip WITH output (e.g. the tool result that explained the block) is a
         * real finish -- unread is about output, not about the state name. */
        TaskTreeModel m2;
        m2.Apply(&waiting);
        edc::TaskSnapshot with_output = Snap(GroupKind::User, {Task("d", "CANCELLED", false, true)});
        m2.Apply(&with_output);
        Check(SameList(m2.TakeFinished(), {"d"}), "a cancelled task that did output is a finish");
        Check(m2.IsUnread("d"), "and is marked unread");
    }

    {
        std::cout << "resume re-arms the task\n";
        TaskTreeModel m;
        edc::TaskSnapshot live = Snap(GroupKind::User, {Task("3", "LLM_PROCESSING")});
        m.Apply(&live);
        edc::TaskSnapshot done = Snap(GroupKind::User, {Task("3", "COMPLETED")});
        m.Apply(&done);
        Check(SameList(m.TakeFinished(), {"3"}), "the first finish is reported");
        m.MarkRead("3");

        m.Apply(&live); /* /task resume: back to live */
        Check(m.TakeFinished().empty(), "going live is not a finish");
        m.Apply(&done); /* and finished again */
        Check(SameList(m.TakeFinished(), {"3"}), "the second finish is reported again");
        Check(m.IsUnread("3"), "and marked unread again");
    }

    {
        std::cout << "a task whose output was on screen is read, not announced\n";
        /* This is the `!cmd` case the user hit: its output goes to the chat pane, and by
         * the time the completion snapshot arrives the scheduler's active pointer has
         * often moved on to the next task in the group -- so "is it the active one?"
         * answers no, and the marker appeared even though the output was on screen. */
        TaskTreeModel m;
        edc::TaskSnapshot running = Snap(GroupKind::User, {Task("4", "TOOL_CALLING")});
        m.Apply(&running);

        edc::TaskSnapshot done = Snap(GroupKind::User, {Task("4", "COMPLETED")});
        m.Apply(&done);
        Check(SameList(m.TakeFinished(), {"4"}), "the model does record the finish first");
        Check(m.IsUnread("4"), "and marks it unread on its own");

        /* What the window does once it knows the output was presented. */
        m.DropSeen({"4"});
        Check(m.TakeFinished().empty(), "the announcement is withdrawn");
        Check(!m.IsUnread("4"), "and the row is read");

        /* A finish the user never saw is unaffected by an empty / unrelated set. */
        m.Apply(&running);
        m.Apply(&done);
        m.DropSeen({"999"});
        Check(SameList(m.TakeFinished(), {"4"}), "an unrelated id does not withdraw it");
        Check(m.IsUnread("4"), "and it stays unread");
    }

    {
        std::cout << "archived groups are hidden from the sidebar\n";
        TaskTreeModel m;
        edc::TaskSnapshot active = Snap(GroupKind::User, {Task("7", "LLM_PROCESSING")});
        m.Apply(&active);
        Check(m.groups().size() == 1, "the group shows while active");

        edc::TaskSnapshot archived = Snap(GroupKind::User, {Task("7", "COMPLETED")});
        archived.groups[0].archived = true;
        m.Apply(&archived);
        Check(m.groups().empty(), "an archived group leaves the sidebar");
        Check(m.TakeFinished().empty(), "its finish does not raise an unread marker");

        edc::TaskSnapshot restored = Snap(GroupKind::User, {Task("7", "COMPLETED")});
        m.Apply(&restored);
        Check(m.groups().size() == 1, "restoring brings it back");
    }

    if (g_failures == 0)
        std::cout << "\nall model checks passed\n";
    else
        std::cerr << "\n" << g_failures << " failure(s)\n";
    return g_failures == 0 ? 0 : 1;
}
