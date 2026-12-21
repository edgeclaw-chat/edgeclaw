#ifndef __EDC_INTERP_H__
#define __EDC_INTERP_H__
#include "edc_ast.h"
#include "edc_channel_actor.h"
#include "edc_lex.h"
#include "sds.h"
#include <stdbool.h>

struct edc_reply_to;
struct edc_scheduler;
struct edc_session_manager;

typedef enum
{
    EDC_IN_MESSAGE,    /* 一条任务，原文 */
    EDC_IN_COMMAND,
    EDC_IN_LOCALSHELL,
    EDC_IN_SHELL,      /* 走文法 */
} edc_in_kind;

edc_in_kind edc_classify(const edc_lex_out *toks, sds *err);

bool edc_interp(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                struct edc_channel_message *message, const edc_ast *ast);

bool edc_interp_shell(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                      struct edc_channel_message *message, const edc_ast *ast);

#endif
