#include "lineedit.h"
#include "builtins.h"
#include "executor.h"
#include "jobs.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define LINE_BUF_INIT 256

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    size_t cursor;
    int hist_pos;       /* sh->history_count when editing fresh line */
    char *saved_draft;  /* Preserves in-progress line when browsing history */
    int prev_cursor_row;
} EditorState;

static int get_terminal_cols(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return (int)ws.ws_col;
    }
    return 80;
}

static bool enable_raw_mode(int fd, struct termios *orig) {
    if (tcgetattr(fd, orig) < 0) {
        return false;
    }
    struct termios raw = *orig;
    raw.c_iflag &= ~(unsigned long)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_lflag &= ~(unsigned long)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    return tcsetattr(fd, TCSAFLUSH, &raw) == 0;
}

static void disable_raw_mode(int fd, const struct termios *orig) {
    tcsetattr(fd, TCSAFLUSH, orig);
}

static void ed_ensure(EditorState *ed, size_t needed) {
    if (needed + 1 <= ed->cap) {
        return;
    }
    while (needed + 1 > ed->cap) {
        ed->cap *= 2;
    }
    ed->buf = xrealloc(ed->buf, ed->cap);
}

static void ed_insert_char(EditorState *ed, char c) {
    ed_ensure(ed, ed->len + 1);
    memmove(ed->buf + ed->cursor + 1, ed->buf + ed->cursor, ed->len - ed->cursor + 1);
    ed->buf[ed->cursor] = c;
    ed->cursor++;
    ed->len++;
}

static void ed_replace_range(EditorState *ed, size_t start, size_t end, const char *repl) {
    size_t rlen = strlen(repl);
    size_t old_span = end - start;
    size_t new_len = ed->len - old_span + rlen;
    ed_ensure(ed, new_len);
    memmove(ed->buf + start + rlen, ed->buf + end, ed->len - end + 1);
    memcpy(ed->buf + start, repl, rlen);
    ed->len = new_len;
    ed->cursor = start + rlen;
}

static void ed_set_line(EditorState *ed, const char *text) {
    size_t n = strlen(text);
    ed_ensure(ed, n);
    memcpy(ed->buf, text, n + 1);
    ed->len = n;
    ed->cursor = n;
}

/* ---------------- Ghost Autosuggestion ---------------- */

static const char *find_autosuggestion(const ShellState *sh, const EditorState *ed) {
    if (ed->len == 0 || ed->cursor != ed->len) {
        return NULL;
    }
    for (int i = sh->history_count - 1; i >= 0; i--) {
        const char *h = sh->history[i];
        if (strncmp(h, ed->buf, ed->len) == 0 && strlen(h) > ed->len) {
            return h + ed->len;
        }
    }
    return NULL;
}

/* ---------------- Live Syntax Highlighting ---------------- */

static bool is_valid_command_token(const char *tok, size_t tlen) {
    if (tlen == 0 || tlen >= 512) {
        return false;
    }
    char word[512];
    memcpy(word, tok, tlen);
    word[tlen] = '\0';

    if (command_exists_in_path(word)) {
        return true;
    }
    /* Highlight directory paths in blue/green style via dir check below. */
    struct stat st;
    if (stat(word, &st) == 0 && S_ISDIR(st.st_mode)) {
        return true;
    }
    return false;
}

static void emit_str(const char *s, size_t n) {
    if (n > 0) {
        fwrite(s, 1, n, stdout);
    }
}

