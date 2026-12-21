#include "edc_cmd_parse.h"
#include "edc_string_utils.h"
#include <stdlib.h>
#include <string.h>

#define DESC_MAX EDC_TASK_DESC_MAX

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void append_codepoint(sds *out, unsigned long cp)
{
    if (cp <= 0x7F)
    {
        const char one = (char)cp;
        *out = sdscatlen(*out, &one, 1);
    }
    else if (cp <= 0x7FF)
    {
        char buf[2];
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        *out = sdscatlen(*out, buf, 2);
    }
    else if (cp <= 0xFFFF)
    {
        char buf[3];
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        *out = sdscatlen(*out, buf, 3);
    }
    else if (cp <= 0x10FFFF)
    {
        char buf[4];
        buf[0] = (char)(0xF0 | (cp >> 18));
        buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (cp & 0x3F));
        *out = sdscatlen(*out, buf, 4);
    }
    else
    {
        *out = sdscatlen(*out, "?", 1);
    }
}

static void ansi_c_escape(sds *out, const char **pp)
{
    const char *q = *pp + 1;
    switch (*q)
    {
    case 'n': *out = sdscatlen(*out, "\n", 1); *pp = q + 1; return;
    case 't': *out = sdscatlen(*out, "\t", 1); *pp = q + 1; return;
    case 'r': *out = sdscatlen(*out, "\r", 1); *pp = q + 1; return;
    case 'v': *out = sdscatlen(*out, "\v", 1); *pp = q + 1; return;
    case 'f': *out = sdscatlen(*out, "\f", 1); *pp = q + 1; return;
    case 'b': *out = sdscatlen(*out, "\b", 1); *pp = q + 1; return;
    case 'a': *out = sdscatlen(*out, "\a", 1); *pp = q + 1; return;
    case 'e': *out = sdscatlen(*out, "\033", 1); *pp = q + 1; return;
    case '\\':
    case '"':
    case '\'':
    case '?': *out = sdscatlen(*out, q, 1); *pp = q + 1; return;
    case 'x':
    {
        const int hi = hex_digit(q[1]);
        if (hi >= 0)
        {
            const int lo = hex_digit(q[2]);
            const char ch = (char)((lo < 0) ? hi : hi * 16 + lo);
            *out = sdscatlen(*out, &ch, 1);
            *pp = q + ((lo < 0) ? 2 : 3);
            return;
        }
        break;
    }
    case 'u':
    case 'U':
    {
        const int want = (*q == 'u') ? 4 : 8;
        unsigned long cp = 0;
        int got = 0;
        while (got < want && hex_digit(q[1 + got]) >= 0)
        {
            cp = cp * 16 + (unsigned long)hex_digit(q[1 + got]);
            got++;
        }
        if (got > 0)
        {
            append_codepoint(out, cp);
            *pp = q + 1 + got;
            return;
        }
        break;
    }
    default: break;
    }

    if (*q >= '0' && *q <= '7')
    {
        int v = 0;
        int used = 0;
        while (used < 3 && q[used] >= '0' && q[used] <= '7')
        {
            v = v * 8 + (q[used] - '0');
            used++;
        }
        const char ch = (char)(v & 0xFF);
        *out = sdscatlen(*out, &ch, 1);
        *pp = q + used;
        return;
    }

    *out = sdscatlen(*out, "\\", 1);
    *pp = q;
}

typedef enum
{
    EDC_Q_RAW,    /* '…'            */
    EDC_Q_DOUBLE, /* "…"            */
    EDC_Q_ANSI,
} edc_quote_mode;

static sds scan_region(const char *s, edc_quote_mode mode, int opener, const char **end_out)
{
    const char q = s[0];
    const char *p = s + opener;
    sds out = sdsempty();

    while (*p)
    {
        bool closes = true;
        for (int i = 0; i < opener; i++)
        {
            if (p[i] != q)
            {
                closes = false;
                break;
            }
        }
        if (closes)
        {
            *end_out = p + opener;
            return out;
        }

        if (mode == EDC_Q_ANSI && *p == '\\' && p[1])
        {
            ansi_c_escape(&out, &p);
            continue;
        }
        if (mode == EDC_Q_DOUBLE && *p == '\\' && p[1])
        {
            if (p[1] == '"' || p[1] == '\\')
            {
                out = sdscatlen(out, p + 1, 1);
                p += 2;
                continue;
            }
            if (p[1] == '\n')
            {
                p += 2;
                continue;
            }
        }
        out = sdscatlen(out, p, 1);
        p++;
    }

    sdsfree(out);
    return NULL;
}

