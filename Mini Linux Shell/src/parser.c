#include "parser.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->cap = 32;
    sb->len = 0;
    sb->data = xmalloc(sb->cap);
    sb->data[0] = '\0';
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 > sb->cap) {
        while (sb->len + extra + 1 > sb->cap) {
            sb->cap *= 2;
        }
        sb->data = xrealloc(sb->data, sb->cap);
    }
}

static void sb_append_char(StrBuf *sb, char c) {
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_append_n(StrBuf *sb, const char *s, size_t n) {
    if (!s || n == 0) {
        return;
    }
    sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_append_str(StrBuf *sb, const char *s) {
    if (s) {
        sb_append_n(sb, s, strlen(s));
    }
}

static void expand_dollar(const char *raw, size_t *idx, StrBuf *sb, const ShellState *sh) {
    size_t i = *idx + 1; /* Skip '$' */

    if (raw[i] == '?') {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", sh ? sh->last_status : 0);
        sb_append_str(sb, buf);
        *idx = i + 1;
        return;
    }

    if (raw[i] == '$') {
        char buf[32];
        snprintf(buf, sizeof(buf), "%ld", (long)getpid());
        sb_append_str(sb, buf);
        *idx = i + 1;
        return;
    }

    if (raw[i] == '{') {
        i++;
        size_t name_start = i;
        while (raw[i] != '\0' && raw[i] != '}') {
            i++;
        }
        if (raw[i] == '}' && i > name_start) {
            size_t len = i - name_start;
            char *name = xmalloc(len + 1);
            memcpy(name, raw + name_start, len);
            name[len] = '\0';
            if (strcmp(name, "?") == 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%d", sh ? sh->last_status : 0);
                sb_append_str(sb, buf);
            } else if (strcmp(name, "$") == 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), "%ld", (long)getpid());
                sb_append_str(sb, buf);
            } else {
                const char *val = getenv(name);
                if (val) {
                    sb_append_str(sb, val);
                }
            }
            free(name);
            *idx = i + 1;
            return;
        }
        /* Malformed ${...}: emit literal '$' and advance past it. */
        sb_append_char(sb, '$');
        *idx = *idx + 1;
        return;
    }

    if (isalpha((unsigned char)raw[i]) || raw[i] == '_') {
        size_t name_start = i;
        while (isalnum((unsigned char)raw[i]) || raw[i] == '_') {
            i++;
        }
        size_t len = i - name_start;
        char *name = xmalloc(len + 1);
        memcpy(name, raw + name_start, len);
        name[len] = '\0';
        const char *val = getenv(name);
        if (val) {
            sb_append_str(sb, val);
        }
        free(name);
        *idx = i;
        return;
    }

    sb_append_char(sb, '$');
    *idx = *idx + 1;
}

char *expand_word(const char *raw, const ShellState *sh) {
    StrBuf sb;
    sb_init(&sb);
    if (!raw) {
        return sb.data;
    }

    size_t i = 0;

    /* Tilde expansion applies only when '~' is unquoted at the start of a word. */
    if (raw[0] == '~' && (raw[1] == '\0' || raw[1] == '/')) {
        const char *home = getenv("HOME");
        if (home) {
            sb_append_str(&sb, home);
            i = 1;
        }
    }

    while (raw[i] != '\0') {
        char c = raw[i];
        if (c == '\'') {
            i++;
            while (raw[i] != '\0' && raw[i] != '\'') {
                sb_append_char(&sb, raw[i++]);
            }
            if (raw[i] == '\'') {
                i++;
            }
        } else if (c == '"') {
            i++;
            while (raw[i] != '\0' && raw[i] != '"') {
                if (raw[i] == '\\' &&
                    (raw[i + 1] == '"' || raw[i + 1] == '\\' || raw[i + 1] == '$' || raw[i + 1] == '`')) {
                    sb_append_char(&sb, raw[i + 1]);
                    i += 2;
                } else if (raw[i] == '$') {
                    expand_dollar(raw, &i, &sb, sh);
                } else {
                    sb_append_char(&sb, raw[i++]);
                }
            }
            if (raw[i] == '"') {
                i++;
            }
        } else if (c == '\\' && raw[i + 1] != '\0') {
            sb_append_char(&sb, raw[i + 1]);
            i += 2;
        } else if (c == '$') {
            expand_dollar(raw, &i, &sb, sh);
        } else {
            sb_append_char(&sb, raw[i++]);
        }
    }

    return sb.data;
}

