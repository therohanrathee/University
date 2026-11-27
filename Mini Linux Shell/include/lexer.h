#ifndef LEXER_H
#define LEXER_H

#include <stddef.h>

typedef enum {
    TOK_WORD = 0,
    TOK_PIPE,              /* | */
    TOK_AND,               /* && */
    TOK_OR,                /* || */
    TOK_SEMI,              /* ; */
    TOK_BG,                /* & */
    TOK_REDIR_IN,          /* < */
    TOK_REDIR_OUT,         /* > */
    TOK_REDIR_APPEND,      /* >> */
    TOK_REDIR_ERR,         /* 2> */
    TOK_REDIR_ERR_APPEND,  /* 2>> */
    TOK_REDIR_ERR_TO_OUT,  /* 2>&1 */
    TOK_REDIR_ALL,         /* &> */
    TOK_EOF
} TokenType;

typedef struct {
    TokenType type;
    char *text;            /* Raw token slice (quotes preserved for word expansion) */
} Token;

typedef struct {
    Token *items;
    size_t count;
    size_t cap;
} TokenList;

/* Tokenizes a command line into words and shell operators. Returns 0 on success, -1 on syntax error. */
int lexer_tokenize(const char *input, TokenList *out, char **err_msg);

/* Releases all memory owned by a TokenList. */
void lexer_free(TokenList *list);

/* Returns human-readable name for debugging/errors. */
const char *token_type_name(TokenType type);

#endif /* LEXER_H */
