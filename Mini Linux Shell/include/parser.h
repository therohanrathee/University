#ifndef PARSER_H
#define PARSER_H

#include "lexer.h"
#include "shell.h"
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *infile;       /* < file */
    char *outfile;      /* > file or >> file */
    bool out_append;
    char *errfile;      /* 2> file or 2>> file */
    bool err_append;
    bool err_to_out;    /* 2>&1 */
    bool both_out_err;  /* &> file */
} Redirection;

typedef struct {
    char **argv;        /* NULL-terminated argument vector */
    size_t argc;
    Redirection redir;
} Command;

typedef struct {
    Command *cmds;      /* Array of commands connected by pipes */
    size_t count;
    bool background;    /* Trailing & */
    char *raw_text;     /* Reconstructed display string for job table */
} Pipeline;

typedef enum {
    CHAIN_NONE = 0,
    CHAIN_SEMI,         /* ; */
    CHAIN_AND,          /* && */
    CHAIN_OR            /* || */
} ChainOp;

typedef struct {
    Pipeline *pipelines;
    ChainOp *next_op;   /* Chain operator following pipeline[i] */
    size_t count;
} CommandList;

/* Parses a TokenList into a sequence of pipelines and performs quote/variable expansion. */
int parser_parse(const TokenList *tokens, const ShellState *sh, CommandList *out, char **err_msg);

/* Frees all resources inside CommandList. */
void parser_free(CommandList *list);

/* Expands quotes ('...', "..."), escapes (\), tilde (~), and $VAR/$?/$$ inside a raw word. */
char *expand_word(const char *raw, const ShellState *sh);

#endif /* PARSER_H */
