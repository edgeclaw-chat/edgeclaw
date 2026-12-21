#include "edc_init_env.h"
#include "cJSON.h"
#include "edc_bundled_colors.h"
#include "edc_bundled_docs.h"
#include "edc_bundled_workspace.h"
#include "edc_compat.h"
#include "edc_platform.h"
#include "edc_config.h"
#include "edc_file_utils.h"
#include "edc_secret.h"
#include "log.h"
#include "sds.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static sds default_sandbox_rw_extra(const char *edc_home)
{
    sds base = edc_path_join(edc_home, "workspace", NULL);

    const char *platform_paths = edc_sandbox_default_rw_paths();
    if (platform_paths && platform_paths[0])
        base = sdscatprintf(base, ", %s", platform_paths);

    sds home = edc_homedir();
    if (home && sdslen(home) > 0)
    {
        sds cache = edc_path_join(home, ".cache", NULL);
        base = sdscatprintf(base, ", %s", cache);
        sdsfree(cache);
    }
    sdsfree(home);
    const char *tmpdir = edc_sandbox_default_tmpdir();
    if (tmpdir)
        base = sdscatprintf(base, ", %s", tmpdir);
    return base;
}

static sds default_sandbox_ro(const char *edc_home)
{
    (void)edc_home;
    return sdsnew(edc_sandbox_default_ro_paths());
}

static struct edc_init_env_result *load_existing_config(const char *conf_file)
{
    if (!edc_file_is_regular(conf_file))
        return NULL;

    EdcError *error = NULL;
    sds contents = edc_file_read(conf_file, &error);
    if (!contents)
    {
        if (error)
            edc_error_free(error);
        return NULL;
    }

    cJSON *json = cJSON_Parse(contents);
    sdsfree(contents);
    if (!json)
        return NULL;

    struct edc_init_env_result *result = EDC_MALLOC0(sizeof(*result));

    cJSON *item;
    item = cJSON_GetObjectItem(json, "api_key");
    if (item && cJSON_IsString(item))
    {
        sds decrypted = edc_secret_decrypt(item->valuestring);
        if (decrypted)
        {
            result->api_key = decrypted;
        }
    }

    item = cJSON_GetObjectItem(json, "api_url");
    if (item && cJSON_IsString(item))
        result->api_url = sdsnew(item->valuestring);

    item = cJSON_GetObjectItem(json, "model");
    if (item && cJSON_IsString(item))
        result->model = sdsnew(item->valuestring);

    item = cJSON_GetObjectItem(json, "max_iter");
    result->max_iter = (item && cJSON_IsNumber(item)) ? item->valueint : EDC_CONFIG_DEFAULT_MAX_ITER;

    item = cJSON_GetObjectItem(json, "context_window");
    result->context_window =
        (item && cJSON_IsNumber(item) && item->valueint > 0) ? item->valueint : EDC_CONFIG_DEFAULT_CONTEXT_WINDOW;

    item = cJSON_GetObjectItem(json, "tool_max_output_size");
    result->tool_max_output_size =
        (item && cJSON_IsNumber(item)) ? item->valueint : EDC_CONFIG_DEFAULT_TOOL_MAX_OUTPUT_SIZE;

    item = cJSON_GetObjectItem(json, "sandbox");
    if (item && cJSON_IsObject(item))
    {
        cJSON *rw = cJSON_GetObjectItem(item, "rw_paths");
        if (rw && cJSON_IsArray(rw))
        {
            int size = cJSON_GetArraySize(rw);
            if (size > 0)
            {
                sds joined = sdsempty();
                for (int i = 0; i < size; i++)
                {
                    cJSON *elem = cJSON_GetArrayItem(rw, i);
                    if (elem && cJSON_IsString(elem))
                    {
                        if (sdslen(joined) > 0)
                            joined = sdscat(joined, ", ");
                        joined = sdscat(joined, elem->valuestring);
                    }
                }
                result->sandbox_rw_paths = joined;
            }
        }

        cJSON *ro = cJSON_GetObjectItem(item, "ro_paths");
        if (ro && cJSON_IsArray(ro))
        {
            int size = cJSON_GetArraySize(ro);
            if (size > 0)
            {
                sds joined = sdsempty();
                for (int i = 0; i < size; i++)
                {
                    cJSON *elem = cJSON_GetArrayItem(ro, i);
                    if (elem && cJSON_IsString(elem))
                    {
                        if (sdslen(joined) > 0)
                            joined = sdscat(joined, ", ");
                        joined = sdscat(joined, elem->valuestring);
                    }
                }
                result->sandbox_ro_paths = joined;
            }
        }
    }