static void write_highlighted_line(const char *buf, size_t len) {
    size_t i = 0;
    bool expect_cmd = true;

    while (i < len) {
        if (isspace((unsigned char)buf[i])) {
            size_t start = i;
            while (i < len && isspace((unsigned char)buf[i])) {
                i++;
            }
            emit_str(buf + start, i - start);
            continue;
        }

        if (buf[i] == '#') {
            fputs("\x1b[90m", stdout);
            emit_str(buf + i, len - i);
            fputs("\x1b[0m", stdout);
            break;
        }

        /* Operators */
        if (buf[i] == '|' || buf[i] == '&' || buf[i] == ';' || buf[i] == '<' || buf[i] == '>' ||
            (buf[i] == '2' && i + 1 < len && buf[i + 1] == '>')) {
            size_t start = i;
            if (buf[i] == '2' && i + 1 < len && buf[i + 1] == '>') {
                if (i + 3 < len && buf[i + 2] == '&' && buf[i + 3] == '1') {
                    i += 4;
                } else if (i + 2 < len && buf[i + 2] == '>') {
                    i += 3;
                } else {
                    i += 2;
                }
                expect_cmd = false;
            } else if ((buf[i] == '|' || buf[i] == '&' || buf[i] == '>') &&
                       i + 1 < len && buf[i + 1] == buf[i]) {
                i += 2;
                expect_cmd = (buf[start] != '>');
            } else if (buf[i] == '&' && i + 1 < len && buf[i + 1] == '>') {
                i += 2;
                expect_cmd = false;
            } else {
                char op = buf[i++];
                expect_cmd = (op == '|' || op == '&' || op == ';');
            }
            fputs("\x1b[1;36m", stdout);
            emit_str(buf + start, i - start);
            fputs("\x1b[0m", stdout);
            continue;
        }

        /* Word token */
        size_t start = i;
        bool has_quotes = false;
        while (i < len && !isspace((unsigned char)buf[i]) &&
               buf[i] != '|' && buf[i] != '&' && buf[i] != ';' &&
               buf[i] != '<' && buf[i] != '>') {
            if (buf[i] == '\'' || buf[i] == '"') {
                has_quotes = true;
                char q = buf[i++];
                while (i < len && buf[i] != q) {
                    if (q == '"' && buf[i] == '\\' && i + 1 < len) {
                        i += 2;
                    } else {
                        i++;
                    }
                }
                if (i < len && buf[i] == q) {
                    i++;
                }
            } else if (buf[i] == '\\' && i + 1 < len) {
                i += 2;
            } else {
                i++;
            }
        }

        size_t tlen = i - start;
        if (expect_cmd) {
            char word[512];
            if (tlen < sizeof(word)) {
                memcpy(word, buf + start, tlen);
                word[tlen] = '\0';
            } else {
                word[0] = '\0';
            }
            if (is_builtin(word)) {
                fputs("\x1b[1;36m", stdout);
            } else if (is_valid_command_token(buf + start, tlen)) {
                fputs("\x1b[1;32m", stdout);
            } else {
                fputs("\x1b[1;31m", stdout);
            }
            emit_str(buf + start, tlen);
            fputs("\x1b[0m", stdout);
            expect_cmd = false;
        } else if (has_quotes) {
            fputs("\x1b[33m", stdout);
            emit_str(buf + start, tlen);
            fputs("\x1b[0m", stdout);
        } else if (buf[start] == '$') {
            fputs("\x1b[35m", stdout);
            emit_str(buf + start, tlen);
            fputs("\x1b[0m", stdout);
        } else if (buf[start] == '-') {
            fputs("\x1b[36m", stdout);
            emit_str(buf + start, tlen);
            fputs("\x1b[0m", stdout);
        } else {
            emit_str(buf + start, tlen);
        }
    }
}

/* ---------------- Rendering & Refresh ---------------- */

static void refresh_line(const ShellState *sh, EditorState *ed,
                         const char *prompt, size_t prompt_vlen) {
    int cols = get_terminal_cols();
    if (cols < 10) {
        cols = 80;
    }

    /* Move cursor back to line start row if the previous input wrapped. */
    if (ed->prev_cursor_row > 0) {
        printf("\x1b[%dA", ed->prev_cursor_row);
    }
    fputs("\r\x1b[J", stdout);
    fputs(prompt, stdout);
    write_highlighted_line(ed->buf, ed->len);

    const char *ghost = find_autosuggestion(sh, ed);
    size_t ghost_len = 0;
    if (ghost) {
        size_t total_no_ghost = prompt_vlen + ed->len;
        /* Keep ghost suggestion on the remaining terminal width to prevent wrap glitches. */
        if ((int)total_no_ghost < cols - 1) {
            size_t avail = (size_t)(cols - 1) - total_no_ghost;
            ghost_len = strlen(ghost);
            if (ghost_len > avail) {
                ghost_len = avail;
            }
            if (ghost_len > 0) {
                fputs("\x1b[90m", stdout);
                emit_str(ghost, ghost_len);
                fputs("\x1b[0m", stdout);
            }
        }
    }

    size_t end_pos = prompt_vlen + ed->len + ghost_len;
    size_t cursor_pos = prompt_vlen + ed->cursor;

    int end_row = (int)(end_pos / (size_t)cols);
    int target_row = (int)(cursor_pos / (size_t)cols);
    int target_col = (int)(cursor_pos % (size_t)cols);

    if (end_row > target_row) {
        printf("\x1b[%dA", end_row - target_row);
    }
    putchar('\r');
    if (target_col > 0) {
        printf("\x1b[%dC", target_col);
    }
    ed->prev_cursor_row = target_row;
    fflush(stdout);
}

