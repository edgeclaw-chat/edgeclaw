#ifndef __EDC_PARSE_H__
#define __EDC_PARSE_H__
#include "edc_ast.h"
#include "edc_lex.h"

bool edc_parse(const edc_lex_out *toks, edc_ast *out, sds *err);

#define EDC_QUOTED_DESC_HINT                                                                                           \
    "a task description with options must be quoted: write `\"<desc>\" --bg`, or drop the options"

#define EDC_AFTER_DESC_HINT                                                                                            \
    "`%s` cannot follow the closing quote: only options may go there (`-d <task>`, `-g <group>`, `> file`, "           \
    "`2> file`, or `&` at the end). To keep it in the description, put it inside the quotes: `\"<desc>\"`."

#endif