static void set_parse_err(char **err_msg, const char *fmt, const char *arg) {
    if (!err_msg || *err_msg != NULL) {
        return;
    }
    char buf[256];
    if (arg) {
        snprintf(buf, sizeof(buf), fmt, arg);
    } else {
        snprintf(buf, sizeof(buf), "%s", fmt);
    }
    *err_msg = xstrdup(buf);
}

static bool is_redirection_tok(TokenType t) {
    return t == TOK_REDIR_IN || t == TOK_REDIR_OUT || t == TOK_REDIR_APPEND ||
           t == TOK_REDIR_ERR || t == TOK_REDIR_ERR_APPEND ||
           t == TOK_REDIR_ERR_TO_OUT || t == TOK_REDIR_ALL;
}

static bool is_chain_tok(TokenType t) {
    return t == TOK_SEMI || t == TOK_AND || t == TOK_OR || t == TOK_BG;
}

static int parse_command(const TokenList *tokens, size_t *pos, const ShellState *sh,
                         Command *cmd, StrBuf *raw_pipeline, char **err_msg) {
    (void)sh;
    memset(cmd, 0, sizeof(*cmd));
    size_t argv_cap = 8;
    cmd->argv = xcalloc(argv_cap, sizeof(char *));
    cmd->argc = 0;

    while (*pos < tokens->count) {
        Token *tok = &tokens->items[*pos];
        if (tok->type == TOK_EOF || tok->type == TOK_PIPE || is_chain_tok(tok->type)) {
            break;
        }

        if (raw_pipeline->len > 0) {
            sb_append_char(raw_pipeline, ' ');
        }
        sb_append_str(raw_pipeline, tok->text);

        if (tok->type == TOK_WORD) {
            if (cmd->argc + 1 >= argv_cap) {
                argv_cap *= 2;
                cmd->argv = xrealloc(cmd->argv, argv_cap * sizeof(char *));
            }
            /* Defer quote/variable expansion until execution time so prior commands (export, $?) take effect. */
            cmd->argv[cmd->argc++] = xstrdup(tok->text);
            cmd->argv[cmd->argc] = NULL;
            (*pos)++;
            continue;
        }

        if (tok->type == TOK_REDIR_ERR_TO_OUT) {
            cmd->redir.err_to_out = true;
            (*pos)++;
            continue;
        }

        if (is_redirection_tok(tok->type)) {
            TokenType rtype = tok->type;
            (*pos)++;
            Token *target = (*pos < tokens->count) ? &tokens->items[*pos] : NULL;
            if (!target || target->type != TOK_WORD) {
                set_parse_err(err_msg, "syntax error: expected filename after '%s'",
                              token_type_name(rtype));
                return -1;
            }
            sb_append_char(raw_pipeline, ' ');
            sb_append_str(raw_pipeline, target->text);

            char *path = xstrdup(target->text);
            switch (rtype) {
            case TOK_REDIR_IN:
                free(cmd->redir.infile);
                cmd->redir.infile = path;
                break;
            case TOK_REDIR_OUT:
                free(cmd->redir.outfile);
                cmd->redir.outfile = path;
                cmd->redir.out_append = false;
                cmd->redir.both_out_err = false;
                break;
            case TOK_REDIR_APPEND:
                free(cmd->redir.outfile);
                cmd->redir.outfile = path;
                cmd->redir.out_append = true;
                cmd->redir.both_out_err = false;
                break;
            case TOK_REDIR_ERR:
                free(cmd->redir.errfile);
                cmd->redir.errfile = path;
                cmd->redir.err_append = false;
                break;
            case TOK_REDIR_ERR_APPEND:
                free(cmd->redir.errfile);
                cmd->redir.errfile = path;
                cmd->redir.err_append = true;
                break;
            case TOK_REDIR_ALL:
                free(cmd->redir.outfile);
                cmd->redir.outfile = path;
                cmd->redir.out_append = false;
                cmd->redir.both_out_err = true;
                break;
            default:
                free(path);
                break;
            }
            (*pos)++;
            continue;
        }
    }

    if (cmd->argc == 0) {
        Token *cur = (*pos < tokens->count) ? &tokens->items[*pos] : NULL;
        set_parse_err(err_msg, "syntax error near unexpected token '%s'",
                      cur ? token_type_name(cur->type) : "newline");
        return -1;
    }

    return 0;
}

