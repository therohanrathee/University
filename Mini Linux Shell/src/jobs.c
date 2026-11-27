#include "jobs.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static Job g_jobs[OS_SHELL_MAX_JOBS];
static int g_next_job_id = 1;

volatile sig_atomic_t g_sigchld_flag = 0;
volatile sig_atomic_t g_sigint_flag = 0;

static void sigchld_handler(int sig) {
    (void)sig;
    g_sigchld_flag = 1;
}

static void sigint_handler(int sig) {
    (void)sig;
    g_sigint_flag = 1;
}

static void clear_job_slot(Job *job) {
    free(job->pids);
    free(job->pid_done);
    free(job->command);
    memset(job, 0, sizeof(*job));
}

static void refresh_next_job_id(void) {
    int max_id = 0;
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        if (g_jobs[i].id > max_id) {
            max_id = g_jobs[i].id;
        }
    }
    g_next_job_id = max_id + 1;
}

void jobs_block_sigchld(sigset_t *prev_mask) {
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, prev_mask);
}

void jobs_restore_sigmask(const sigset_t *prev_mask) {
    if (prev_mask) {
        sigprocmask(SIG_SETMASK, prev_mask, NULL);
    }
}

void jobs_init(ShellState *sh) {
    memset(g_jobs, 0, sizeof(g_jobs));
    g_next_job_id = 1;
    sh->shell_terminal = STDIN_FILENO;
    sh->shell_pgid = getpid();

    if (sh->interactive) {
        /* Ignore job-control signals before taking foreground terminal ownership. */
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTTOU, &sa, NULL);
        sigaction(SIGTTIN, &sa, NULL);
        sigaction(SIGTSTP, &sa, NULL);
        sigaction(SIGQUIT, &sa, NULL);

        if (setpgid(sh->shell_pgid, sh->shell_pgid) < 0 && errno != EPERM && errno != EACCES) {
            perror("os-shell: setpgid");
        }
        sh->shell_pgid = getpgrp();
        if (tcgetpgrp(sh->shell_terminal) != sh->shell_pgid) {
            (void)tcsetpgrp(sh->shell_terminal, sh->shell_pgid);
        }
        tcgetattr(sh->shell_terminal, &sh->shell_tmodes);
    }
}

void jobs_install_handlers(ShellState *sh) {
    struct sigaction sa_chld;
    memset(&sa_chld, 0, sizeof(sa_chld));
    sa_chld.sa_handler = sigchld_handler;
    sigemptyset(&sa_chld.sa_mask);
    /* No SA_RESTART so idle input read() wakes up when a background job ends. */
    sa_chld.sa_flags = SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa_chld, NULL);

    if (sh->interactive) {
        struct sigaction sa_int;
        memset(&sa_int, 0, sizeof(sa_int));
        sa_int.sa_handler = sigint_handler;
        sigemptyset(&sa_int.sa_mask);
        sa_int.sa_flags = 0;
        sigaction(SIGINT, &sa_int, NULL);
    }
}

void jobs_restore_child_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);
    sigaction(SIGTTIN, &sa, NULL);
    sigaction(SIGTTOU, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);
}

int jobs_add(pid_t pgid, const pid_t *pids, size_t pid_count,
             const char *cmd, JobState state, bool background) {
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        if (g_jobs[i].id == 0) {
            g_jobs[i].id = g_next_job_id++;
            g_jobs[i].pgid = pgid;
            g_jobs[i].pid_count = pid_count;
            g_jobs[i].pids = xmalloc(pid_count * sizeof(pid_t));
            memcpy(g_jobs[i].pids, pids, pid_count * sizeof(pid_t));
            g_jobs[i].pid_done = xcalloc(pid_count, sizeof(bool));
            g_jobs[i].command = xstrdup(cmd ? cmd : "");
            g_jobs[i].state = state;
            g_jobs[i].exit_status = 0;
            g_jobs[i].background = background;
            g_jobs[i].notified = false;
            return g_jobs[i].id;
        }
    }
    return -1;
}

Job *jobs_find_by_id(int id) {
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        if (g_jobs[i].id == id) {
            return &g_jobs[i];
        }
    }
    return NULL;
}

Job *jobs_find_latest(void) {
    Job *best = NULL;
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        if (g_jobs[i].id > 0 && g_jobs[i].state != JOB_DONE) {
            if (!best || g_jobs[i].id > best->id) {
                best = &g_jobs[i];
            }
        }
    }
    return best;
}

int jobs_count_active(void) {
    int count = 0;
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        if (g_jobs[i].id > 0 && g_jobs[i].state != JOB_DONE) {
            count++;
        }
    }
    return count;
}

static int status_to_exit_code(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    if (WIFSTOPPED(status)) {
        return 128 + WSTOPSIG(status);
    }
    return 1;
}

