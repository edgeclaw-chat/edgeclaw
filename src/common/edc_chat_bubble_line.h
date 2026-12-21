#ifndef EDC_CHAT_BUBBLE_LINE_H
#define EDC_CHAT_BUBBLE_LINE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C"
{
#endif

char *edc_chat_bubble_encode(const char *kind, int render_pref, const char *task_id,
                             const char *header, const char *content, const char *highlight_lang);

bool edc_chat_bubble_decode_line(const char *line, char **kind, int *render_pref,
                                 char **task_id, char **header, char **content,
                                 char **highlight_lang);

#ifdef __cplusplus
}
#endif

#endif