    item = cJSON_GetObjectItem(json, "device_pty");
    if (item && cJSON_IsString(item))
        result->device_pty = sdsnew(item->valuestring);

    item = cJSON_GetObjectItem(json, "device_ip");
    if (item && cJSON_IsString(item))
        result->device_ip = sdsnew(item->valuestring);

    item = cJSON_GetObjectItem(json, "device_port");
    result->device_port = (item && cJSON_IsNumber(item)) ? item->valueint : EDC_CONFIG_DEFAULT_DEVICE_PORT;

    item = cJSON_GetObjectItem(json, "device_baud");
    result->device_baud = (item && cJSON_IsNumber(item)) ? item->valueint : EDC_CONFIG_DEFAULT_DEVICE_BAUD;

    item = cJSON_GetObjectItem(json, "device_transport");
    if (item && cJSON_IsString(item) && item->valuestring[0])
        result->device_transport = sdsnew(item->valuestring);
    else
        result->device_transport = sdsnew(EDC_CONFIG_DEFAULT_DEVICE_TRANSPORT);

    cJSON *channel = cJSON_GetObjectItem(json, "channel");
    (void)channel;

    cJSON_Delete(json);
    return result;
}

static int edc_init_env_get_configure(struct edc_init_env_result *result, const struct edc_init_env_result *defaults,
                                      const char *edc_home)
{
    if (!result)
        return -1;

    memset(result, 0, sizeof(*result));

    result->api_url =
        sdsnew((defaults && sdslen(defaults->api_url) > 0) ? defaults->api_url : EDC_CONFIG_DEFAULT_API_URL);
    result->model = sdsnew((defaults && sdslen(defaults->model) > 0) ? defaults->model : EDC_CONFIG_DEFAULT_MODEL);

    result->api_key = (defaults && sdslen(defaults->api_key) > 0) ? sdsnew(defaults->api_key) : NULL;
    result->max_iter = (defaults && defaults->max_iter > 0) ? defaults->max_iter : EDC_CONFIG_DEFAULT_MAX_ITER;
    result->context_window = (defaults && defaults->context_window > 0) ? defaults->context_window
                                                                       : EDC_CONFIG_DEFAULT_CONTEXT_WINDOW;
    result->tool_max_output_size = (defaults && defaults->tool_max_output_size > 0)
                                       ? defaults->tool_max_output_size
                                       : EDC_CONFIG_DEFAULT_TOOL_MAX_OUTPUT_SIZE;

    result->sandbox_rw_paths = (defaults && sdslen(defaults->sandbox_rw_paths) > 0)
                                   ? sdsnew(defaults->sandbox_rw_paths)
                                   : default_sandbox_rw_extra(edc_home);
    result->sandbox_ro_paths = (defaults && sdslen(defaults->sandbox_ro_paths) > 0) ? sdsnew(defaults->sandbox_ro_paths)
                                                                                    : default_sandbox_ro(edc_home);

    result->device_transport =
        sdsnew((defaults && sdslen(defaults->device_transport) > 0) ? defaults->device_transport
                                                                    : EDC_CONFIG_DEFAULT_DEVICE_TRANSPORT);
    result->device_ip =
        sdsnew((defaults && sdslen(defaults->device_ip) > 0) ? defaults->device_ip : EDC_CONFIG_DEFAULT_DEVICE_IP);
    result->device_port =
        (defaults && defaults->device_port > 0) ? defaults->device_port : EDC_CONFIG_DEFAULT_DEVICE_PORT;
    result->device_baud =
        (defaults && defaults->device_baud > 0) ? defaults->device_baud : EDC_CONFIG_DEFAULT_DEVICE_BAUD;
    result->device_pty = sdsnew((defaults && sdslen(defaults->device_pty) > 0) ? defaults->device_pty : "");

    return 0;
}

