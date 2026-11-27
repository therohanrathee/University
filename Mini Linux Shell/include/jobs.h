#ifndef JOBS_H
#define JOBS_H

#include "shell.h"
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef enum {
    JOB_RUNNING = 0,
    JOB_STOPPED,
    JOB_DONE
} JobState;

typedef struct {
    int id;               /* 1-based user-facing job ID (%1, %2, ...) */
    pid_t pgid;           /* Process group ID shared by all processes in the pipeline */
    pid_t *pids;          /* Individual PIDs of pipeline stages */
    bool *pid_done;       /* Completion status per pipeline stage */
    size_t pid_count;
    char *command;        /* Command string displayed by `jobs` */
    JobState state;
    int exit_status;      /* Exit code of the last command in the pipeline */
    bool background;
    bool notified;        /* Prevents duplicate "[id] Done" notifications */
} Job;

extern volatile sig_atomic_t g_sigchld_flag;
extern volatile sig_atomic_t g_sigint_flag;

/* Initializes job table and terminal process group ownership. */
void jobs_init(ShellState *sh);

/* Installs shell parent signal handlers (SIGINT, SIGTSTP, SIGCHLD, etc.). */
void jobs_install_handlers(ShellState *sh);

/* Restores default signal dispositions inside a newly forked child process. */
void jobs_restore_child_signals(void);

/* Blocks/unblocks SIGCHLD around job table mutations. */
void jobs_block_sigchld(sigset_t *prev_mask);
void jobs_restore_sigmask(const sigset_t *prev_mask);

/* Job table operations. */
int jobs_add(pid_t pgid, const pid_t *pids, size_t pid_count,
             const char *cmd, JobState state, bool background);
Job *jobs_find_by_id(int id);
Job *jobs_find_latest(void);
int jobs_count_active(void);

/* Non-blocking reaper for finished/stopped children. */
void jobs_reap(const ShellState *sh, bool print_notifications);

/* Foreground wait and job-control transitions (fg / bg). */
int jobs_wait_foreground(ShellState *sh, int job_id);
int jobs_put_foreground(ShellState *sh, Job *job, bool send_sigcont);
int jobs_put_background(ShellState *sh, Job *job, bool send_sigcont);

void jobs_print_all(void);
void jobs_cleanup(void);

#endif /* JOBS_H */
