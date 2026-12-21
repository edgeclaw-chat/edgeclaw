#ifndef __EDC_AST_H__
#define __EDC_AST_H__
#include "edc_msg_part.h"
#include "sds.h"
#include <stdbool.h>

struct edc_msg_payload
{
    sds text;
    struct edc_msg_part *parts;
    int nparts;
};

void edc_msg_payload_add_part(struct edc_msg_payload *payload, enum edc_msg_role role, bool synthetic,
                             const char *content);

struct edc_ast_redir
{
    int fd;
    bool append;    /* >> / 2>> */
    sds target;
    struct edc_ast_redir *next;
};

struct edc_ast_stage
{
    struct edc_msg_payload msg;
    bool has_var_refs;
    sds *deps;      /* -d */
    int ndep;
    sds group;      /* -g / --group */
    struct edc_ast_redir *redirs;
    struct edc_ast_stage *next;
};

struct edc_ast_pipeline
{
    struct edc_ast_stage *stages;
    enum edc_ast_chain
    {
        EDC_CHAIN_SEMI = 0,
        EDC_CHAIN_AND,
        EDC_CHAIN_OR,
    } chain;
    struct edc_ast_pipeline *next;
};

struct edc_ast_cmd
{
    sds name;
    sds *argv;
    bool *argv_quoted;
    int argc;
};

enum edc_ast_kind
{
    EDC_AST_SHELL = 0,
    EDC_AST_MESSAGE,
    EDC_AST_COMMAND,
};

typedef struct edc_ast
{
    enum edc_ast_kind kind;
    struct edc_msg_payload message;
    bool new_group;  /* `+` */
    bool background;
    struct edc_ast_pipeline *pipelines;
    struct edc_ast_cmd *cmd;
} edc_ast;

void edc_ast_free(edc_ast *a);

#endif