static bool edc_init_env_workspace(const char *dest_workspace)
{
    if (edc_file_is_dir(dest_workspace))
    {
        if (!edc_file_restrict_owner(dest_workspace))
            log_warn("cannot restrict the workspace %s to its owner", dest_workspace);
        return true;
    }

    log_info("Releasing bundled workspace (%zu files) to %s", edc_bundled_workspace_count, dest_workspace);

    if (!edc_dir_create_with_parents(dest_workspace, 0700, NULL))
    {
        log_error("Failed to create workspace directory %s", dest_workspace);
        return false;
    }

    for (size_t i = 0; i < edc_bundled_workspace_count; i++)
    {
        const struct edc_bundled_file *file = &edc_bundled_workspace_entries[i];
        sds dest_path = edc_path_join(dest_workspace, file->path, NULL);

        sds parent = edc_path_dirname(dest_path);
        bool parent_ok = edc_dir_create_with_parents(parent, 0755, NULL);
        sdsfree(parent);
        if (!parent_ok)
        {
            log_error("Failed to create parent directory for %s", dest_path);
            sdsfree(dest_path);
            return false;
        }

        EdcError *error = NULL;
        if (!edc_file_write(dest_path, (const char *)file->data, (ssize_t)file->size, &error))
        {
            log_error("Failed to write %s: %s", dest_path, error ? error->message : "Unknown");
            if (error)
                edc_error_free(error);
            sdsfree(dest_path);
            return false;
        }
        sdsfree(dest_path);
    }

    log_info("Bundled workspace released successfully");
    return true;
}

static bool edc_init_env_docs(const char *dest_docs)
{
    size_t written = 0;

    for (size_t i = 0; i < edc_bundled_docs_count; i++)
    {
        const struct edc_bundled_file *file = &edc_bundled_docs_entries[i];
        sds dest_path = edc_path_join(dest_docs, file->path, NULL);

        EdcError *error = NULL;
        sds current = edc_file_read(dest_path, &error);
        if (error)
            edc_error_free(error);

        const bool same = current && sdslen(current) == file->size && memcmp(current, file->data, file->size) == 0;
        sdsfree(current);
        if (same)
        {
            sdsfree(dest_path);
            continue;
        }

        sds parent = edc_path_dirname(dest_path);
        bool parent_ok = edc_dir_create_with_parents(parent, 0755, NULL);
        sdsfree(parent);
        if (!parent_ok)
        {
            log_error("Failed to create parent directory for %s", dest_path);
            sdsfree(dest_path);
            return false;
        }

        error = NULL;
        if (!edc_file_write(dest_path, (const char *)file->data, (ssize_t)file->size, &error))
        {
            log_error("Failed to write %s: %s", dest_path, error ? error->message : "Unknown");
            if (error)
                edc_error_free(error);
            sdsfree(dest_path);
            return false;
        }
        sdsfree(dest_path);
        written++;
    }

    if (written > 0)
        log_info("Released bundled manual (%zu of %zu files) to %s", written, edc_bundled_docs_count, dest_docs);
    return true;
}

