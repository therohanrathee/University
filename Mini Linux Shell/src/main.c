#include "executor.h"
#include "jobs.h"
#include "lineedit.h"
#include "shell.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------------- Shared Memory & Diagnostic Helpers ---------------- */

void *xmalloc(size_t sz) {
    void *p = malloc(sz > 0 ? sz : 1);
    if (!p) {
        fprintf(stderr, "os-shell: fatal: out of memory\n");
        exit(EXIT_FAILURE);
    }
    return p;
}

void *xcalloc(size_t nmemb, size_t sz) {
    void *p = calloc(nmemb > 0 ? nmemb : 1, sz > 0 ? sz : 1);
    if (!p) {
        fprintf(stderr, "os-shell: fatal: out of memory\n");
        exit(EXIT_FAILURE);
    }
    return p;
}

void *xrealloc(void *ptr, size_t sz) {
    void *p = realloc(ptr, sz > 0 ? sz : 1);
    if (!p) {
        fprintf(stderr, "os-shell: fatal: out of memory\n");
        exit(EXIT_FAILURE);
    }
    return p;
}

char *xstrdup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s) + 1;
    char *copy = xmalloc(len);
    memcpy(copy, s, len);
    return copy;
}

void shell_trace(const ShellState *sh, const char *fmt, ...) {
    if (!sh || !sh->trace_mode) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    if (isatty(STDERR_FILENO)) {
        fprintf(stderr, "\x1b[35m[OS-TRACE]\x1b[0m ");
    } else {
        fprintf(stderr, "[OS-TRACE] ");
    }
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------------- Persistent Command History ---------------- */

void shell_history_init(ShellState *sh) {
    sh->history_count = 0;
    const char *home = getenv("HOME");
    if (!home) {
        sh->history_path[0] = '\0';
        return;
    }
    snprintf(sh->history_path, sizeof(sh->history_path), "%s/.os_shell_history", home);

    FILE *fp = fopen(sh->history_path, "r");
    if (!fp) {
        return;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t nr;
    while ((nr = getline(&line, &cap, fp)) > 0) {
        while (nr > 0 && (line[nr - 1] == '\n' || line[nr - 1] == '\r')) {
            line[--nr] = '\0';
        }
        if (nr > 0) {
            shell_history_add(sh, line);
        }
    }
    free(line);
    fclose(fp);
}

void shell_history_add(ShellState *sh, const char *line) {
    if (!line || *line == '\0') {
        return;
    }
    /* Skip blank-only lines and consecutive duplicates. */
    bool non_ws = false;
    for (size_t i = 0; line[i] != '\0'; i++) {
        if (!isspace((unsigned char)line[i])) {
            non_ws = true;
            break;
        }
    }
    if (!non_ws) {
        return;
    }
    if (sh->history_count > 0 && strcmp(sh->history[sh->history_count - 1], line) == 0) {
        return;
    }
    if (sh->history_count == OS_SHELL_MAX_HISTORY) {
        free(sh->history[0]);
        memmove(&sh->history[0], &sh->history[1],
                (size_t)(OS_SHELL_MAX_HISTORY - 1) * sizeof(char *));
        sh->history_count--;
    }
    sh->history[sh->history_count++] = xstrdup(line);
}

void shell_history_save(const ShellState *sh) {
    if (sh->history_path[0] == '\0') {
        return;
    }
    FILE *fp = fopen(sh->history_path, "w");
    if (!fp) {
        return;
    }
    for (int i = 0; i < sh->history_count; i++) {
        fprintf(fp, "%s\n", sh->history[i]);
    }
    fclose(fp);
}

void shell_history_free(ShellState *sh) {
    for (int i = 0; i < sh->history_count; i++) {
        free(sh->history[i]);
        sh->history[i] = NULL;
    }
    sh->history_count = 0;
}

static char *resolve_bang_history(const ShellState *sh, const char *line, bool *expanded) {
    *expanded = false;
    const char *p = line;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != '!') {
        return xstrdup(line);
    }

    if (strcmp(p, "!!") == 0) {
        if (sh->history_count == 0) {
            fprintf(stderr, "os-shell: !!: event not found\n");
            return NULL;
        }
        *expanded = true;
        return xstrdup(sh->history[sh->history_count - 1]);
    }

    if (isdigit((unsigned char)p[1])) {
        char *end = NULL;
        long idx = strtol(p + 1, &end, 10);
        if (*end == '\0' && idx >= 1 && idx <= sh->history_count) {
            *expanded = true;
            return xstrdup(sh->history[idx - 1]);
        }
        fprintf(stderr, "os-shell: %s: event not found\n", p);
        return NULL;
    }

    if (p[1] != '\0') {
        size_t plen = strlen(p + 1);
        for (int i = sh->history_count - 1; i >= 0; i--) {
            if (strncmp(sh->history[i], p + 1, plen) == 0) {
                *expanded = true;
                return xstrdup(sh->history[i]);
            }
        }
        fprintf(stderr, "os-shell: %s: event not found\n", p);
        return NULL;
    }

    return xstrdup(line);
}

/* ---------------- Prompt Builder ---------------- */

static void shorten_cwd(char *out, size_t out_sz) {
    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) {
        snprintf(out, out_sz, "?");
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0] != '\0') {
        size_t hlen = strlen(home);
        if (strncmp(cwd, home, hlen) == 0 && (cwd[hlen] == '\0' || cwd[hlen] == '/')) {
            snprintf(out, out_sz, "~%s", cwd + hlen);
            return;
        }
    }
    snprintf(out, out_sz, "%s", cwd);
}

