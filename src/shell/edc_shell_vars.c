#include "edc_shell_vars.h"
#include "sds.h"
#include <stdlib.h>
#include <string.h>

static bool all_digits(const char *s, size_t n)
{
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

sds edc_shell_expand_vars(const char *input, edc_shell_var_resolver_fn resolver, void *user_data, sds *out_error)
{
    if (out_error)
        *out_error = NULL;
    sds result = sdsempty();
    const char *p = input;

    while (*p)
    {
        if (p[0] != '{' || p[1] != '{')
        {
            result = sdscatlen(result, p, 1);
            p++;
            continue;
        }

        const char *close = strstr(p + 2, "}}");
        if (!close)
        {
            result = sdscatlen(result, "{{", 2);
            p += 2;
            continue;
        }
        const char *after = close + 2;
        sds body = sdsnewlen(p + 2, (size_t)(close - (p + 2)));

        const char *key = all_digits(body, sdslen(body)) ? body : NULL;

        if (!key)
        {
            result = sdscatprintf(result, "{{%s}}", body);
            sdsfree(body);
            p = after;
            continue;
        }

        sds val = resolver(key, user_data);
        if (!val)
        {
            if (out_error)
                *out_error = sdscatprintf(sdsempty(), "{{%s}}: no output", key);
            sdsfree(body);
            sdsfree(result);
            return NULL;
        }
        result = sdscatsds(result, val);
        sdsfree(val);
        sdsfree(body);
        p = after;
    }

    return result;
}
