#include "executor.h"
#include "builtins.h"
#include "jobs.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---------------- $PATH Command Cache & Typo Suggestion ---------------- */

typedef struct {
    char **names;
    size_t count;
    size_t cap;
    char *cached_path_env;
} PathCache;

static PathCache g_path_cache = {NULL, 0, 0, NULL};

void path_cache_invalidate(void) {
    for (size_t i = 0; i < g_path_cache.count; i++) {
        free(g_path_cache.names[i]);
    }
    free(g_path_cache.names);
    free(g_path_cache.cached_path_env);
    g_path_cache.names = NULL;
    g_path_cache.count = 0;
    g_path_cache.cap = 0;
    g_path_cache.cached_path_env = NULL;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void path_cache_push(const char *name) {
    if (g_path_cache.count == g_path_cache.cap) {
        g_path_cache.cap = (g_path_cache.cap == 0) ? 128 : g_path_cache.cap * 2;
        g_path_cache.names = xrealloc(g_path_cache.names, g_path_cache.cap * sizeof(char *));
    }
    g_path_cache.names[g_path_cache.count++] = xstrdup(name);
}

static void path_cache_ensure(void) {
    const char *path_env = getenv("PATH");
    if (!path_env) {
        path_env = "";
    }
    if (g_path_cache.cached_path_env && strcmp(g_path_cache.cached_path_env, path_env) == 0) {
        return;
    }

    path_cache_invalidate();
    g_path_cache.cached_path_env = xstrdup(path_env);

    char *copy = xstrdup(path_env);
    char *saveptr = NULL;
    for (char *dir = strtok_r(copy, ":", &saveptr); dir != NULL; dir = strtok_r(NULL, ":", &saveptr)) {
        if (*dir == '\0') {
            continue;
        }
        DIR *dp = opendir(dir);
        if (!dp) {
            continue;
        }
        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            char full[1024];
            int n = snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
            if (n < 0 || (size_t)n >= sizeof(full)) {
                continue;
            }
            struct stat st;
            if (stat(full, &st) == 0 && !S_ISDIR(st.st_mode) && access(full, X_OK) == 0) {
                path_cache_push(ent->d_name);
            }
        }
        closedir(dp);
    }
    free(copy);

    if (g_path_cache.count > 1) {
        qsort(g_path_cache.names, g_path_cache.count, sizeof(char *), cmp_str_ptr);
        /* Deduplicate sorted executable names. */
        size_t w = 1;
        for (size_t r = 1; r < g_path_cache.count; r++) {
            if (strcmp(g_path_cache.names[r], g_path_cache.names[w - 1]) != 0) {
                g_path_cache.names[w++] = g_path_cache.names[r];
            } else {
                free(g_path_cache.names[r]);
            }
        }
        g_path_cache.count = w;
    }
}

bool command_exists_in_path(const char *name) {
    if (!name || *name == '\0') {
        return false;
    }
    if (is_builtin(name)) {
        return true;
    }
    if (strchr(name, '/') != NULL) {
        struct stat st;
        return stat(name, &st) == 0 && !S_ISDIR(st.st_mode) && access(name, X_OK) == 0;
    }
    path_cache_ensure();
    /* Binary search over sorted $PATH executables. */
    size_t lo = 0, hi = g_path_cache.count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(name, g_path_cache.names[mid]);
        if (cmp == 0) {
            return true;
        }
        if (cmp < 0) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return false;
}