size_t shell_build_prompt(const ShellState *sh, char *buf, size_t cap) {
    if (!sh->interactive) {
        buf[0] = '\0';
        return 0;
    }
    if (sh->plain_prompt) {
        snprintf(buf, cap, "os-shell$ ");
        return strlen("os-shell$ ");
    }

    char cwd[1024];
    shorten_cwd(cwd, sizeof(cwd));

    char status_seg[64] = "";
    char status_vis[64] = "";
    if (sh->last_status == 0) {
        snprintf(status_seg, sizeof(status_seg), " \x1b[32m[ok]\x1b[0m");
        snprintf(status_vis, sizeof(status_vis), " [ok]");
    } else {
        snprintf(status_seg, sizeof(status_seg), " \x1b[31m[%d]\x1b[0m", sh->last_status);
        snprintf(status_vis, sizeof(status_vis), " [%d]", sh->last_status);
    }

    char jobs_seg[64] = "";
    char jobs_vis[64] = "";
    int active = jobs_count_active();
    if (active > 0) {
        snprintf(jobs_seg, sizeof(jobs_seg), " \x1b[33m[jobs:%d]\x1b[0m", active);
        snprintf(jobs_vis, sizeof(jobs_vis), " [jobs:%d]", active);
    }

    char trace_seg[64] = "";
    char trace_vis[64] = "";
    if (sh->trace_mode) {
        snprintf(trace_seg, sizeof(trace_seg), " \x1b[35m[TRACE]\x1b[0m");
        snprintf(trace_vis, sizeof(trace_vis), " [TRACE]");
    }

    snprintf(buf, cap, "\x1b[1;34m%s\x1b[0m%s%s%s \x1b[1;32mos-shell$\x1b[0m ",
             cwd, status_seg, jobs_seg, trace_seg);

    return strlen(cwd) + strlen(status_vis) + strlen(jobs_vis) +
           strlen(trace_vis) + strlen(" os-shell$ ");
}

static void print_banner(void) {
    printf("\x1b[1;36m");
    printf("   ____  _____      _____ __         ____\n");
    printf("  / __ \\/ ___/     / ___// /_  ___  / / /\n");
    printf(" / / / /\\__ \\______\\__ \\/ __ \\/ _ \\/ / / \n");
    printf("/ /_/ /___/ /_____/__/ / / / /  __/ / /  \n");
    printf("\\____//____/     /____/_/ /_/\\___/_/_/   v%s\n", OS_SHELL_VERSION);
    printf("\x1b[0m");
    printf("\x1b[90mOS Capstone Shell | Type 'help' for commands, 'trace on' for syscall diagnostics.\x1b[0m\n\n");
}

static void print_usage(const char *prog) {
    printf("Usage: %s [OPTIONS]\n", prog);
    printf("Options:\n");
    printf("  -c <cmd>     Execute command string and exit\n");
    printf("  -t, --trace  Enable live OS syscall trace diagnostics\n");
    printf("  -b, --bench  Enable per-command execution timing diagnostics\n");
    printf("  --plain      Use plain 'os-shell$ ' prompt without ANSI colors\n");
    printf("  -h, --help   Show this help message\n");
}

int main(int argc, char **argv) {
    ShellState sh;
    memset(&sh, 0, sizeof(sh));
    sh.running = true;

    const char *one_shot_cmd = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--trace") == 0) {
            sh.trace_mode = true;
        } else if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--bench") == 0) {
            sh.bench_mode = true;
        } else if (strcmp(argv[i], "--plain") == 0) {
            sh.plain_prompt = true;
        } else if (strcmp(argv[i], "-c") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "os-shell: -c requires an argument\n");
                return 2;
            }
            one_shot_cmd = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "os-shell: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    sh.interactive = (one_shot_cmd == NULL) && isatty(STDIN_FILENO);

    jobs_init(&sh);
    jobs_install_handlers(&sh);

    if (one_shot_cmd != NULL) {
        int rc = execute_line(&sh, one_shot_cmd);
        jobs_reap(&sh, false);
        jobs_cleanup();
        path_cache_invalidate();
        return rc;
    }

    shell_history_init(&sh);
    if (sh.interactive && !sh.plain_prompt) {
        print_banner();
    }

    while (sh.running) {
        jobs_reap(&sh, sh.interactive);

        char prompt[1400];
        size_t prompt_vlen = shell_build_prompt(&sh, prompt, sizeof(prompt));

        char *raw_line = lineedit_read(&sh, prompt, prompt_vlen);
        if (!raw_line) {
            if (sh.interactive) {
                printf("exit\n");
            }
            break;
        }

        jobs_reap(&sh, sh.interactive);

        if (raw_line[0] == '\0') {
            free(raw_line);
            continue;
        }

        bool expanded = false;
        char *cmd_line = resolve_bang_history(&sh, raw_line, &expanded);
        free(raw_line);
        if (!cmd_line) {
            sh.last_status = 1;
            continue;
        }
        if (expanded) {
            printf("%s\n", cmd_line);
        }

        shell_history_add(&sh, cmd_line);
        execute_line(&sh, cmd_line);
        free(cmd_line);
    }

    shell_history_save(&sh);
    shell_history_free(&sh);
    jobs_reap(&sh, false);
    jobs_cleanup();
    path_cache_invalidate();
    return sh.last_status;
}
