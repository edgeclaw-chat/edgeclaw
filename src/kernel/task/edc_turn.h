#ifndef __BC_TURN_H__
#define __BC_TURN_H__
#include "edc_containers.h"
#include "edc_msg_part.h"
#include "sds.h"
#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

struct edc_turn
{
    int64_t task_id;
    int64_t session_id;
    int64_t group_id;
    int turn_ord;
    int msg_count;
    int folded_prefix;
    int memo_prefix;
};

extern struct edc_turn *edc_turn_new();
extern struct edc_turn *edc_turn_new_for(int64_t session_id, int64_t group_id,
                                         int64_t task_id, int turn_ord);
extern void edc_turn_set_key(struct edc_turn *turn, int64_t session_id, int64_t group_id,
                             int64_t task_id, int turn_ord);

extern void edc_turn_free(struct edc_turn *turn);

extern bool edc_turn_add_message(struct edc_turn *turn, cJSON *msg);
extern bool edc_turn_add_user_message(struct edc_turn *turn, const char *content);
extern bool edc_turn_add_extra_message(struct edc_turn *turn, int role, bool synthetic,
                                       const char *content);
extern bool edc_turn_add_assistant_message(struct edc_turn *turn, cJSON *msg);
extern bool edc_turn_add_tool_message(struct edc_turn *turn, const char *tool_call_id, const char *name,
                                      const char *content);
extern bool edc_turn_add_assistant_tool_call(struct edc_turn *turn, const char *call_id, const char *name,
                                             cJSON *args);

extern cJSON *edc_turn_msg_at(const struct edc_turn *turn, int idx);
extern cJSON *edc_turn_msgs(const struct edc_turn *turn, int from, int to);
extern int64_t edc_turn_tokens_from(const struct edc_turn *turn, int from);

extern sds edc_turn_render_message(const cJSON *msg);
#endif
