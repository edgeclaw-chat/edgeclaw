#ifndef EDC_SYNTAX_LANG_H
#define EDC_SYNTAX_LANG_H

#ifdef __cplusplus
extern "C" {
#endif

const char *edc_syntax_lang_for_path(const char *path);

const char *edc_syntax_normalize_lang(const char *name);

#ifdef __cplusplus
}
#endif

#endif