static bool edc_init_env_colors(const char *dest_colors)
{
    size_t written = 0;

    for (size_t i = 0; i < edc_bundled_colors_count; i++)
    {
        const struct edc_bundled_file *file = &edc_bundled_colors_entries[i];
        sds dest_path = edc_path_join(dest_colors, file->path, NULL);

        EdcError *error = NULL;
        sds current = edc_file_read(dest_path, &error);
        if (error)
            edc_error_free(error);

        const bool same = current && sdslen(current) == file->size && memcmp(current, file->data, file->size) == 0;
        sdsfree(current);
        if (same)
        {
            sdsfree(dest_path);
            continue;
        }

        sds parent = edc_path_dirname(dest_path);
        bool parent_ok = edc_dir_create_with_parents(parent, 0755, NULL);
        sdsfree(parent);
        if (!parent_ok)
        {
            log_error("Failed to create parent directory for %s", dest_path);
            sdsfree(dest_path);
            return false;
        }

        error = NULL;
        if (!edc_file_write(dest_path, (const char *)file->data, (ssize_t)file->size, &error))
        {
            log_error("Failed to write %s: %s", dest_path, error ? error->message : "Unknown");
            if (error)
                edc_error_free(error);
            sdsfree(dest_path);
            return false;
        }
        sdsfree(dest_path);
        written++;
    }

    if (written > 0)
        log_info("Released bundled colorschemes (%zu of %zu files) to %s", written,
                 edc_bundled_colors_count, dest_colors);
    return true;
}

static sds *split_paths(const char *input)
{
    if (!input || !input[0])
        return NULL;

    int count;
    sds *parts = sdssplitlen(input, (ssize_t)strlen(input), ",", 1, &count);
    if (!parts || !parts[0])
        return NULL;

    int valid = 0;
    for (int i = 0; i < count; i++)
    {
        parts[i] = sdstrim(parts[i], " \t\r\n");
        if (parts[i][0])
            valid++;
    }

    if (valid == 0)
    {
        sdsfreesplitres(parts, count);
        return NULL;
    }

    sds *result = EDC_NEW0(sds, valid + 1);
    int idx = 0;
    for (int i = 0; i < count; i++)
    {
        if (parts[i][0])
            result[idx++] = sdsdup(parts[i]);
    }
    sdsfreesplitres(parts, count);
    return result;
}

static void build_sandbox_rw(cJSON *sandbox, const char *rw_paths_str)
{
    cJSON *arr = cJSON_CreateArray();

    sds *paths = split_paths(rw_paths_str);
    if (paths)
    {
        for (int i = 0; paths[i]; i++)
            cJSON_AddItemToArray(arr, cJSON_CreateString(paths[i]));
        for (int i = 0; paths[i]; i++)
            sdsfree(paths[i]);
        free(paths);
    }

    cJSON_AddItemToObject(sandbox, "rw_paths", arr);
}

void edc_init_env_result_free(struct edc_init_env_result *result)
{
    if (!result)
        return;

    sdsfree(result->api_key);
    sdsfree(result->api_url);
    sdsfree(result->model);
    sdsfree(result->sandbox_rw_paths);
    sdsfree(result->sandbox_ro_paths);
    sdsfree(result->device_pty);
    sdsfree(result->device_ip);
    sdsfree(result->device_transport);
}

static void ensure_int_key(cJSON *obj, const char *key, int def, bool *changed)
{
    if (cJSON_GetObjectItem(obj, key))
        return;
    cJSON_AddNumberToObject(obj, key, def);
    *changed = true;
}

static void ensure_positive_int_key(cJSON *obj, const char *key, int def, bool *changed)
{
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (!item)
    {
        cJSON_AddNumberToObject(obj, key, def);
        *changed = true;
        return;
    }
    if (cJSON_IsNumber(item) && item->valueint > 0)
        return;
    log_info("config.json: '%s' = %d is not a usable value, resetting to %d", key,
             cJSON_IsNumber(item) ? item->valueint : 0, def);
    cJSON_DeleteItemFromObject(obj, key);
    cJSON_AddNumberToObject(obj, key, def);
    *changed = true;
}

static void ensure_str_key(cJSON *obj, const char *key, const char *def, bool *changed)
{
    if (cJSON_GetObjectItem(obj, key))
        return;
    cJSON_AddStringToObject(obj, key, def);
    *changed = true;
}

static void drop_obsolete_keys(cJSON *conf, bool *changed)
{
    static const char *const obsolete[] = {"load_n_histories", "memory_compress_threshold",
                                           "group_fold_msg_threshold", NULL};

    for (int i = 0; obsolete[i]; i++)
    {
        if (!cJSON_GetObjectItem(conf, obsolete[i]))
            continue;
        cJSON_DeleteItemFromObject(conf, obsolete[i]);
        *changed = true;
        log_info("config.json: dropped obsolete key '%s'", obsolete[i]);
    }
}