static void free_command(Command *cmd) {
    if (!cmd) {
        return;
    }
    for (size_t i = 0; i < cmd->argc; i++) {
        free(cmd->argv[i]);
    }
    free(cmd->argv);
    free(cmd->redir.infile);
    free(cmd->redir.outfile);
    free(cmd->redir.errfile);
}

static void free_pipeline(Pipeline *pl) {
    if (!pl) {
        return;
    }
    for (size_t i = 0; i < pl->count; i++) {
        free_command(&pl->cmds[i]);
    }
    free(pl->cmds);
    free(pl->raw_text);
}

int parser_parse(const TokenList *tokens, const ShellState *sh, CommandList *out, char **err_msg) {
    (void)sh;
    memset(out, 0, sizeof(*out));
    if (err_msg) {
        *err_msg = NULL;
    }
    if (!tokens || tokens->count == 0 || tokens->items[0].type == TOK_EOF) {
        return 0;
    }

    size_t pos = 0;
    size_t list_cap = 4;
    out->pipelines = xcalloc(list_cap, sizeof(Pipeline));
    out->next_op = xcalloc(list_cap, sizeof(ChainOp));

    while (pos < tokens->count && tokens->items[pos].type != TOK_EOF) {
        if (out->count == list_cap) {
            list_cap *= 2;
            out->pipelines = xrealloc(out->pipelines, list_cap * sizeof(Pipeline));
            out->next_op = xrealloc(out->next_op, list_cap * sizeof(ChainOp));
        }

        Pipeline *pl = &out->pipelines[out->count];
        memset(pl, 0, sizeof(*pl));
        size_t cmd_cap = 4;
        pl->cmds = xcalloc(cmd_cap, sizeof(Command));

        StrBuf raw_pl;
        sb_init(&raw_pl);

        for (;;) {
            if (pl->count == cmd_cap) {
                cmd_cap *= 2;
                pl->cmds = xrealloc(pl->cmds, cmd_cap * sizeof(Command));
            }
            if (pl->count > 0) {
                sb_append_str(&raw_pl, " | ");
            }
            Command cmd;
            if (parse_command(tokens, &pos, sh, &cmd, &raw_pl, err_msg) != 0) {
                free_command(&cmd);
                free(raw_pl.data);
                free_pipeline(pl);
                parser_free(out);
                return -1;
            }
            pl->cmds[pl->count++] = cmd;

            if (tokens->items[pos].type == TOK_PIPE) {
                pos++;
                if (tokens->items[pos].type == TOK_EOF) {
                    set_parse_err(err_msg, "syntax error: unexpected end of command after '|'", NULL);
                    free(raw_pl.data);
                    free_pipeline(pl);
                    parser_free(out);
                    return -1;
                }
                continue;
            }
            break;
        }

        ChainOp op = CHAIN_NONE;
        TokenType t = tokens->items[pos].type;
        if (t == TOK_BG) {
            pl->background = true;
            sb_append_str(&raw_pl, " &");
            pos++;
            if (tokens->items[pos].type != TOK_EOF) {
                op = CHAIN_SEMI;
            }
        } else if (t == TOK_SEMI) {
            pos++;
            if (tokens->items[pos].type != TOK_EOF) {
                op = CHAIN_SEMI;
            }
        } else if (t == TOK_AND) {
            pos++;
            if (tokens->items[pos].type == TOK_EOF) {
                set_parse_err(err_msg, "syntax error: unexpected end of command after '&&'", NULL);
                free(raw_pl.data);
                free_pipeline(pl);
                parser_free(out);
                return -1;
            }
            op = CHAIN_AND;
        } else if (t == TOK_OR) {
            pos++;
            if (tokens->items[pos].type == TOK_EOF) {
                set_parse_err(err_msg, "syntax error: unexpected end of command after '||'", NULL);
                free(raw_pl.data);
                free_pipeline(pl);
                parser_free(out);
                return -1;
            }
            op = CHAIN_OR;
        }

        pl->raw_text = raw_pl.data;
        out->next_op[out->count] = op;
        out->count++;
    }

    return 0;
}

void parser_free(CommandList *list) {
    if (!list) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        free_pipeline(&list->pipelines[i]);
    }
    free(list->pipelines);
    free(list->next_op);
    list->pipelines = NULL;
    list->next_op = NULL;
    list->count = 0;
}