/* ---------------- Tab Autocompletion ---------------- */

static int cmp_match(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static char **collect_file_matches(const char *prefix, size_t *out_count) {
    *out_count = 0;
    const char *slash = strrchr(prefix, '/');
    char dir_path[1024];
    char dir_prefix[1024];
    const char *base = prefix;

    if (slash) {
        size_t dlen = (size_t)(slash - prefix) + 1;
        if (dlen >= sizeof(dir_prefix)) {
            return NULL;
        }
        memcpy(dir_prefix, prefix, dlen);
        dir_prefix[dlen] = '\0';

        if (dir_prefix[0] == '~' && (dir_prefix[1] == '/' || dir_prefix[1] == '\0')) {
            const char *home = getenv("HOME");
            snprintf(dir_path, sizeof(dir_path), "%s%s", home ? home : "", dir_prefix + 1);
        } else {
            snprintf(dir_path, sizeof(dir_path), "%s", dir_prefix);
        }
        base = slash + 1;
    } else {
        dir_prefix[0] = '\0';
        snprintf(dir_path, sizeof(dir_path), ".");
    }

    DIR *dp = opendir(dir_path);
    if (!dp) {
        return NULL;
    }

    size_t blen = strlen(base);
    size_t cap = 32;
    char **res = xmalloc(cap * sizeof(char *));

    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (base[0] != '.' && ent->d_name[0] == '.') {
            continue;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            if (blen == 0) {
                continue;
            }
        }
        if (strncmp(ent->d_name, base, blen) != 0) {
            continue;
        }

        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        bool is_dir = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));

        size_t item_len = strlen(dir_prefix) + strlen(ent->d_name) + (is_dir ? 2 : 1);
        char *item = xmalloc(item_len);
        snprintf(item, item_len, "%s%s%s", dir_prefix, ent->d_name, is_dir ? "/" : "");

        if (*out_count == cap) {
            cap *= 2;
            res = xrealloc(res, cap * sizeof(char *));
        }
        res[(*out_count)++] = item;
    }
    closedir(dp);

    if (*out_count > 1) {
        qsort(res, *out_count, sizeof(char *), cmp_match);
    }
    return res;
}

static size_t common_prefix_len(char **items, size_t count) {
    if (count == 0) {
        return 0;
    }
    size_t plen = strlen(items[0]);
    for (size_t i = 1; i < count; i++) {
        size_t j = 0;
        while (j < plen && items[i][j] == items[0][j]) {
            j++;
        }
        plen = j;
    }
    return plen;
}