static bool json_array_has_string(cJSON *arr, const char *s)
{
    for (int i = 0; arr && i < cJSON_GetArraySize(arr); i++)
    {
        cJSON *e = cJSON_GetArrayItem(arr, i);
        if (e && cJSON_IsString(e) && strcmp(e->valuestring, s) == 0)
            return true;
    }
    return false;
}

static bool json_array_add_unique(cJSON *arr, const char *s)
{
    if (!arr || !s || !s[0] || json_array_has_string(arr, s))
        return false;
    cJSON_AddItemToArray(arr, cJSON_CreateString(s));
    return true;
}

static void ensure_sandbox(cJSON *conf, const char *edc_home, bool *changed)
{
    cJSON *sandbox = cJSON_GetObjectItem(conf, "sandbox");
    if (!sandbox || !cJSON_IsObject(sandbox))
    {
        if (sandbox)
            cJSON_DeleteItemFromObject(conf, "sandbox");
        sandbox = cJSON_AddObjectToObject(conf, "sandbox");
        *changed = true;
    }

    if (!cJSON_GetObjectItem(sandbox, "rw_paths"))
    {
        sds paths = default_sandbox_rw_extra(edc_home);
        build_sandbox_rw(sandbox, paths);
        sdsfree(paths);
        *changed = true;
    }

    if (!cJSON_GetObjectItem(sandbox, "ro_paths"))
    {
        sds ro_defaults = default_sandbox_ro(edc_home);
        sds *ro = split_paths(ro_defaults);
        cJSON *arr = cJSON_CreateArray();
        if (ro)
        {
            for (int i = 0; ro[i]; i++)
                cJSON_AddItemToArray(arr, cJSON_CreateString(ro[i]));
            for (int i = 0; ro[i]; i++)
                sdsfree(ro[i]);
            free(ro);
        }
        cJSON_AddItemToObject(sandbox, "ro_paths", arr);
        sdsfree(ro_defaults);
        *changed = true;
    }

    {
        cJSON *ro = cJSON_GetObjectItem(sandbox, "ro_paths");
        if (ro && cJSON_IsArray(ro))
        {
            bool had_root = false;
            for (int i = cJSON_GetArraySize(ro) - 1; i >= 0; i--)
            {
                cJSON *e = cJSON_GetArrayItem(ro, i);
                if (e && cJSON_IsString(e) && strcmp(e->valuestring, "/") == 0)
                {
                    cJSON_DeleteItemFromArray(ro, i);
                    had_root = true;
                }
            }
            if (had_root)
            {
                sds ro_defaults = default_sandbox_ro(edc_home);
                sds *ro_paths = split_paths(ro_defaults);
                for (int i = 0; ro_paths && ro_paths[i]; i++)
                {
                    bool present = false;
                    for (int j = 0; j < cJSON_GetArraySize(ro); j++)
                    {
                        cJSON *e = cJSON_GetArrayItem(ro, j);
                        if (e && cJSON_IsString(e) && strcmp(e->valuestring, ro_paths[i]) == 0)
                        {
                            present = true;
                            break;
                        }
                    }
                    if (!present)
                        cJSON_AddItemToArray(ro, cJSON_CreateString(ro_paths[i]));
                }
                for (int i = 0; ro_paths && ro_paths[i]; i++)
                    sdsfree(ro_paths[i]);
                free(ro_paths);
                sdsfree(ro_defaults);
                *changed = true;
                log_info("config.json: migrated sandbox ro_paths away from '/' to the system whitelist");
            }
        }
    }

    if (!cJSON_GetObjectItem(sandbox, "enable"))
    {
        cJSON_AddBoolToObject(sandbox, "enable", edc_platform_has_sandbox());
        *changed = true;
    }

    {
        cJSON *deny = cJSON_GetObjectItem(sandbox, "deny_paths");
        const bool seed = !deny || (cJSON_IsArray(deny) && cJSON_GetArraySize(deny) == 0);
        if (!deny)
        {
            cJSON_AddItemToObject(sandbox, "deny_paths", cJSON_CreateArray());
            deny = cJSON_GetObjectItem(sandbox, "deny_paths");
            *changed = true;
        }
        if (seed && cJSON_IsArray(deny))
        {
            sds *defaults = edc_config_default_deny_paths();
            for (int i = 0; defaults && defaults[i]; i++)
            {
                cJSON_AddItemToArray(deny, cJSON_CreateString(defaults[i]));
                sdsfree(defaults[i]);
            }
            free(defaults);
            if (cJSON_GetArraySize(deny) > 0)
                *changed = true;
        }

        if (cJSON_IsArray(deny))
        {
            sds *own = edc_config_own_secret_paths(edc_home);
            for (int i = 0; own && own[i]; i++)
            {
                if (json_array_add_unique(deny, own[i]))
                {
                    log_info("config.json: denied the app's own secret '%s'", own[i]);
                    *changed = true;
                }
                sdsfree(own[i]);
            }
            free(own);

            sds *appeared = edc_config_default_deny_paths();
            for (int i = 0; appeared && appeared[i]; i++)
            {
                if (json_array_add_unique(deny, appeared[i]))
                {
                    log_info("config.json: auto-denied credential path '%s'", appeared[i]);
                    *changed = true;
                }
                sdsfree(appeared[i]);
            }
            free(appeared);
        }
    }

    {
        sds retired = edc_path_join(edc_home, "sandbox", NULL);
        cJSON *rw = cJSON_GetObjectItem(sandbox, "rw_paths");
        if (rw && cJSON_IsArray(rw))
        {
            for (int i = cJSON_GetArraySize(rw) - 1; i >= 0; i--)
            {
                cJSON *e = cJSON_GetArrayItem(rw, i);
                if (e && cJSON_IsString(e) && strcmp(e->valuestring, retired) == 0)
                {
                    cJSON_DeleteItemFromArray(rw, i);
                    *changed = true;
                    log_info("config.json: dropped retired sandbox path '%s'", retired);
                }
            }
        }
        sdsfree(retired);
    }
}

