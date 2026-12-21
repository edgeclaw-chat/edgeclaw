#ifndef EDC_STATE_STORE_H
#define EDC_STATE_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cJSON;
#ifdef __cplusplus
extern "C"
{
#endif

struct edc_config;
struct cJSON;
struct edc_session;
struct edc_scheduler;

#define EDC_DB_VERSION 26

bool edc_state_store_open(struct edc_config *cfg);

typedef enum
{
    EDC_STORE_OK = 0,
    EDC_STORE_MISSING,
    EDC_STORE_NOT_DB,
    EDC_STORE_CORRUPT,
    EDC_STORE_LOCKED,
    EDC_STORE_ERROR
} edc_store_health;

edc_store_health edc_state_store_probe(const char *db_path, char *err, size_t err_cap);

void edc_state_store_close(void);

bool edc_state_store_is_open(void);

struct sqlite3 *edc_state_store_handle(void);

const char *edc_state_store_path(void);

struct edc_state_flush_cost
{
    int64_t io_bytes;
    int64_t rows;
};

bool edc_state_store_flush(struct edc_session *session, struct edc_scheduler *sched);

bool edc_state_store_flush_measured(struct edc_session *session, struct edc_scheduler *sched,
                                    struct edc_state_flush_cost *out);

bool edc_state_store_load(struct edc_session *session, struct edc_scheduler *sched);

char *edc_state_store_group_memory_load(int64_t session_id, int64_t group_id,
                                      uint64_t *out_created_at, uint64_t *out_updated_at,
                                      uint64_t *out_covers_to);
bool edc_state_store_group_memory_save(int64_t session_id, int64_t group_id, const char *body,
                                       uint64_t created_at, uint64_t updated_at, uint64_t covers_to);
char *edc_state_store_memo_detail_load(int64_t session_id, const char *entry_id);
bool edc_state_store_memo_detail_save(int64_t session_id, const char *entry_id, const char *detail);

bool edc_state_store_forget(int64_t session_id);

#define EDC_SESSION_ID_PLACEHOLDER (-1)

bool edc_state_ensure_turn(int64_t session_id, int64_t group_id, int64_t task_id,
                           int turn_ord);

bool edc_msg_append(int64_t task_id, int turn_ord, int msg_ord, const struct cJSON *msg,
                    int64_t tokens);

struct cJSON *edc_msg_get(int64_t task_id, int turn_ord, int msg_ord);

int64_t edc_msg_turn_tokens_from(int64_t task_id, int turn_ord, int from);

bool edc_msg_turn_move(int64_t old_task, int old_ord, int64_t new_session,
                       int64_t new_group, int64_t new_task, int new_ord);

struct edc_msg_span
{
    struct cJSON **items;
    int n;
};
bool edc_msg_span_load(int64_t task_id, int turn_ord, int from, int to,
                       struct edc_msg_span *out);

char *edc_msg_user_payload_in_span(int64_t task_id, int turn_ord, int from, int to, bool *found);

struct edc_msg_ids
{
    char **ids;
    int64_t *tokens;
    int n;
};
bool edc_msg_ids_for_turn(int64_t task_id, int turn_ord, int from, int to,
                          struct edc_msg_ids *out);
void edc_msg_ids_free(struct edc_msg_ids *s);

struct cJSON *edc_msg_get_by_id(const char *id);

struct cJSON *edc_msg_load_by_ids(const char *const *ids, int n);

int64_t edc_msg_tokens_by_ids(const char *const *ids, int n);

bool edc_msg_role_by_id(const char *id, char *buf, size_t n);

char *edc_state_store_session_for_task(int64_t task_id);

struct edc_session_row
{
    int64_t session_id;
    char *name;
    uint64_t created_at;
    uint64_t last_active;
    bool is_active;
    bool is_open;
};

bool edc_state_store_list_sessions(struct edc_session_row **out, int *n);
bool edc_state_store_list_open_sessions(struct edc_session_row **out, int *n);
void edc_session_rows_free(struct edc_session_row *rows, int n);

bool edc_state_store_set_session_open(int64_t session_id, bool open);

bool edc_state_store_session_message_count(int64_t session_id, size_t *out_count);

bool edc_state_store_set_active_session(int64_t session_id);

bool edc_state_store_ensure_session(int64_t session_id, const char *name, uint64_t created_at);

bool edc_state_store_delete_session(int64_t session_id);

bool edc_state_store_insert_task_new(int64_t session_id, int64_t group_id, int64_t *out_task_id);

bool edc_state_store_insert_session_new(const char *name, int64_t *out_session_id);

bool edc_state_store_has_session(int64_t session_id);

int edc_state_store_pragma_int(const char *pragma_name);

struct edc_chat_bubble_fields
{
    const char *kind;
    int render_pref;
    const char *task_id;
    const char *header;
    const char *content;
    const char *highlight_lang;
};

struct edc_chat_bubble_row
{
    int64_t seq;
    char *kind;
    int render_pref;
    char *task_id;
    char *header;
    char *content;
    char *highlight_lang;
};

bool edc_chat_bubble_append(const char *session_id, const struct edc_chat_bubble_fields *f,
                            int64_t *out_seq);

bool edc_chat_bubble_append_line(const char *session_id, const char *line, int64_t *out_seq);

bool edc_chat_bubble_page(const char *session_id, int64_t before_seq, int limit,
                          struct edc_chat_bubble_row **out, int *n);
void edc_chat_bubble_rows_free(struct edc_chat_bubble_row *rows, int n);
int64_t edc_chat_bubble_count(const char *session_id);

struct edc_job_row
{
    char *job_id;
    char *name;
    char *message;
    char *channel;
    char *kind;
    char *tz;
    int64_t every_seconds;
    char *cron_expr;
    int64_t next_run_at;
    int once;
    char *session_id;
    int64_t group_id;
};

bool edc_state_store_job_add(const struct edc_job_row *job);

bool edc_state_store_job_list(struct edc_job_row **out, int *n);
void edc_job_rows_free(struct edc_job_row *rows, int n);

bool edc_state_store_job_remove(const char *job_id);

bool edc_state_store_job_clear(void);

struct cJSON *edc_state_store_jobs_json(void);
bool edc_state_store_jobs_replace(const struct cJSON *db);

bool edc_state_store_job_set_next_run(const char *job_id, int64_t next_run_at);

struct edc_keybinding_row
{
    char *action_id;
    char *chord;
    char *scope;
    bool enabled;
    bool is_default;
};

struct edc_keybinding_default
{
    const char *action_id;
    const char *chord;
    const char *scope;
    const char *help;
};
extern const struct edc_keybinding_default *edc_keybinding_defaults(int *count);

bool edc_state_store_keybinding_list(struct edc_keybinding_row **out, int *n);
void edc_keybinding_rows_free(struct edc_keybinding_row *rows, int n);
bool edc_state_store_keybinding_set(const char *action_id, const char *chord, const char *scope, bool enabled);
int edc_state_store_keybinding_reset(const char *action_id);

#ifdef __cplusplus
}
#endif

#endif