char **collect_path_matches(const char *prefix, size_t *out_count) {
    *out_count = 0;
    if (!prefix) {
        prefix = "";
    }
    size_t plen = strlen(prefix);
    path_cache_ensure();

    size_t bcount = 0;
    const char *const *builtins = get_builtin_names(&bcount);

    size_t cap = 32;
    char **res = xmalloc(cap * sizeof(char *));

    for (size_t i = 0; i < bcount; i++) {
        if (strncmp(builtins[i], prefix, plen) == 0) {
            if (*out_count == cap) {
                cap *= 2;
                res = xrealloc(res, cap * sizeof(char *));
            }
            res[(*out_count)++] = xstrdup(builtins[i]);
        }
    }

    for (size_t i = 0; i < g_path_cache.count; i++) {
        if (strncmp(g_path_cache.names[i], prefix, plen) == 0) {
            if (*out_count == cap) {
                cap *= 2;
                res = xrealloc(res, cap * sizeof(char *));
            }
            res[(*out_count)++] = xstrdup(g_path_cache.names[i]);
        }
    }

    if (*out_count > 1) {
        qsort(res, *out_count, sizeof(char *), cmp_str_ptr);
        size_t w = 1;
        for (size_t r = 1; r < *out_count; r++) {
            if (strcmp(res[r], res[w - 1]) != 0) {
                res[w++] = res[r];
            } else {
                free(res[r]);
            }
        }
        *out_count = w;
    }

    return res;
}

static int levenshtein_bounded(const char *a, const char *b, int max_dist) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la > 64 || lb > 64) {
        return max_dist + 1;
    }
    int diff = (int)la - (int)lb;
    if (diff < 0) {
        diff = -diff;
    }
    if (diff > max_dist) {
        return max_dist + 1;
    }

    int prev[65], cur[65];
    for (size_t j = 0; j <= lb; j++) {
        prev[j] = (int)j;
    }
    for (size_t i = 1; i <= la; i++) {
        cur[0] = (int)i;
        int row_min = cur[0];
        for (size_t j = 1; j <= lb; j++) {
            int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            int del = prev[j] + 1;
            int ins = cur[j - 1] + 1;
            int sub = prev[j - 1] + cost;
            int best = del < ins ? del : ins;
            if (sub < best) {
                best = sub;
            }
            cur[j] = best;
            if (best < row_min) {
                row_min = best;
            }
        }
        if (row_min > max_dist) {
            return max_dist + 1;
        }
        memcpy(prev, cur, (lb + 1) * sizeof(int));
    }
    return prev[lb];
}

char *suggest_similar_command(const char *typed) {
    if (!typed || *typed == '\0' || strchr(typed, '/') != NULL) {
        return NULL;
    }
    path_cache_ensure();

    int best_dist = 3; /* Accept distance <= 2 */
    const char *best = NULL;

    size_t bcount = 0;
    const char *const *builtins = get_builtin_names(&bcount);
    for (size_t i = 0; i < bcount; i++) {
        int d = levenshtein_bounded(typed, builtins[i], 2);
        if (d > 0 && d < best_dist) {
            best_dist = d;
            best = builtins[i];
        }
    }

    for (size_t i = 0; i < g_path_cache.count; i++) {
        int d = levenshtein_bounded(typed, g_path_cache.names[i], 2);
        if (d > 0 && d < best_dist) {
            best_dist = d;
            best = g_path_cache.names[i];
        }
    }

    return best ? xstrdup(best) : NULL;
}

/* ---------------- Redirection & Execution Helpers ---------------- */