static void edc_init_env_conf_topup(const char *conf_file, const char *edc_home)
{
    if (!edc_file_is_regular(conf_file))
        return;

    EdcError *error = NULL;
    sds contents = edc_file_read(conf_file, &error);
    if (!contents)
    {
        log_error("read %s failed: %s", conf_file, error ? error->message : "Unknown");
        if (error)
            edc_error_free(error);
        return;
    }

    cJSON *conf = cJSON_Parse(contents);
    sdsfree(contents);
    if (!conf || !cJSON_IsObject(conf))
    {
        if (conf)
            cJSON_Delete(conf);
        log_warn("%s is not a JSON object, skipping config top-up", conf_file);
        return;
    }

    bool changed = false;

    ensure_str_key(conf, "api_url", EDC_CONFIG_DEFAULT_API_URL, &changed);
    ensure_str_key(conf, "model", EDC_CONFIG_DEFAULT_MODEL, &changed);
    ensure_int_key(conf, "max_iter", EDC_CONFIG_DEFAULT_MAX_ITER, &changed);
    ensure_positive_int_key(conf, "context_window", EDC_CONFIG_DEFAULT_CONTEXT_WINDOW, &changed);
    ensure_int_key(conf, "tool_max_output_size", EDC_CONFIG_DEFAULT_TOOL_MAX_OUTPUT_SIZE, &changed);

    ensure_sandbox(conf, edc_home, &changed);

    cJSON *channel = cJSON_GetObjectItem(conf, "channel");
    if (!channel || !cJSON_IsObject(channel))
    {
        if (channel)
            cJSON_DeleteItemFromObject(conf, "channel");
        channel = cJSON_AddObjectToObject(conf, "channel");
        changed = true;
    }
    ensure_str_key(channel, "type", EDC_CONFIG_DEFAULT_CHANNEL_TYPE, &changed);

    ensure_str_key(conf, "device_transport", EDC_CONFIG_DEFAULT_DEVICE_TRANSPORT, &changed);
    ensure_str_key(conf, "device_ip", EDC_CONFIG_DEFAULT_DEVICE_IP, &changed);
    ensure_int_key(conf, "device_port", EDC_CONFIG_DEFAULT_DEVICE_PORT, &changed);
    ensure_int_key(conf, "device_baud", EDC_CONFIG_DEFAULT_DEVICE_BAUD, &changed);
    ensure_str_key(conf, "device_pty", EDC_CONFIG_DEFAULT_DEVICE_PTY, &changed);

    drop_obsolete_keys(conf, &changed);

    if (changed)
    {
        char *config_str = cJSON_Print(conf);
        EdcError *werr = NULL;
        if (!edc_file_write(conf_file, config_str, -1, &werr))
        {
            log_error("save config to %s failed: %s", conf_file, werr ? werr->message : "Unknown");
            if (werr)
                edc_error_free(werr);
        }
        else
        {
            log_info("config.json updated with default keys / obsolete keys removed");
        }
        cJSON_free(config_str);
    }

    cJSON_Delete(conf);
}

