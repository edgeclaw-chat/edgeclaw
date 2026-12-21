#ifndef EDC_PLATFORM_H
#define EDC_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum edc_spawn_mode
{
    EDC_SPAWN_DETACH = 1,
    EDC_SPAWN_HIDE = 2,
};

#define EDC_SHELL_ARGV_HEAD_MAX 4

struct edc_platform_caps
{
    bool kernel_sandbox;

    enum edc_spawn_mode spawn_mode;

    const char *shell_file;
    const char *const *shell_argv_head;

    const char *shell_prologue;
};

const struct edc_platform_caps *edc_platform_caps(void);

static inline bool edc_platform_has_sandbox(void)
{
    return edc_platform_caps()->kernel_sandbox;
}

char *edc_platform_output_to_utf8(const char *buf, size_t len, size_t *out_len, size_t *converted_lines);

unsigned int edc_platform_ansi_codepage(void);

bool edc_platform_bom_is_metadata(void);

enum edc_lock_result
{
    EDC_LOCK_OK = 0,
    EDC_LOCK_UNSUPPORTED,
    EDC_LOCK_FAILED,
};

enum edc_lock_result edc_platform_lock_memory(void *addr, size_t len);
void edc_platform_unlock_memory(void *addr, size_t len);

void edc_platform_kill_process_group(int64_t pid);

#endif
