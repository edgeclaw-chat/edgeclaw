#ifndef __EDC_PAYLOAD_H__
#define __EDC_PAYLOAD_H__
#include <stdbool.h>

#ifdef __cplusplus
extern "C"
{
#endif

struct edc_payload_entry
{
    char *key;
    char *text; /* 展开成的正文 */
};

struct edc_payload
{
    struct edc_payload_entry *items;
    int n;
    int cap;
};

struct edc_payload *edc_payload_new(void);
void edc_payload_free(struct edc_payload *payload);
bool edc_payload_set(struct edc_payload *payload, const char *key, const char *text);
const char *edc_payload_get(const struct edc_payload *payload, const char *key);
bool edc_payload_remove(struct edc_payload *payload, const char *key);
int edc_payload_count(const struct edc_payload *payload);

static inline bool edc_payload_empty(const struct edc_payload *payload)
{
    return !payload || payload->n == 0;
}

char *edc_payload_to_json(const struct edc_payload *payload);
struct edc_payload *edc_payload_from_json(const char *json);

char *edc_payload_expand(const char *text, const struct edc_payload *payload);

int edc_payload_unreferenced(const char *text, const struct edc_payload *payload, const char **out, int cap);

void edc_payload_string_free(char *string);

#ifdef __cplusplus
}
#endif

#endif
