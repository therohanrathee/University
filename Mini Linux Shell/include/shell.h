#ifndef SHELL_H
#define SHELL_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <termios.h>

#define OS_SHELL_NAME        "os-shell"
#define OS_SHELL_VERSION     "1.0.0"
#define OS_SHELL_MAX_HISTORY 1000
#define OS_SHELL_MAX_JOBS    64

/**
 * Global runtime state for the shell process.
 */
typedef struct ShellState {
    int last_status;                      /* Exit status of last foreground command ($?) */
    bool running;                         /* Controls the main REPL loop */
    bool interactive;                     /* True when stdin is a TTY and not running -c */
    bool trace_mode;                      /* Prints kernel syscall diagnostics when enabled */
    bool bench_mode;                      /* Prints execution time and resource usage */
    bool plain_prompt;                    /* Disables ANSI prompt styling if requested */
    double last_duration_ms;              /* Wall-clock duration of previous foreground job */
    pid_t shell_pgid;                     /* Process group ID of the shell itself */
    int shell_terminal;                   /* Terminal file descriptor (usually STDIN_FILENO) */
    struct termios shell_tmodes;          /* Saved terminal attributes for job control */
    char *history[OS_SHELL_MAX_HISTORY];  /* In-memory command history ring */
    int history_count;                    /* Current number of history entries */
    char history_path[1024];              /* Path to persistent ~/.os_shell_history */
} ShellState;

/* Diagnostic kernel trace logger (active when trace_mode is true). */
void shell_trace(const ShellState *sh, const char *fmt, ...);

/* Safe allocation wrappers that exit cleanly on OOM. */
void *xmalloc(size_t sz);
void *xcalloc(size_t nmemb, size_t sz);
void *xrealloc(void *ptr, size_t sz);
char *xstrdup(const char *s);

/* History persistence and management. */
void shell_history_init(ShellState *sh);
void shell_history_add(ShellState *sh, const char *line);
void shell_history_save(const ShellState *sh);
void shell_history_free(ShellState *sh);

/* Prompt formatter (returns visible character count without ANSI escapes). */
size_t shell_build_prompt(const ShellState *sh, char *buf, size_t cap);

#endif /* SHELL_H */
