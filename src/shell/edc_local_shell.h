#ifndef __EDC_LOCAL_SHELL_H__
#define __EDC_LOCAL_SHELL_H__

#include <stdbool.h>

struct edc_channel_message;
struct edc_reply_to;
struct edc_scheduler;
struct edc_session_manager;

extern bool edc_local_shell_handle(struct edc_session_manager *sm, struct edc_scheduler *sched, struct edc_reply_to to,
                                   struct edc_channel_message *message);

#endif
