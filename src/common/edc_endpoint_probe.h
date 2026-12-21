#ifndef EDC_ENDPOINT_PROBE_H
#define EDC_ENDPOINT_PROBE_H

#include <stdbool.h>
#include <stddef.h>

extern bool edc_endpoint_probe(const char *cacert_path, const char *api_url, const char *api_key, int timeout_ms,
                               char *out, size_t cap);

#endif
