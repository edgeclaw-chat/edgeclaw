#ifndef __EDC_LEX_H__
#define __EDC_LEX_H__
#include "sds.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum
{
    TK_SLASH_CMD,         /* /name（位置 0） */
    TK_TEXT,
    TK_STRING,
    TK_BAD_QUOTED,
    TK_SIGIL_NEWGROUP,    /* + （位置 0） */
    TK_SIGIL_LOCALSHELL,
    TK_RAW_REST,          /* ! 之后到输入尾的原文 */
    TK_PIPE,              /* | */
    TK_SEQ,               /* ; */
    TK_ANDAND,            /* && */
    TK_OROR,              /* || */
    TK_BG,
    TK_REDIR,
    TK_OPT,
    TK_OPTARG,
    TK_EOF,
} edc_tok_kind;

typedef enum
{
    EDC_LEX_SHELL_ON,
    EDC_LEX_SHELL_OFF,
} edc_lex_mode;

typedef struct
{
    edc_tok_kind kind;
    sds value;
    bool has_var_refs;
    int fd;
    bool append;
    size_t begin, end; /* 在输入中的字节区间 */
} edc_tok;

typedef struct
{
    edc_tok *toks;
    int count;
    bool saw_disabled;
    size_t disabled_at;
    edc_lex_mode mode;
    bool adjacent_quoted;
    size_t adjacent_at;
} edc_lex_out;

bool edc_lex(const char *src, edc_lex_mode mode, edc_lex_out *out);
void edc_lex_out_free(edc_lex_out *out);

static inline sds edc_lex_unterminated_quote(const char *text, size_t col)
{
    char snippet[32];
    size_t n = 0;
    while (text && text[n] && text[n] != '\n' && n + 1 < sizeof(snippet))
    {
        snippet[n] = text[n];
        n++;
    }
    snippet[n] = '\0';
    const bool cut = text && text[n] && text[n] != '\n';
    return sdscatprintf(sdsempty(),
                        "Unterminated quoted string at column %zu: `%s%s` never closes — every quote on a shell "
                        "line must close, e.g. `\"text\"`.",
                        col, snippet, cut ? "…" : "");
}

static inline sds edc_lex_adjacent_quotes(size_t col)
{
    return sdscatprintf(sdsempty(),
                        "Two quoted strings sit next to each other at column %zu. A word carries ONE pair of "
                        "quotes, and adjacent quoted strings are not joined — put the whole text inside one "
                        "pair instead: `\"part one part two\"`.",
                        col);
}

#endif
