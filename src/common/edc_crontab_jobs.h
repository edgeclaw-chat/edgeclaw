#ifndef EDC_CRONTAB_JOBS_H
#define EDC_CRONTAB_JOBS_H

#include "sds.h"
#include <stdbool.h>

struct cJSON;

sds edc_crontab_task_message(const char *name, const char *message);

struct edc_crontab_place
{
    const char *session_id;
    long long group_id;
};

bool edc_crontab_job_place(const struct cJSON *job, struct edc_crontab_place *out);

#endif
