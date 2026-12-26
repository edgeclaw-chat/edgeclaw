#include "edc_lua_runtime.h"
#include "edc_lua_plugin.h"
#include "edc_error.h"
#include "edc_file_utils.h"
#include "edc_path.h"
#include "edc_toolbox.h"
#include "edc_tools.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct loaded_plugin
{
    struct edc_lua_plugin *plugin;
    struct loaded_plugin *next;
};

static struct loaded_plugin *g_plugins;

struct name_list
{
    char **items;
    int n;
    int cap;
};

static int cmp_strptr(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void collect_lua_name(const char *name, int type, void *userdata)
{
    struct name_list *list = userdata;
    if (type != UV_DIRENT_FILE || !name)
        return;
    size_t len = strlen(name);
    if (len < 4 || strcmp(name + len - 4, ".lua") != 0)
        return;
    if (list->n == list->cap)
    {
        int cap = list->cap ? list->cap * 2 : 8;
        char **grown = realloc(list->items, (size_t)cap * sizeof(*grown));
        if (!grown)
            return;
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->n++] = strdup(name);
}

int edc_lua_plugins_load(struct edc_toolbox *tb, struct edc_scheduler *sched, const char *plugins_dir)
{
    if (!tb || !plugins_dir || !*plugins_dir)
        return 0;
    if (!edc_file_is_dir(plugins_dir))
        return 0;

    struct name_list names = {0};
    EdcError *err = NULL;
    if (!edc_dir_foreach(plugins_dir, collect_lua_name, &names, &err))
    {
        log_warn("lua plugin: cannot scan %s: %s", plugins_dir, err && err->message ? err->message : "unknown");
        edc_error_free(err);
    }
    if (names.n == 0)
    {
        free(names.items);
        return 0;
    }
    qsort(names.items, (size_t)names.n, sizeof(*names.items), cmp_strptr);

    int count = 0;
    for (int i = 0; i < names.n; i++)
    {
        sds path = edc_path_join(plugins_dir, names.items[i], NULL);
        struct edc_lua_plugin *p = edc_lua_load_tool_plugin(path, sched);
        if (!p)
        {
            log_warn("lua plugin: failed to load %s", path);
            sdsfree(path);
            continue;
        }
        p->tool.tb = tb;
        edc_toolbox_register(tb, p->tool.tool);
        struct loaded_plugin *node = calloc(1, sizeof(*node));
        node->plugin = p;
        node->next = g_plugins;
        g_plugins = node;
        count++;
        sdsfree(path);
    }
    for (int i = 0; i < names.n; i++)
        free(names.items[i]);
    free(names.items);
    return count;
}

void edc_lua_plugins_free(void)
{
    struct loaded_plugin *node = g_plugins;
    while (node)
    {
        struct loaded_plugin *next = node->next;
        if (node->plugin)
        {
            /* edc_toolbox_unregister 已通过 edc_tool_free 释放 tool，清掉悬垂指针。 */
            if (node->plugin->tool.tool && node->plugin->tool.tb)
                edc_toolbox_unregister(node->plugin->tool.tb, node->plugin->tool.tool->name);
            node->plugin->tool.tool = NULL;
            edc_lua_plugin_free(node->plugin);
        }
        free(node);
        node = next;
    }
    g_plugins = NULL;
}