sds edc_cmd_unquote(const char *s, const char **end_out)
{
    if (!s || !end_out)
        return NULL;

    if (s[0] == '$' && s[1] == '\'')
        return scan_region(s + 1, EDC_Q_ANSI, 1, end_out);

    if (strlen(s) >= 3)
    {
        if (strncmp(s, "\"\"\"", 3) == 0)
            return scan_region(s, EDC_Q_DOUBLE, 3, end_out);
        if (strncmp(s, "'''", 3) == 0)
            return scan_region(s, EDC_Q_ANSI, 3, end_out);
    }

    if (*s == '"')
        return scan_region(s, EDC_Q_DOUBLE, 1, end_out);
    if (*s == '\'')
        return scan_region(s, EDC_Q_RAW, 1, end_out);
    return NULL;
}

void edc_cmd_parse_task_opts(sds arg, struct edc_cmd_task_opts *opts)
{
    if (!opts)
        return;
    memset(opts, 0, sizeof(*opts));
    if (!arg)
        return;

    sds remaining = sdsnew(arg);

    if (sdslen(remaining) > 0 && remaining[sdslen(remaining) - 1] == '&')
    {
        opts->bg = true;
        sdssetlen(remaining, sdslen(remaining) - 1);
        sdstrim(remaining, " \t");
    }

    char *s = remaining;
    while (*s == ' ' || *s == '\t')
        s++;

    bool input_consumed = false;

    if (*s == '"' || *s == '\'' || (*s == '$' && s[1] == '\''))
    {
        const char *end = NULL;
        opts->input = edc_cmd_unquote(s, &end);
        if (opts->input)
        {
            opts->literal = (*s == '\'' || *s == '$');
            sdsrange(remaining, (int)(end - remaining), -1);
            sdstrim(remaining, " \t");
            input_consumed = true;
        }
    }
    if (!input_consumed)
    {
        opts->input = sdsdup(remaining);
        sdsfree(remaining);
        remaining = NULL;
    }

    if (opts->input)
    {
        opts->desc = edc_str_utf8_truncate(opts->input, DESC_MAX, true);
    }

    if (remaining)
    {
        sds work = sdsdup(remaining);
        char *p = work;
        while (*p)
        {
            while (*p == ' ')
                p++;
            if (*p == '\0')
                break;

            if (strncmp(p, "--bg", 4) == 0 && (p[4] == ' ' || p[4] == '\0'))
            {
                opts->bg = true;
                p += 4;
                continue;
            }
            if (strncmp(p, "--new-group", 11) == 0 && (p[11] == ' ' || p[11] == '\0'))
            {
                opts->new_group = true;
                p += 11;
                continue;
            }
            if (strncmp(p, "-d ", 3) == 0)
            {
                p += 3;
                while (*p == ' ')
                    p++;
                char *start = p;
                while (*p && *p != ' ')
                    p++;
                if (p > start)
                {
                    opts->dep_count++;
                    opts->dep_ids = realloc(opts->dep_ids, (size_t)opts->dep_count * sizeof(sds));
                    opts->dep_ids[opts->dep_count - 1] = sdsnewlen(start, p - start);
                }
                continue;
            }
            if (strncmp(p, "--group ", 8) == 0 || strncmp(p, "-g ", 3) == 0)
            {
                p += (p[1] == '-') ? 8 : 3;
                while (*p == ' ')
                    p++;
                while (*p && *p != ' ')
                    p++;
                continue;
            }
            {
                char *start = p;
                while (*p && *p != ' ')
                    p++;
                if (!opts->unknown_option)
                    opts->unknown_option = sdsnewlen(start, (size_t)(p - start));
            }
        }
        sdsfree(work);
        sdsfree(remaining);
        remaining = NULL;
    }
}

void edc_cmd_task_opts_free(struct edc_cmd_task_opts *opts)
{
    if (!opts)
        return;
    if (opts->desc)
        sdsfree(opts->desc);
    if (opts->input)
        sdsfree(opts->input);
    if (opts->unknown_option)
        sdsfree(opts->unknown_option);
    for (int i = 0; i < opts->dep_count; i++)
        sdsfree(opts->dep_ids[i]);
    free(opts->dep_ids);
    memset(opts, 0, sizeof(*opts));
}

static const struct
{
    const char *text;
    const char *brief;
} k_shell_options[] = {
    {"--bg", "run the task in the background"},
    {"--new-group", "put the task in a group of its own"},
    {"-g <group>", "put the task in that existing group"},
    {"--group <id>", "same as -g"},
    {"-d <task>", "wait for that task and inject its output"},
};
#define EDC_SHELL_OPTION_COUNT (sizeof(k_shell_options) / sizeof(k_shell_options[0]))

size_t edc_cmd_shell_option_count(void)
{
    return EDC_SHELL_OPTION_COUNT;
}

const char *edc_cmd_shell_option_text(size_t index)
{
    return index < EDC_SHELL_OPTION_COUNT ? k_shell_options[index].text : NULL;
}

const char *edc_cmd_shell_option_brief(size_t index)
{
    return index < EDC_SHELL_OPTION_COUNT ? k_shell_options[index].brief : NULL;
}