static int apply_redirections(const ShellState *sh, const Redirection *r, pid_t trace_pid) {
    if (r->infile) {
        int fd = open(r->infile, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "os-shell: %s: %s\n", r->infile, strerror(errno));
            return -1;
        }
        shell_trace(sh, "[pid %ld] open(\"%s\", O_RDONLY) -> fd[%d]; dup2(%d, STDIN_FILENO)",
                    (long)trace_pid, r->infile, fd, fd);
        if (dup2(fd, STDIN_FILENO) < 0) {
            perror("os-shell: dup2 stdin");
            close(fd);
            return -1;
        }
        close(fd);
    }

    if (r->outfile) {
        int flags = O_WRONLY | O_CREAT | (r->out_append ? O_APPEND : O_TRUNC);
        int fd = open(r->outfile, flags, 0644);
        if (fd < 0) {
            fprintf(stderr, "os-shell: %s: %s\n", r->outfile, strerror(errno));
            return -1;
        }
        shell_trace(sh, "[pid %ld] open(\"%s\", %s) -> fd[%d]; dup2(%d, STDOUT_FILENO)",
                    (long)trace_pid, r->outfile,
                    r->out_append ? "O_APPEND" : "O_TRUNC", fd, fd);
        if (dup2(fd, STDOUT_FILENO) < 0) {
            perror("os-shell: dup2 stdout");
            close(fd);
            return -1;
        }
        if (r->both_out_err) {
            shell_trace(sh, "[pid %ld] dup2(STDOUT_FILENO, STDERR_FILENO)", (long)trace_pid);
            if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0) {
                perror("os-shell: dup2 stderr");
                close(fd);
                return -1;
            }
        }
        close(fd);
    }

    if (r->errfile) {
        int flags = O_WRONLY | O_CREAT | (r->err_append ? O_APPEND : O_TRUNC);
        int fd = open(r->errfile, flags, 0644);
        if (fd < 0) {
            fprintf(stderr, "os-shell: %s: %s\n", r->errfile, strerror(errno));
            return -1;
        }
        shell_trace(sh, "[pid %ld] open(\"%s\", %s) -> fd[%d]; dup2(%d, STDERR_FILENO)",
                    (long)trace_pid, r->errfile,
                    r->err_append ? "O_APPEND" : "O_TRUNC", fd, fd);
        if (dup2(fd, STDERR_FILENO) < 0) {
            perror("os-shell: dup2 stderr");
            close(fd);
            return -1;
        }
        close(fd);
    }

    if (r->err_to_out) {
        shell_trace(sh, "[pid %ld] dup2(STDOUT_FILENO, STDERR_FILENO)", (long)trace_pid);
        if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0) {
            perror("os-shell: dup2 2>&1");
            return -1;
        }
    }

    return 0;
}

static bool has_any_redirection(const Redirection *r) {
    return r->infile != NULL || r->outfile != NULL || r->errfile != NULL ||
           r->err_to_out || r->both_out_err;
}

static int run_single_parent_builtin(ShellState *sh, const Command *cmd) {
    int saved_in = -1, saved_out = -1, saved_err = -1;
    bool redir_needed = has_any_redirection(&cmd->redir);

    if (redir_needed) {
        saved_in = dup(STDIN_FILENO);
        saved_out = dup(STDOUT_FILENO);
        saved_err = dup(STDERR_FILENO);
        if (saved_in < 0 || saved_out < 0 || saved_err < 0 ||
            apply_redirections(sh, &cmd->redir, getpid()) != 0) {
            if (saved_in >= 0) { dup2(saved_in, STDIN_FILENO); close(saved_in); }
            if (saved_out >= 0) { dup2(saved_out, STDOUT_FILENO); close(saved_out); }
            if (saved_err >= 0) { dup2(saved_err, STDERR_FILENO); close(saved_err); }
            return 1;
        }
    }

    int status = run_builtin(sh, (int)cmd->argc, cmd->argv);
    fflush(stdout);
    fflush(stderr);

    if (redir_needed) {
        dup2(saved_in, STDIN_FILENO);
        dup2(saved_out, STDOUT_FILENO);
        dup2(saved_err, STDERR_FILENO);
        close(saved_in);
        close(saved_out);
        close(saved_err);
    }

    return status;
}

static double elapsed_ms(struct timespec a, struct timespec b) {
    return (double)(b.tv_sec - a.tv_sec) * 1000.0 +
           (double)(b.tv_nsec - a.tv_nsec) / 1000000.0;
}

static double tv_diff_ms(struct timeval a, struct timeval b) {
    return (double)(b.tv_sec - a.tv_sec) * 1000.0 +
           (double)(b.tv_usec - a.tv_usec) / 1000.0;
}

