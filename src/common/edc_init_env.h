#ifndef __BC_INIT_ENV_H__
#define __BC_INIT_ENV_H__

#include "sds.h"
#include <stdbool.h>
#include <stdint.h>

#define EDC_CONFIG_DEFAULT_API_URL "https://api.deepseek.com"
#define EDC_CONFIG_DEFAULT_MODEL "deepseek-flash"
#define EDC_CONFIG_DEFAULT_MAX_ITER (-1)
#define EDC_CONFIG_DEFAULT_CONTEXT_WINDOW (1024 * 1024)
#define EDC_CONFIG_DEFAULT_TOOL_MAX_OUTPUT_SIZE 10000
#define EDC_CONFIG_DEFAULT_CHANNEL_TYPE "adapter"
#define EDC_CONFIG_DEFAULT_DEVICE_TRANSPORT "socket"
#define EDC_CONFIG_DEFAULT_DEVICE_IP "127.0.0.1"
#define EDC_CONFIG_DEFAULT_DEVICE_PORT 5000
#define EDC_CONFIG_DEFAULT_DEVICE_BAUD 115200
#define EDC_CONFIG_DEFAULT_DEVICE_PTY ""

struct edc_init_env_result
{
    sds api_key;
    sds api_url;
    sds model;
    int max_iter;
    int context_window;
    int tool_max_output_size;
    sds sandbox_rw_paths;
    sds sandbox_ro_paths;

    sds device_pty;
    sds device_ip;
    int device_port;
    int device_baud;
    sds device_transport;
};

void edc_init_env_result_free(struct edc_init_env_result *result);
bool edc_init_env(const char *edc_home, bool setup);
#endif