static bool edc_init_env_conf_file(const char *conf_file, const char *edc_home)
{
    bool is_create = !edc_file_is_regular(conf_file);
    sds edc_home_dir = edc_path_dirname(conf_file);

    if (!edc_secret_init(is_create, edc_home_dir))
    {
        log_error("Failed to initialize secret module");
        sdsfree(edc_home_dir);
        return false;
    }
    sdsfree(edc_home_dir);

    struct edc_init_env_result *existing = load_existing_config(conf_file);

    struct edc_init_env_result env_result;
    memset(&env_result, 0, sizeof(env_result));

    if (edc_init_env_get_configure(&env_result, existing, edc_home) != 0)
    {
        log_error("Configuration cancelled or failed.");
        edc_init_env_result_free(existing);
        free(existing);
        return false;
    }
    edc_init_env_result_free(existing);
    free(existing);

    if (sdslen(env_result.api_url) == 0)
    {
        log_error("API URL is required.");
        goto exit_free_env;
    }
    if (sdslen(env_result.model) == 0)
    {
        log_error("Model is required.");
        goto exit_free_env;
    }
    if (env_result.max_iter == 0 || env_result.max_iter < -1)
    {
        log_error("Max Iterations must be -1 (unlimited) or a positive integer.");
        goto exit_free_env;
    }
    if (env_result.tool_max_output_size <= 0)
    {
        log_error("Tool Max Output Size must be greater than 0.");
        goto exit_free_env;
    }

    cJSON *config = cJSON_CreateObject();

    sds encrypted_api_key = NULL;
    if (env_result.api_key && sdslen(env_result.api_key) > 0)
    {
        encrypted_api_key = edc_secret_encrypt(env_result.api_key);
        if (!encrypted_api_key)
        {
            log_error("Cannot encrypt the API key (is the master key loaded?); aborting "
                      "before %s is written",
                      conf_file);
            cJSON_Delete(config);
            goto exit_free_env;
        }
    }
    cJSON_AddStringToObject(config, "api_key", encrypted_api_key ? encrypted_api_key : "");
    sdsfree(encrypted_api_key);

    cJSON_AddStringToObject(config, "model", env_result.model);
    cJSON_AddStringToObject(config, "api_url", env_result.api_url);
    if (is_create)
        cJSON_AddStringToObject(config, "theme", "tokyonight-moon");
    cJSON_AddNumberToObject(config, "max_iter", env_result.max_iter);
    cJSON_AddNumberToObject(config, "context_window", env_result.context_window);
    cJSON_AddNumberToObject(config, "tool_max_output_size", env_result.tool_max_output_size);

    cJSON *sandbox = cJSON_CreateObject();
    build_sandbox_rw(sandbox, env_result.sandbox_rw_paths);
    {
        sds *ro = split_paths(env_result.sandbox_ro_paths);
        cJSON *ro_arr = cJSON_CreateArray();
        if (ro)
        {
            for (int i = 0; ro[i]; i++)
                cJSON_AddItemToArray(ro_arr, cJSON_CreateString(ro[i]));
            for (int i = 0; ro[i]; i++)
                sdsfree(ro[i]);
            free(ro);
        }
        cJSON_AddItemToObject(sandbox, "ro_paths", ro_arr);
    }
    {
        cJSON *deny_arr = cJSON_CreateArray();
        sds *deny = edc_config_default_deny_paths();
        for (int i = 0; deny && deny[i]; i++)
        {
            cJSON_AddItemToArray(deny_arr, cJSON_CreateString(deny[i]));
            sdsfree(deny[i]);
        }
        free(deny);
        sds *own = edc_config_own_secret_paths(edc_home);
        for (int i = 0; own && own[i]; i++)
        {
            json_array_add_unique(deny_arr, own[i]);
            sdsfree(own[i]);
        }
        free(own);
        cJSON_AddItemToObject(sandbox, "deny_paths", deny_arr);
    }
    cJSON_AddItemToObject(config, "sandbox", sandbox);

    cJSON *channel = cJSON_CreateObject();
    cJSON_AddStringToObject(channel, "type", "adapter");

    cJSON_AddItemToObject(config, "channel", channel);

    cJSON_AddStringToObject(config, "device_transport", env_result.device_transport);
    cJSON_AddStringToObject(config, "device_ip", env_result.device_ip);
    cJSON_AddNumberToObject(config, "device_port", env_result.device_port);
    cJSON_AddNumberToObject(config, "device_baud",
                            env_result.device_baud > 0 ? env_result.device_baud : EDC_CONFIG_DEFAULT_DEVICE_BAUD);
    cJSON_AddStringToObject(config, "device_pty",
                            (env_result.device_pty && sdslen(env_result.device_pty) > 0) ? env_result.device_pty : "");

    char *config_str = cJSON_Print(config);
    EdcError *error = NULL;
    if (!edc_file_write(conf_file, config_str, -1, &error))
    {
        log_error("save config to %s failed: %s", conf_file, error ? error->message : "Unknown");
        cJSON_Delete(config);
        cJSON_free(config_str);
        if (error)
            edc_error_free(error);
        goto exit_free_env;
    }

    cJSON_Delete(config);
    cJSON_free(config_str);

    edc_init_env_result_free(&env_result);
    return true;

exit_free_env:
    edc_init_env_result_free(&env_result);
    return false;
}

