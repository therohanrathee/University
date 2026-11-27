#include "lexer.h"
#include "shell.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void token_list_push(TokenList *list, TokenType type, const char *start, size_t len) {
    if (list->count == list->cap) {
        list->cap = (list->cap == 0) ? 16 : list->cap * 2;
        list->items = xrealloc(list->items, list->cap * sizeof(Token));
    }
    char *copy = xmalloc(len + 1);
    if (len > 0) {
        memcpy(copy, start, len);
    }
    copy[len] = '\0';
    list->items[list->count].type = type;
    list->items[list->count].text = copy;
    list->count++;
}

static bool is_op_char(char c) {
    return c == '|' || c == '&' || c == ';' || c == '<' || c == '>';
}

static bool is_delim(char c) {
    return c == '\0' || isspace((unsigned char)c) || is_op_char(c);
}

static void set_err(char **err_msg, const char *msg) {
    if (err_msg && *err_msg == NULL) {
        *err_msg = xstrdup(msg);
    }
}

const char *token_type_name(TokenType type) {
    switch (type) {
    case TOK_WORD:             return "word";
    case TOK_PIPE:             return "|";
    case TOK_AND:              return "&&";
    case TOK_OR:               return "||";
    case TOK_SEMI:             return ";";
    case TOK_BG:               return "&";
    case TOK_REDIR_IN:         return "<";
    case TOK_REDIR_OUT:        return ">";
    case TOK_REDIR_APPEND:     return ">>";
    case TOK_REDIR_ERR:        return "2>";
    case TOK_REDIR_ERR_APPEND: return "2>>";
    case TOK_REDIR_ERR_TO_OUT: return "2>&1";
    case TOK_REDIR_ALL:        return "&>";
    case TOK_EOF:              return "end of input";
    }
    return "unknown";
}

int lexer_tokenize(const char *input, TokenList *out, char **err_msg) {
    out->items = NULL;
    out->count = 0;
    out->cap = 0;
    if (err_msg) {
        *err_msg = NULL;
    }

    if (!input) {
        token_list_push(out, TOK_EOF, "", 0);
        return 0;
    }

    size_t i = 0;
    while (input[i] != '\0') {
        while (input[i] != '\0' && isspace((unsigned char)input[i])) {
            i++;
        }
        if (input[i] == '\0') {
            break;
        }

        /* Comments starting at token boundary ignore the rest of the line. */
        if (input[i] == '#') {
            break;
        }

        /* Check fd=2 redirections starting at token boundary. */
        if (input[i] == '2' && input[i + 1] == '>') {
            if (input[i + 2] == '&' && input[i + 3] == '1' && is_delim(input[i + 4])) {
                token_list_push(out, TOK_REDIR_ERR_TO_OUT, input + i, 4);
                i += 4;
                continue;
            }
            if (input[i + 2] == '>') {
                token_list_push(out, TOK_REDIR_ERR_APPEND, input + i, 3);
                i += 3;
                continue;
            }
            token_list_push(out, TOK_REDIR_ERR, input + i, 2);
            i += 2;
            continue;
        }

        if (input[i] == '|') {
            if (input[i + 1] == '|') {
                token_list_push(out, TOK_OR, input + i, 2);
                i += 2;
            } else {
                token_list_push(out, TOK_PIPE, input + i, 1);
                i += 1;
            }
            continue;
        }

        if (input[i] == '&') {
            if (input[i + 1] == '&') {
                token_list_push(out, TOK_AND, input + i, 2);
                i += 2;
            } else if (input[i + 1] == '>') {
                token_list_push(out, TOK_REDIR_ALL, input + i, 2);
                i += 2;
            } else {
                token_list_push(out, TOK_BG, input + i, 1);
                i += 1;
            }
            continue;
        }

        if (input[i] == ';') {
            token_list_push(out, TOK_SEMI, input + i, 1);
            i += 1;
            continue;
        }

        if (input[i] == '<') {
            token_list_push(out, TOK_REDIR_IN, input + i, 1);
            i += 1;
            continue;
        }

        if (input[i] == '>') {
            if (input[i + 1] == '>') {
                token_list_push(out, TOK_REDIR_APPEND, input + i, 2);
                i += 2;
            } else {
                token_list_push(out, TOK_REDIR_OUT, input + i, 1);
                i += 1;
            }
            continue;
        }

        /* Collect a word token, keeping quotes intact for quote-aware expansion. */
        size_t start = i;
        while (input[i] != '\0') {
            char c = input[i];
            if (isspace((unsigned char)c) || is_op_char(c)) {
                break;
            }
            if (c == '\\') {
                if (input[i + 1] == '\0') {
                    set_err(err_msg, "syntax error: trailing backslash");
                    lexer_free(out);
                    return -1;
                }
                i += 2;
                continue;
            }
            if (c == '\'') {
                i++;
                while (input[i] != '\0' && input[i] != '\'') {
                    i++;
                }
                if (input[i] != '\'') {
                    set_err(err_msg, "syntax error: unclosed single quote (')");
                    lexer_free(out);
                    return -1;
                }
                i++;
                continue;
            }
            if (c == '"') {
                i++;
                while (input[i] != '\0' && input[i] != '"') {
                    if (input[i] == '\\' && input[i + 1] != '\0') {
                        i += 2;
                    } else {
                        i++;
                    }
                }
                if (input[i] != '"') {
                    set_err(err_msg, "syntax error: unclosed double quote (\")");
                    lexer_free(out);
                    return -1;
                }
                i++;
                continue;
            }
            i++;
        }

        token_list_push(out, TOK_WORD, input + start, i - start);
    }

    token_list_push(out, TOK_EOF, "", 0);
    return 0;
}

void lexer_free(TokenList *list) {
    if (!list) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].text);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}
