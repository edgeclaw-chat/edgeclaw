#include "edc_crontab_jobs.h"
#include "cJSON.h"

sds edc_crontab_task_message(const char *name, const char *message)
{
    return sdscatprintf(sdsempty(),
                        "[Scheduled Task] Timer finished.\n\n"
                        "Task '%s' has been triggered.\n"
                        "Scheduled instruction: %s",
                        name ? name : "", message ? message : "");
}

bool edc_crontab_job_place(const struct cJSON *job, struct edc_crontab_place *out)
{
    if (!job || !out)
        return false;
    const cJSON *sid = cJSON_GetObjectItem((struct cJSON *)job, "session_id");
    const char *label = (sid && cJSON_IsString(sid)) ? sid->valuestring : "";
    const cJSON *gid = cJSON_GetObjectItem((struct cJSON *)job, "group_id");
    out->session_id = label;
    out->group_id = (gid && cJSON_IsNumber(gid)) ? (long long)gid->valuedouble : 0;
    return true;
}