static void handle_tab(const ShellState *sh, EditorState *ed,
                       const char *prompt, size_t prompt_vlen) {
    /* Identify start of word at cursor. */
    size_t wstart = ed->cursor;
    while (wstart > 0 && !isspace((unsigned char)ed->buf[wstart - 1]) &&
           ed->buf[wstart - 1] != '|' && ed->buf[wstart - 1] != '&' &&
           ed->buf[wstart - 1] != ';' && ed->buf[wstart - 1] != '<' &&
           ed->buf[wstart - 1] != '>') {
        wstart--;
    }

    size_t wlen = ed->cursor - wstart;
    char *word = xmalloc(wlen + 1);
    memcpy(word, ed->buf + wstart, wlen);
    word[wlen] = '\0';

    /* Check if this token is in command position (start of command/after | ; && ||). */
    bool is_cmd_pos = true;
    size_t p = wstart;
    while (p > 0 && isspace((unsigned char)ed->buf[p - 1])) {
        p--;
    }
    if (p > 0) {
        char prev = ed->buf[p - 1];
        is_cmd_pos = (prev == '|' || prev == '&' || prev == ';');
    }

    size_t mcount = 0;
    char **matches = NULL;
    if (is_cmd_pos && strchr(word, '/') == NULL && word[0] != '~') {
        matches = collect_path_matches(word, &mcount);
        /* Also include matching local directories for auto-cd. */
        size_t fcount = 0;
        char **fmatches = collect_file_matches(word, &fcount);
        if (fmatches) {
            for (size_t i = 0; i < fcount; i++) {
                size_t fl = strlen(fmatches[i]);
                if (fl > 0 && fmatches[i][fl - 1] == '/') {
                    matches = xrealloc(matches, (mcount + 1) * sizeof(char *));
                    matches[mcount++] = fmatches[i];
                } else {
                    free(fmatches[i]);
                }
            }
            free(fmatches);
        }
    } else {
        matches = collect_file_matches(word, &mcount);
    }

    if (mcount == 1) {
        size_t mlen = strlen(matches[0]);
        bool is_dir = (mlen > 0 && matches[0][mlen - 1] == '/');
        char *repl = xmalloc(mlen + 2);
        snprintf(repl, mlen + 2, "%s%s", matches[0], is_dir ? "" : " ");
        ed_replace_range(ed, wstart, ed->cursor, repl);
        free(repl);
    } else if (mcount > 1) {
        size_t lcp = common_prefix_len(matches, mcount);
        if (lcp > wlen) {
            char *prefix = xmalloc(lcp + 1);
            memcpy(prefix, matches[0], lcp);
            prefix[lcp] = '\0';
            ed_replace_range(ed, wstart, ed->cursor, prefix);
            free(prefix);
        } else {
            fputs("\r\n", stdout);
            size_t shown = (mcount > 48) ? 48 : mcount;
            int cols = get_terminal_cols();
            int col_w = 20;
            int per_row = cols / col_w;
            if (per_row < 1) {
                per_row = 1;
            }
            for (size_t i = 0; i < shown; i++) {
                printf("%-20s", matches[i]);
                if ((int)(i + 1) % per_row == 0 || i + 1 == shown) {
                    fputs("\r\n", stdout);
                }
            }
            if (mcount > shown) {
                printf("... and %zu more matches\r\n", mcount - shown);
            }
            ed->prev_cursor_row = 0;
        }
    }

    for (size_t i = 0; i < mcount; i++) {
        free(matches[i]);
    }
    free(matches);
    free(word);
    refresh_line(sh, ed, prompt, prompt_vlen);
}

/* ---------------- Main Interactive Line Reader ---------------- */

