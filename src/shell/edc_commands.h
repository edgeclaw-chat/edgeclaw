#ifndef __BC_COMMANDS_H__
#define __BC_COMMANDS_H__

#include "edc_channel_actor.h"
#include "edc_config.h"
#include "edc_interp.h" /* edc_in_kind: the input kind edc_commands_input_kind() returns */
#include "edc_task_types.h" /* edc_task_end: named in the resume reply signature */
#include "sds.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct edc_actor;
struct edc_channel_message;
struct edc_config;
struct edc_scheduler;
struct edc_session;
struct edc_session_manager;
struct edc_task;
struct edc_task_group;

/* The channel type a command-originated reply or task carries.
 *
 * `struct edc_reply_to.type` is a MESSAGE type (which kind of reply this is), while
 * edc_channel_type answers "which adapter" -- and the two enums only coincide at 0. They
 * were being passed for each other at every task-creating site, so a task born from a
 * non-USER inbound message got a bogus channel_type (4/8) that went into the database's
 * `channel` column. One name, used wherever the channel type is what is meant. */
#define EDC_COMMANDS_CHANNEL edc_channel_adapter

/* The command handler (the userland entry). It takes exactly the few things its
 * downstream really needs (signature = reader roster) -- borrowing no umbrella object:
 * cfg for displays like /model, sm/sched for the task graph and store,
 * channel_actor+actor+channel_type for the "reply address". */
/* 分派表的命令名（不含斜杠），供测试做"文档 ↔ 派发"的一致性断言。返回写入条数。 */
extern int edc_commands_table_names(const char **out, int cap);

extern bool edc_commands_handler(struct edc_config *cfg, struct edc_session_manager *sm, struct edc_scheduler *sched,
                                 struct edc_reply_to to, struct edc_channel_message *);

/** What the command layer will do with |text| -- THE predicate, shared by the dispatch
 *  below and by whatever wants to say it out loud (the TUI's input-line mode tag).
 *
 *  One rule, one place: `!` is a local shell and `/` is a command (both are dispatch
 *  prefixes, not parser vocabulary, so neither is gated by the shell switch); anything
 *  else goes to the shell layer, which lexes it in the mode the switch selects and
 *  classifies it as a shell line or a plain message. A rejection -- an unterminated
 *  quote, `+` with nothing after it, `+!cmd` -- comes back as EDC_IN_MESSAGE with |*err|
 *  set to the sentence the dispatch would reply with (the caller frees it).
 *
 *  Empty input is EDC_IN_MESSAGE (nothing to do). |err| may be NULL. */
extern edc_in_kind edc_commands_input_kind(const struct edc_config *cfg, const char *text, sds *err);
extern void edc_commands_reply(struct edc_reply_to to, const char *text);

/** The `/group info` body: one group's context and fold numbers, so "why is this group
 *  not folding yet?" is answerable without reading the snapshot trace or doing the
 *  arithmetic by hand. `group` may be NULL (nothing to describe). Exposed for tests. */
extern sds edc_commands_group_info_text(struct edc_session *session, struct edc_task_group *group,
                                        const struct edc_config *conf);

/** The `/session info` body: the active session's id, name, timestamps, message count and
 *  directories. |session| may be NULL (the "no active session" line). Exposed for tests:
 *  the reply path goes through the channel actor, which the command tests do not run --
 *  which is how a `%s` in front of the session's int64 id survived until now. Caller frees. */
extern sds edc_commands_session_info_text(struct edc_session *session);

/** The `/group files` body: the tracked-file lists the group's memory carries (the files
 *  the folded work read / modified), each with the caveat that it is a snapshot taken at
 *  fold landing. `group` may be NULL. Exposed for tests. */
extern sds edc_commands_group_files_text(struct edc_task_group *group);

/** The command help, rendered from the command table: with |arg| NULL or empty the full
 *  list, otherwise the matching command(s)' detail. Exposed for tests (and so docs could be
 *  generated from the same table). Caller frees. */
extern sds edc_commands_help_text(const char *arg);

/** The one-line answer to `/task resume <id>` once the task has been driven: what it WAS
 *  (|was| is the end reason captured before resume cleared it) and, for a task that had
 *  failed, the last error line and -- when it is knowable -- whether retrying it is
 *  pointless (a bad key, an overflowing context). Caller frees. Exposed for tests: the
 *  reply path goes through the channel actor, which the command tests do not run. */
extern sds edc_commands_resume_text(const struct edc_task *t, edc_task_end was, edc_task_fail was_fail);

/* ── The command table as data (read-only) ───────────────────
 * The TUI's completion palette consumes the surface through these instead of parsing
 * `edc_commands_help_text()`'s markdown. Rows are the help lines; families are the first
 * tokens (one per row), for the bare-`/` list. All strings are borrowed (static
 * lifetime); an out-of-range index yields NULL. */
extern size_t edc_commands_doc_count(void);
extern const char *edc_commands_doc_cmd(size_t index);
extern const char *edc_commands_doc_brief(size_t index);
extern size_t edc_commands_family_count(void);
extern const char *edc_commands_family_name(size_t index);
extern const char *edc_commands_family_brief(size_t index);

/** Structured command reply: the same exit as edc_commands_reply (the same
 *  to.channel_actor), only the message type changes (TASK_HISTORY) -- the frontend then
 *  renders it as a message history rather than a text blob. |payload| is the JSON from
 *  edc_scheduler_task_history_json. */
extern void edc_commands_send_history(struct edc_reply_to to, const char *payload);

/* ── Task-creation receipt ─────────────────────────────────── */

/** The one-line receipt for a just-created task, or an EMPTY sds when there is nothing
 *  to say. The receipt only speaks about what the UI does not show -- that the task runs
 *  in the background, or what it waits for:
 *    "→ task #1 · group #1 · background"
 *    "→ task #4 · group #3 · queued behind #3"
 *    "→ task #5 · group #3 · waits for #4 (outputs injected)"
 *  A plain foreground creation ("starts now") is silent: the sidebar row and the echoed
 *  input already say it. Also empty for a system task or a NULL task. Pure (reads only the
 *  task). Exposed for tests. Caller frees. */
extern sds edc_commands_task_receipt_text(const struct edc_task *task);

/** The receipt for the task(s) ONE input created. A single task yields its own line (see
 *  above); a chain (`a | b | c`) yields one aggregated line naming them all, so a pipeline
 *  is a single receipt rather than one per segment. Empty when nothing is worth saying.
 *  Pure. Exposed for tests. Caller frees. */
extern sds edc_commands_tasks_receipt_text(struct edc_task *const *tasks, size_t count);

/** Send that receipt to the user (no-op when the text is empty). */
extern void edc_commands_announce_task(struct edc_reply_to to, const struct edc_task *task);

/* ── Ports: the command layer provides `handle_command` ──────
 *
 * "The provider installs its own port": the handler lives here, the config / session
 * store it needs are on the scheduler (sched->config / sched->sessions), and the reply
 * address is the sender the scheduler passes in when calling -- the assembly root no
 * longer relays it (and need not hold a function pointer). */
struct edc_scheduler; /* fwd */
extern void edc_commands_bind_scheduler(struct edc_scheduler *sched);

/* Process-singleton hook for project-config detection at /session new. The app registers
 * edc_app_offer_project_config() here at startup; NULL (headless/no observer) means no prompt.
 * Kept as a callback slot so the command layer does not depend on the app type. */
typedef bool (*edc_commands_project_config_offer)(int64_t session_id, const char *workdir, void *ud);
extern void edc_commands_set_project_config_offer(edc_commands_project_config_offer fn, void *ud);

#endif
