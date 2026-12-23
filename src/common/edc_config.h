#ifndef __BC_CONFIG_H__
#define __BC_CONFIG_H__
#include "sds.h"
#include <stdbool.h>
#include <cJSON.h>
#include <stdint.h>

#if defined(_WIN32)
#define EDC_SANDBOX_DEFAULT_RO_PATHS "C:\\Windows,C:\\Program Files,C:\\Program Files (x86),C:\\ProgramData"
#elif defined(__APPLE__)
#define EDC_SANDBOX_DEFAULT_RO_PATHS "/usr,/System,/Library,/Applications,/bin,/sbin,/etc,/dev,/opt,/usr/local"
#else
#define EDC_SANDBOX_DEFAULT_RO_PATHS "/usr,/lib,/lib32,/lib64,/libx32,/bin,/sbin,/etc,/proc,/sys,/run,/opt"
#endif

#define EDC_SANDBOX_DEFAULT_RW_PATHS "/tmp,/dev"

const char *edc_sandbox_default_tmpdir(void);

const char *edc_sandbox_platform_ro_paths(void);

const char *edc_sandbox_default_rw_paths(void);
const char *edc_sandbox_default_ro_paths(void);

sds *edc_config_own_secret_paths(const char *edc_home);

sds *edc_config_default_deny_paths(void);

struct llm_api_conf
{
    sds model;
    sds api_key;
    sds api_url;
};

typedef enum
{
    edc_channel_adapter,
} edc_channel_type;

typedef enum
{
    EDC_CHANNEL_MESSAGE_USER_TYPE = 0,
    EDC_CHANNEL_MESSAGE_TOOL_TYPE,
    EDC_CHANNEL_MESSAGE_THOUGHT_TYPE,
    EDC_CHANNEL_MESSAGE_RESP_TYPE,
    EDC_CHANNEL_MESSAGE_SYS_TYPE,
    EDC_CHANNEL_MESSAGE_TASK_SNAPSHOT_TYPE,
    EDC_CHANNEL_MESSAGE_TASK_TREE_CHANGED_TYPE,
    EDC_CHANNEL_MESSAGE_TASK_HISTORY_TYPE,
    EDC_CHANNEL_MESSAGE_MESSAGE_PAYLOAD_TYPE,
    EDC_CHANNEL_MESSAGE_CHAT_BUBBLE_PAGE_TYPE,
    EDC_CHANNEL_MESSAGE_SESSION_TABS_TYPE,
} edc_channel_message_type;

typedef enum
{
    EDC_RENDER_PLAIN = 0,
    EDC_RENDER_MARKDOWN,
} edc_render_pref_t;

typedef enum
{
    EDC_SANDBOX_PATH_RO = 0,
    EDC_SANDBOX_PATH_RW = 1,
    EDC_SANDBOX_PATH_DENY = 2
} edc_sandbox_path_kind;

struct edc_config
{
    sds edc_home;

    struct llm_api_conf llm_api_conf;

    sds workspace;
    bool enable_sandbox;
    bool services_enabled;
    bool task_reaper;
    bool memo_extract;
    bool group_title_reminder;
    bool update_check;
    bool mcp_enabled;
    bool update_allow_pre;
    bool onboarded;
    bool skip_context_files;
    bool shell_syntax;
    bool load_project_resources;
    sds theme;
    int theme_rev;
    bool sidebar_visible;
    bool sidebar_on_left;
    int sidebar_rev;
    sds sandbox_root_real;
    sds *sandbox_ro_paths;
    sds *sandbox_rw_paths;
    sds *sandbox_deny_paths;
    sds *sandbox_env_passthrough;
    int max_iter;
    int context_window;
    int tool_max_output_size;
    int shell_capture_max;
    int shell_output_kill_max;

    sds device_pty;
    sds device_ip;
    int device_port;
    int device_baud;
    sds device_transport;
};

extern sds edc_config_resolve_bc_home(void);
extern struct edc_config *edc_config_load(const char *edc_home);
extern void edc_config_free(struct edc_config *config);

extern bool edc_config_add_sandbox_rw(struct edc_config *conf, const char *path);

extern bool edc_config_update_llm(const char *edc_home, const char *api_url, const char *model, const char *api_key);

extern bool edc_config_update_onboarded(const char *edc_home, bool onboarded);
extern bool edc_config_set_onboarded(struct edc_config *cfg, bool onboarded);

extern bool edc_config_update_context_window(const char *edc_home, int context_window);

extern bool edc_config_update_sandbox_enabled(const char *edc_home, bool enable);

extern bool edc_config_update_shell_syntax(const char *edc_home, bool enable);
extern bool edc_config_set_shell_syntax(struct edc_config *cfg, bool enable);

extern bool edc_config_update_theme(const char *edc_home, const char *name);
extern bool edc_config_set_theme(struct edc_config *cfg, const char *name);

extern bool edc_config_set_sidebar_visible(struct edc_config *cfg, bool visible);
extern bool edc_config_set_sidebar_side(struct edc_config *cfg, bool on_left);

extern bool edc_config_update_sandbox_path(const char *edc_home, const char *path, edc_sandbox_path_kind kind,
                                           bool add);
extern bool edc_config_set_sandbox_enabled(struct edc_config *cfg, bool enable);
extern bool edc_config_set_sandbox_path(struct edc_config *cfg, const char *path, edc_sandbox_path_kind kind, bool add,
                                        sds *msg);

extern bool edc_config_update_sandbox_env_passthrough(const char *edc_home, const char *name, bool add);
extern bool edc_config_set_sandbox_env_passthrough(struct edc_config *cfg, const char *name, bool add, sds *msg);

extern cJSON *edc_channel_to_json(void);

#endif