static bool try_autocd_or_suggest(ShellState *sh, const Command *cmd, int *out_status) {
    const char *name = cmd->argv[0];
    if (is_builtin(name)) {
        return false;
    }

    /* Check if typed token is a directory path -> auto-cd convenience feature. */
    struct stat st;
    if (stat(name, &st) == 0 && S_ISDIR(st.st_mode)) {
        char *cd_argv[3] = {"cd", (char *)name, NULL};
        int rc = run_builtin(sh, 2, cd_argv);
        if (rc == 0) {
            char cwd[1024];
            if (getcwd(cwd, sizeof(cwd))) {
                if (isatty(STDERR_FILENO)) {
                    fprintf(stderr, "\x1b[36m[auto-cd]\x1b[0m -> %s\n", cwd);
                } else {
                    fprintf(stderr, "[auto-cd] -> %s\n", cwd);
                }
            }
        }
        *out_status = rc;
        return true;
    }

    /* If command has no '/' and does not exist in $PATH, check for common typos. */
    if (strchr(name, '/') == NULL && !command_exists_in_path(name)) {
        char *hint = suggest_similar_command(name);
        if (hint) {
            if (isatty(STDERR_FILENO)) {
                fprintf(stderr, "os-shell: %s: command not found — did you mean '\x1b[32m%s\x1b[0m'?\n",
                        name, hint);
            } else {
                fprintf(stderr, "os-shell: %s: command not found — did you mean '%s'?\n",
                        name, hint);
            }
            free(hint);
        } else {
            fprintf(stderr, "os-shell: %s: command not found\n", name);
        }
        *out_status = 127;
        return true;
    }

    return false;
}

static bool word_has_quotes(const char *s) {
    return s && (strchr(s, '\'') != NULL || strchr(s, '"') != NULL);
}

static void expand_command(const Command *raw, const ShellState *sh, Command *out) {
    memset(out, 0, sizeof(*out));
    out->argv = xcalloc(raw->argc + 1, sizeof(char *));
    for (size_t i = 0; i < raw->argc; i++) {
        char *val = expand_word(raw->argv[i], sh);
        if (val[0] == '\0' && !word_has_quotes(raw->argv[i])) {
            free(val);
            continue;
        }
        out->argv[out->argc++] = val;
    }
    out->argv[out->argc] = NULL;

    out->redir.infile = raw->redir.infile ? expand_word(raw->redir.infile, sh) : NULL;
    out->redir.outfile = raw->redir.outfile ? expand_word(raw->redir.outfile, sh) : NULL;
    out->redir.errfile = raw->redir.errfile ? expand_word(raw->redir.errfile, sh) : NULL;
    out->redir.out_append = raw->redir.out_append;
    out->redir.err_append = raw->redir.err_append;
    out->redir.err_to_out = raw->redir.err_to_out;
    out->redir.both_out_err = raw->redir.both_out_err;
}

static void free_expanded_command(Command *cmd) {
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

static void free_expanded_array(Command *cmds, size_t n) {
    if (!cmds) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        free_expanded_command(&cmds[i]);
    }
    free(cmds);
}