bool edc_init_env(const char *edc_home, bool setup)
{
    sds workspace = edc_path_join(edc_home, "workspace", NULL);
    sds docs = edc_path_join(edc_home, "docs", NULL);
    sds colors = edc_path_join(edc_home, "colors", NULL);
    sds conf_file = edc_path_join(edc_home, "config.json", NULL);

    bool ret = true;
    if (!edc_file_is_dir(edc_home))
    {
        if (!edc_dir_create_with_parents(edc_home, 0700, NULL))
        {
            log_error("Failed to create directory %s", edc_home);
            ret = false;
            goto exit_;
        }
    }
    else if (!edc_file_restrict_owner(edc_home))
    {
        log_warn("cannot restrict %s to its owner; other local users may be able to read the "
                 "config and the conversation history stored below it",
                 edc_home);
    }

    if (setup || !edc_file_is_regular(conf_file))
    {
        if (!edc_init_env_conf_file(conf_file, edc_home))
        {
            log_error("Failed to initialize config file.");
            ret = false;
            goto exit_;
        }
    }
    else
    {
        edc_init_env_conf_topup(conf_file, edc_home);
    }

    if (!edc_init_env_workspace(workspace))
    {
        log_error("Failed to initialize workspace.");
        ret = false;
        goto exit_;
    }

    if (!edc_init_env_docs(docs))
    {
        log_error("Failed to initialize docs.");
        ret = false;
        goto exit_;
    }

    if (!edc_init_env_colors(colors))
    {
        log_error("Failed to initialize colorschemes.");
        ret = false;
        goto exit_;
    }

exit_:
    sdsfree(workspace);
    sdsfree(docs);
    sdsfree(colors);
    sdsfree(conf_file);
    return ret;
}