static bool update_job_with_pid(pid_t pid, int status, const ShellState *sh) {
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        Job *job = &g_jobs[i];
        if (job->id == 0) {
            continue;
        }
        for (size_t k = 0; k < job->pid_count; k++) {
            if (job->pids[k] != pid) {
                continue;
            }
            if (WIFSTOPPED(status)) {
                job->state = JOB_STOPPED;
                job->exit_status = status_to_exit_code(status);
                job->notified = false;
                shell_trace(sh, "waitpid(%ld) -> STOPPED (signal %d)",
                            (long)pid, WSTOPSIG(status));
            } else if (WIFCONTINUED(status)) {
                job->state = JOB_RUNNING;
                shell_trace(sh, "waitpid(%ld) -> CONTINUED", (long)pid);
            } else if (WIFEXITED(status) || WIFSIGNALED(status)) {
                job->pid_done[k] = true;
                if (k == job->pid_count - 1) {
                    job->exit_status = status_to_exit_code(status);
                }
                if (WIFEXITED(status)) {
                    shell_trace(sh, "waitpid(%ld) -> EXITED status=%d",
                                (long)pid, WEXITSTATUS(status));
                } else {
                    shell_trace(sh, "waitpid(%ld) -> SIGNALED sig=%d",
                                (long)pid, WTERMSIG(status));
                }
                bool all_done = true;
                for (size_t m = 0; m < job->pid_count; m++) {
                    if (!job->pid_done[m]) {
                        all_done = false;
                        break;
                    }
                }
                if (all_done) {
                    job->state = JOB_DONE;
                    job->notified = false;
                }
            }
            return true;
        }
    }
    return false;
}

void jobs_reap(const ShellState *sh, bool print_notifications) {
    sigset_t prev;
    jobs_block_sigchld(&prev);
    g_sigchld_flag = 0;

    int status = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)) > 0) {
        update_job_with_pid(pid, status, sh);
    }

    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        Job *job = &g_jobs[i];
        if (job->id > 0 && job->state == JOB_DONE) {
            if (print_notifications && job->background && !job->notified) {
                printf("\n[%d] Done (%d)\t%s\n", job->id, job->exit_status, job->command);
                fflush(stdout);
                job->notified = true;
            }
            clear_job_slot(job);
        }
    }
    refresh_next_job_id();
    jobs_restore_sigmask(&prev);
}

static int wait_for_job_locked(ShellState *sh, Job *job) {
    int status = 0;
    while (job->state == JOB_RUNNING) {
        pid_t pid = waitpid(-1, &status, WUNTRACED);
        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        update_job_with_pid(pid, status, sh);
    }

    int code = job->exit_status;

    if (sh->interactive) {
        (void)tcsetpgrp(sh->shell_terminal, sh->shell_pgid);
        tcsetattr(sh->shell_terminal, TCSADRAIN, &sh->shell_tmodes);
    }

    if (job->state == JOB_STOPPED) {
        job->background = true;
        job->notified = true;
        printf("\n[%d] Stopped\t%s\n", job->id, job->command);
        fflush(stdout);
    } else if (job->state == JOB_DONE) {
        clear_job_slot(job);
        refresh_next_job_id();
    }

    return code;
}

int jobs_wait_foreground(ShellState *sh, int job_id) {
    sigset_t prev;
    jobs_block_sigchld(&prev);

    Job *job = jobs_find_by_id(job_id);
    if (!job) {
        jobs_restore_sigmask(&prev);
        return 0;
    }

    if (sh->interactive) {
        (void)tcsetpgrp(sh->shell_terminal, job->pgid);
    }

    int code = wait_for_job_locked(sh, job);
    jobs_restore_sigmask(&prev);
    return code;
}

int jobs_put_foreground(ShellState *sh, Job *job, bool send_sigcont) {
    if (!job) {
        return 1;
    }
    sigset_t prev;
    jobs_block_sigchld(&prev);

    job->background = false;
    job->state = JOB_RUNNING;

    if (sh->interactive) {
        (void)tcsetpgrp(sh->shell_terminal, job->pgid);
    }
    if (send_sigcont) {
        shell_trace(sh, "kill(-%ld, SIGCONT) -> resuming job [%d] in foreground",
                    (long)job->pgid, job->id);
        if (kill(-job->pgid, SIGCONT) < 0) {
            perror("os-shell: kill (SIGCONT)");
        }
    }

    int code = wait_for_job_locked(sh, job);
    jobs_restore_sigmask(&prev);
    return code;
}

int jobs_put_background(ShellState *sh, Job *job, bool send_sigcont) {
    if (!job) {
        return 1;
    }
    sigset_t prev;
    jobs_block_sigchld(&prev);

    job->background = true;
    job->state = JOB_RUNNING;
    if (send_sigcont) {
        shell_trace(sh, "kill(-%ld, SIGCONT) -> resuming job [%d] in background",
                    (long)job->pgid, job->id);
        if (kill(-job->pgid, SIGCONT) < 0) {
            perror("os-shell: kill (SIGCONT)");
            jobs_restore_sigmask(&prev);
            return 1;
        }
    }
    printf("[%d] %ld\t%s &\n", job->id, (long)job->pgid, job->command);
    fflush(stdout);

    jobs_restore_sigmask(&prev);
    return 0;
}

void jobs_print_all(void) {
    sigset_t prev;
    jobs_block_sigchld(&prev);
    int found = 0;
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        Job *job = &g_jobs[i];
        if (job->id == 0) {
            continue;
        }
        const char *state_str = "Running";
        if (job->state == JOB_STOPPED) {
            state_str = "Stopped";
        } else if (job->state == JOB_DONE) {
            state_str = "Done";
        }
        printf("[%d] %-8s (pgid %ld)\t%s\n",
               job->id, state_str, (long)job->pgid, job->command);
        found++;
    }
    if (!found) {
        printf("No active background or stopped jobs.\n");
    }
    jobs_restore_sigmask(&prev);
}

void jobs_cleanup(void) {
    for (int i = 0; i < OS_SHELL_MAX_JOBS; i++) {
        if (g_jobs[i].id > 0) {
            clear_job_slot(&g_jobs[i]);
        }
    }
    g_next_job_id = 1;
}