static int execute_pipeline(ShellState *sh, const Pipeline *pl) {
    if (!pl || pl->count == 0) {
        return 0;
    }

    size_t n = pl->count;
    Command *ecmds = xcalloc(n, sizeof(Command));
    for (size_t i = 0; i < n; i++) {
        expand_command(&pl->cmds[i], sh, &ecmds[i]);
        if (ecmds[i].argc == 0) {
            free_expanded_array(ecmds, n);
            return 0;
        }
    }

    /* Single foreground built-in must execute inside the shell process itself. */
    if (n == 1 && !pl->background && is_builtin(ecmds[0].argv[0])) {
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int rc = run_single_parent_builtin(sh, &ecmds[0]);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        sh->last_duration_ms = elapsed_ms(t0, t1);
        free_expanded_array(ecmds, n);
        return rc;
    }

    /* Single foreground unknown command: try auto-cd or smart typo suggestion. */
    if (n == 1 && !pl->background) {
        int handled_status = 0;
        if (try_autocd_or_suggest(sh, &ecmds[0], &handled_status)) {
            sh->last_duration_ms = 0.0;
            free_expanded_array(ecmds, n);
            return handled_status;
        }
    }

    struct timespec t0, t1;
    struct rusage ru0, ru1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    getrusage(RUSAGE_CHILDREN, &ru0);

    pid_t *pids = xcalloc(n, sizeof(pid_t));
    pid_t pgid = 0;
    int prev_read = -1;

    sigset_t prev_mask;
    jobs_block_sigchld(&prev_mask);

    for (size_t i = 0; i < n; i++) {
        const Command *cmd = &ecmds[i];
        int pipefd[2] = {-1, -1};

        if (i + 1 < n) {
            if (pipe(pipefd) < 0) {
                perror("os-shell: pipe");
                if (prev_read != -1) {
                    close(prev_read);
                }
                free(pids);
                free_expanded_array(ecmds, n);
                jobs_restore_sigmask(&prev_mask);
                return 1;
            }
            shell_trace(sh, "pipe() -> fd[%d] (read), fd[%d] (write)", pipefd[0], pipefd[1]);
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("os-shell: fork");
            if (prev_read != -1) {
                close(prev_read);
            }
            if (pipefd[0] != -1) {
                close(pipefd[0]);
                close(pipefd[1]);
            }
            free(pids);
            free_expanded_array(ecmds, n);
            jobs_restore_sigmask(&prev_mask);
            return 1;
        }

        if (pid == 0) {
            /* -------- Child Process -------- */
            jobs_restore_sigmask(&prev_mask);
            jobs_restore_child_signals();

            pid_t cpid = getpid();
            if (sh->interactive) {
                pid_t target_pgid = (pgid == 0) ? cpid : pgid;
                setpgid(cpid, target_pgid);
                if (!pl->background) {
                    (void)tcsetpgrp(sh->shell_terminal, target_pgid);
                }
            }

            if (prev_read != -1) {
                shell_trace(sh, "[pid %ld] dup2(%d, STDIN_FILENO)", (long)cpid, prev_read);
                if (dup2(prev_read, STDIN_FILENO) < 0) {
                    perror("os-shell: dup2 pipe stdin");
                    _exit(1);
                }
                close(prev_read);
            }

            if (i + 1 < n) {
                close(pipefd[0]);
                shell_trace(sh, "[pid %ld] dup2(%d, STDOUT_FILENO)", (long)cpid, pipefd[1]);
                if (dup2(pipefd[1], STDOUT_FILENO) < 0) {
                    perror("os-shell: dup2 pipe stdout");
                    _exit(1);
                }
                close(pipefd[1]);
            }

            if (apply_redirections(sh, &cmd->redir, cpid) != 0) {
                _exit(1);
            }

            if (is_builtin(cmd->argv[0])) {
                int rc = run_builtin(sh, (int)cmd->argc, cmd->argv);
                fflush(stdout);
                fflush(stderr);
                _exit(rc);
            }

            shell_trace(sh, "[pid %ld] execvp(\"%s\", ...)", (long)cpid, cmd->argv[0]);
            execvp(cmd->argv[0], cmd->argv);

            int err = errno;
            if (err == ENOENT) {
                char *hint = suggest_similar_command(cmd->argv[0]);
                if (hint) {
                    fprintf(stderr, "os-shell: %s: command not found — did you mean '%s'?\n",
                            cmd->argv[0], hint);
                    free(hint);
                } else {
                    fprintf(stderr, "os-shell: %s: command not found\n", cmd->argv[0]);
                }
                _exit(127);
            }
            fprintf(stderr, "os-shell: %s: %s\n", cmd->argv[0], strerror(err));
            _exit(126);
        }

        /* -------- Parent Process -------- */
        if (pgid == 0) {
            pgid = pid;
        }
        if (sh->interactive) {
            setpgid(pid, pgid);
        }
        shell_trace(sh, "fork() -> child PID %ld (pgid %ld) for '%s'",
                    (long)pid, (long)pgid, cmd->argv[0]);

        pids[i] = pid;

        if (prev_read != -1) {
            close(prev_read);
        }
        if (i + 1 < n) {
            close(pipefd[1]);
            prev_read = pipefd[0];
        }
    }

    int job_id = jobs_add(pgid, pids, n, pl->raw_text, JOB_RUNNING, pl->background);
    free(pids);
    free_expanded_array(ecmds, n);

    if (pl->background) {
        printf("[%d] %ld\n", job_id, (long)pgid);
        fflush(stdout);
        jobs_restore_sigmask(&prev_mask);
        sh->last_duration_ms = 0.0;
        return 0;
    }

    jobs_restore_sigmask(&prev_mask);
    int status = jobs_wait_foreground(sh, job_id);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    getrusage(RUSAGE_CHILDREN, &ru1);
    sh->last_duration_ms = elapsed_ms(t0, t1);

    if (sh->bench_mode) {
        double user_ms = tv_diff_ms(ru0.ru_utime, ru1.ru_utime);
        double sys_ms = tv_diff_ms(ru0.ru_stime, ru1.ru_stime);
        if (isatty(STDERR_FILENO)) {
            fprintf(stderr, "\x1b[90m[bench] wall: %.2f ms | user: %.2f ms | sys: %.2f ms | exit: %d\x1b[0m\n",
                    sh->last_duration_ms, user_ms, sys_ms, status);
        } else {
            fprintf(stderr, "[bench] wall: %.2f ms | user: %.2f ms | sys: %.2f ms | exit: %d\n",
                    sh->last_duration_ms, user_ms, sys_ms, status);
        }
    }

    return status;
}