char *lineedit_read(ShellState *sh, const char *prompt, size_t prompt_visible_len) {
    if (!sh->interactive) {
        if (prompt && prompt[0] != '\0') {
            fputs(prompt, stdout);
            fflush(stdout);
        }
        char *line = NULL;
        size_t cap = 0;
        ssize_t nread = getline(&line, &cap, stdin);
        if (nread < 0) {
            free(line);
            return NULL;
        }
        if (nread > 0 && line[nread - 1] == '\n') {
            line[nread - 1] = '\0';
        }
        return line;
    }

    struct termios orig;
    if (!enable_raw_mode(STDIN_FILENO, &orig)) {
        /* Fallback if terminal cannot enter raw mode. */
        fputs(prompt, stdout);
        fflush(stdout);
        char *line = NULL;
        size_t cap = 0;
        ssize_t nread = getline(&line, &cap, stdin);
        if (nread < 0) {
            free(line);
            return NULL;
        }
        if (nread > 0 && line[nread - 1] == '\n') {
            line[nread - 1] = '\0';
        }
        return line;
    }

    EditorState ed;
    ed.cap = LINE_BUF_INIT;
    ed.buf = xmalloc(ed.cap);
    ed.buf[0] = '\0';
    ed.len = 0;
    ed.cursor = 0;
    ed.hist_pos = sh->history_count;
    ed.saved_draft = NULL;
    ed.prev_cursor_row = 0;

    char cur_prompt[1400];
    snprintf(cur_prompt, sizeof(cur_prompt), "%s", prompt);
    size_t cur_vlen = prompt_visible_len;

    refresh_line(sh, &ed, cur_prompt, cur_vlen);

    char *result = NULL;
    for (;;) {
        unsigned char c = 0;
        ssize_t nr = read(STDIN_FILENO, &c, 1);
        if (nr < 0) {
            if (errno == EINTR) {
                if (g_sigchld_flag) {
                    disable_raw_mode(STDIN_FILENO, &orig);
                    jobs_reap(sh, true);
                    cur_vlen = shell_build_prompt(sh, cur_prompt, sizeof(cur_prompt));
                    enable_raw_mode(STDIN_FILENO, &orig);
                    ed.prev_cursor_row = 0;
                    refresh_line(sh, &ed, cur_prompt, cur_vlen);
                }
                if (g_sigint_flag) {
                    g_sigint_flag = 0;
                    fputs("^C\r\n", stdout);
                    ed.buf[0] = '\0';
                    result = xstrdup("");
                    break;
                }
                continue;
            }
            break;
        }
        if (nr == 0) {
            break;
        }

        if (c == '\r' || c == '\n') {
            /* Clear ghost text cleanly before newline. */
            ed.cursor = ed.len;
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            fputs("\r\n", stdout);
            fflush(stdout);
            result = xstrdup(ed.buf);
            break;
        }

        if (c == 3) { /* Ctrl+C */
            fputs("^C\r\n", stdout);
            fflush(stdout);
            result = xstrdup("");
            break;
        }

        if (c == 4) { /* Ctrl+D */
            if (ed.len == 0) {
                fputs("\r\n", stdout);
                fflush(stdout);
                result = NULL;
                break;
            }
            if (ed.cursor < ed.len) {
                memmove(ed.buf + ed.cursor, ed.buf + ed.cursor + 1, ed.len - ed.cursor);
                ed.len--;
                refresh_line(sh, &ed, prompt, prompt_visible_len);
            }
            continue;
        }

        if (c == 9) { /* Tab */
            handle_tab(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 127 || c == 8) { /* Backspace / Ctrl+H */
            if (ed.cursor > 0) {
                memmove(ed.buf + ed.cursor - 1, ed.buf + ed.cursor, ed.len - ed.cursor + 1);
                ed.cursor--;
                ed.len--;
                refresh_line(sh, &ed, cur_prompt, cur_vlen);
            }
            continue;
        }

        if (c == 1) { /* Ctrl+A -> Home */
            ed.cursor = 0;
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 5) { /* Ctrl+E -> End */
            const char *ghost = find_autosuggestion(sh, &ed);
            if (ghost) {
                size_t glen = strlen(ghost);
                ed_ensure(&ed, ed.len + glen);
                memcpy(ed.buf + ed.len, ghost, glen + 1);
                ed.len += glen;
            }
            ed.cursor = ed.len;
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 6) { /* Ctrl+F -> Right / Accept suggestion */
            const char *ghost = find_autosuggestion(sh, &ed);
            if (ed.cursor == ed.len && ghost) {
                size_t glen = strlen(ghost);
                ed_ensure(&ed, ed.len + glen);
                memcpy(ed.buf + ed.len, ghost, glen + 1);
                ed.len += glen;
                ed.cursor = ed.len;
            } else if (ed.cursor < ed.len) {
                ed.cursor++;
            }
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 11) { /* Ctrl+K -> Kill to end */
            ed.buf[ed.cursor] = '\0';
            ed.len = ed.cursor;
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 21) { /* Ctrl+U -> Kill line */
            ed.buf[0] = '\0';
            ed.len = 0;
            ed.cursor = 0;
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 23) { /* Ctrl+W -> Delete previous word */
            size_t old = ed.cursor;
            while (ed.cursor > 0 && isspace((unsigned char)ed.buf[ed.cursor - 1])) {
                ed.cursor--;
            }
            while (ed.cursor > 0 && !isspace((unsigned char)ed.buf[ed.cursor - 1])) {
                ed.cursor--;
            }
            memmove(ed.buf + ed.cursor, ed.buf + old, ed.len - old + 1);
            ed.len -= (old - ed.cursor);
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 12) { /* Ctrl+L -> Clear screen */
            fputs("\x1b[2J\x1b[H", stdout);
            ed.prev_cursor_row = 0;
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
            continue;
        }

        if (c == 27) { /* Escape sequences (arrows, Home, End, Delete) */
            unsigned char seq[4] = {0};
            if (read(STDIN_FILENO, &seq[0], 1) != 1) continue;
            if (read(STDIN_FILENO, &seq[1], 1) != 1) continue;

            if (seq[0] == '[') {
                if (seq[1] >= '0' && seq[1] <= '9') {
                    if (read(STDIN_FILENO, &seq[2], 1) != 1) continue;
                    if (seq[2] == '~') {
                        if (seq[1] == '3' && ed.cursor < ed.len) { /* Delete */
                            memmove(ed.buf + ed.cursor, ed.buf + ed.cursor + 1,
                                    ed.len - ed.cursor);
                            ed.len--;
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        } else if (seq[1] == '1' || seq[1] == '7') { /* Home */
                            ed.cursor = 0;
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        } else if (seq[1] == '4' || seq[1] == '8') { /* End */
                            ed.cursor = ed.len;
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        }
                    }
                } else {
                    switch (seq[1]) {
                    case 'A': /* Up arrow */
                        if (sh->history_count > 0 && ed.hist_pos > 0) {
                            if (ed.hist_pos == sh->history_count) {
                                free(ed.saved_draft);
                                ed.saved_draft = xstrdup(ed.buf);
                            }
                            ed.hist_pos--;
                            ed_set_line(&ed, sh->history[ed.hist_pos]);
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        }
                        break;
                    case 'B': /* Down arrow */
                        if (ed.hist_pos < sh->history_count) {
                            ed.hist_pos++;
                            if (ed.hist_pos == sh->history_count) {
                                ed_set_line(&ed, ed.saved_draft ? ed.saved_draft : "");
                            } else {
                                ed_set_line(&ed, sh->history[ed.hist_pos]);
                            }
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        }
                        break;
                    case 'C': /* Right arrow */
                        if (ed.cursor == ed.len) {
                            const char *ghost = find_autosuggestion(sh, &ed);
                            if (ghost) {
                                size_t glen = strlen(ghost);
                                ed_ensure(&ed, ed.len + glen);
                                memcpy(ed.buf + ed.len, ghost, glen + 1);
                                ed.len += glen;
                                ed.cursor = ed.len;
                                refresh_line(sh, &ed, cur_prompt, cur_vlen);
                            }
                        } else if (ed.cursor < ed.len) {
                            ed.cursor++;
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        }
                        break;
                    case 'D': /* Left arrow */
                        if (ed.cursor > 0) {
                            ed.cursor--;
                            refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        }
                        break;
                    case 'H': /* Home */
                        ed.cursor = 0;
                        refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        break;
                    case 'F': /* End */
                        ed.cursor = ed.len;
                        refresh_line(sh, &ed, cur_prompt, cur_vlen);
                        break;
                    }
                }
            } else if (seq[0] == 'O') {
                if (seq[1] == 'H') {
                    ed.cursor = 0;
                    refresh_line(sh, &ed, cur_prompt, cur_vlen);
                } else if (seq[1] == 'F') {
                    ed.cursor = ed.len;
                    refresh_line(sh, &ed, cur_prompt, cur_vlen);
                }
            }
            continue;
        }

        if (c >= 32) {
            ed_insert_char(&ed, (char)c);
            refresh_line(sh, &ed, cur_prompt, cur_vlen);
        }
    }

    disable_raw_mode(STDIN_FILENO, &orig);
    free(ed.buf);
    free(ed.saved_draft);
    return result;
}
