#ifndef EDC_COLORSCHEME_H
#define EDC_COLORSCHEME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum edc_cs_role
{
    EDC_CS_WINDOW_BG = 0,
    EDC_CS_PANE_BG,
    EDC_CS_TEXT_DIM,
    EDC_CS_TEXT,
    EDC_CS_LINE_DIM,
    EDC_CS_DIALOG_BG,
    EDC_CS_ACCENT,
    EDC_CS_OK,
    EDC_CS_WARN,
    EDC_CS_ERROR,
    EDC_CS_INTERRUPTED,
    EDC_CS_THOUGHT_OPEN,
    EDC_CS_THOUGHT_CLOSED,
    EDC_CS_PROMPT,
    EDC_CS_USER_RULE,
    EDC_CS_MD_H1,
    EDC_CS_MD_H1_BG,
    EDC_CS_MD_H2,
    EDC_CS_MD_H3,
    EDC_CS_MD_H4,
    EDC_CS_MD_H5,
    EDC_CS_MD_H6,
    EDC_CS_MD_CODE,
    EDC_CS_MD_CODE_INLINE,
    EDC_CS_MD_CODE_BG,
    EDC_CS_MD_RULE,
    EDC_CS_MD_QUOTE,
    EDC_CS_MD_LIST,
    EDC_CS_MD_LINK,
    EDC_CS_MD_TABLE_HEAD,
    EDC_CS_PASTE_TEXT,
    EDC_CS_PASTE_SURFACE,
    EDC_CS_MENTION_TEXT,

    EDC_CS_SYNTAX_COMMENT,
    EDC_CS_SYNTAX_KEYWORD,
    EDC_CS_SYNTAX_STRING,
    EDC_CS_SYNTAX_NUMBER,
    EDC_CS_SYNTAX_FUNCTION,
    EDC_CS_SYNTAX_VARIABLE,
    EDC_CS_SYNTAX_TYPE,
    EDC_CS_SYNTAX_OPERATOR,
    EDC_CS_SYNTAX_CONSTANT,
    EDC_CS_SYNTAX_PUNCTUATION,
    EDC_CS_DIFF_ADD_BG,
    EDC_CS_DIFF_DEL_BG,

    EDC_CS_ROLE_COUNT
};

struct edc_colorscheme
{
    uint32_t rgb[EDC_CS_ROLE_COUNT]; /* 0x00RRGGBB */
    bool set[EDC_CS_ROLE_COUNT];
};

void edc_colorscheme_reset(struct edc_colorscheme *cs);

bool edc_colorscheme_parse_file(const char *path, struct edc_colorscheme *out, char *err, size_t err_cap);

bool edc_colorscheme_parse(const char *text, size_t len, struct edc_colorscheme *out);

bool edc_colorscheme_dir(const char *edc_home, char *buf, size_t cap);

typedef void (*edc_cs_name_cb)(const char *name, void *ud);
size_t edc_colorscheme_list(const char *edc_home, edc_cs_name_cb cb, void *ud);

bool edc_colorscheme_path(const char *edc_home, const char *name, char *buf, size_t cap);

bool edc_colorscheme_load(const char *edc_home, const char *name, struct edc_colorscheme *out);

#ifdef __cplusplus
}
#endif

#endif