int execute_command_list(ShellState *sh, const CommandList *list) {
    if (!list || list->count == 0) {
        return sh->last_status;
    }

    for (size_t i = 0; i < list->count; i++) {
        sh->last_status = execute_pipeline(sh, &list->pipelines[i]);
        if (!sh->running) {
            break;
        }

        ChainOp op = list->next_op[i];
        if (op == CHAIN_AND && sh->last_status != 0) {
            /* Short-circuit past remaining && chains until ; or ||. */
            while (i + 1 < list->count && list->next_op[i] == CHAIN_AND) {
                i++;
            }
        } else if (op == CHAIN_OR && sh->last_status == 0) {
            /* Short-circuit past remaining || chains until ; or &&. */
            while (i + 1 < list->count && list->next_op[i] == CHAIN_OR) {
                i++;
            }
        }
    }

    return sh->last_status;
}

int execute_line(ShellState *sh, const char *line) {
    if (!line) {
        return sh->last_status;
    }

    TokenList tokens;
    char *err = NULL;
    if (lexer_tokenize(line, &tokens, &err) != 0) {
        fprintf(stderr, "os-shell: %s\n", err ? err : "tokenize error");
        free(err);
        sh->last_status = 2;
        return 2;
    }

    if (tokens.count <= 1) {
        lexer_free(&tokens);
        return sh->last_status;
    }

    CommandList list;
    if (parser_parse(&tokens, sh, &list, &err) != 0) {
        fprintf(stderr, "os-shell: %s\n", err ? err : "parse error");
        free(err);
        lexer_free(&tokens);
        sh->last_status = 2;
        return 2;
    }

    int status = execute_command_list(sh, &list);

    parser_free(&list);
    lexer_free(&tokens);
    return status;
}
