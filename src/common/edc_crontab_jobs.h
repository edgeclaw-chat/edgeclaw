#ifndef EDC_CRONTAB_JOBS_H
#define EDC_CRONTAB_JOBS_H

/* Pieces of the scheduled-job format that more than one layer needs.
 *
 * The jobs themselves live in the edgeclaw.db `jobs` table and are owned by the crontab tool;
 * this header only holds what the command layer (`/jobs`) and the ticker must agree on
 * -- the text a fired job hands to the input pipeline AND the placement it asks for. Keeping
 * it in one place is the point: `/jobs run` must produce exactly what a timer-fired job
 * produces, or the same schedule would behave differently depending on how it was started. */
#include "sds.h"
#include <stdbool.h>

struct cJSON;

/* The user-visible text of a fired job: the task input the pipeline sees. Caller frees. */
sds edc_crontab_task_message(const char *name, const char *message);

/* Placement captured on a job at creation, extracted from the cJSON job document the tool
 * and `/jobs` both read from edc_state_store_jobs_json(). An empty session label / group_id 0
 * means "no pin" (active session, foreground group). */
struct edc_crontab_place
{
    const char *session_id; /* borrowed from |job|; "" when unpinned */
    long long group_id;     /* 0 when no specific group within the session */
};

bool edc_crontab_job_place(const struct cJSON *job, struct edc_crontab_place *out);

#endif
