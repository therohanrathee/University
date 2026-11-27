#include "builtins.h"
#include "executor.h"
#include "jobs.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

extern char **environ;

static const char *const kBuiltinNames[] = {
    "cd", "pwd", "echo", "export", "unset", "env",
    "history", "jobs", "fg", "bg", "kill",
    "trace", "bench", "sysinfo", "clear", "help", "exit"
};

const char *const *get_builtin_names(size_t *count) {
    if (count) {
        *count = sizeof(kBuiltinNames) / sizeof(kBuiltinNames[0]);
    }
    return kBuiltinNames;
}

bool is_builtin(const char *name) {
    if (!name) {
        return false;
    }
    size_t n = sizeof(kBuiltinNames) / sizeof(kBuiltinNames[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(name, kBuiltinNames[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* ---------------- Individual Built-ins ---------------- */

static int builtin_cd(ShellState *sh, int argc, char **argv) {
    (void)sh;
    const char *target = NULL;
    bool print_dir = false;

    if (argc < 2 || strcmp(argv[1], "~") == 0) {
        target = getenv("HOME");
        if (!target) {
            fprintf(stderr, "os-shell: cd: HOME not set\n");
            return 1;
        }
    } else if (strcmp(argv[1], "-") == 0) {
        target = getenv("OLDPWD");
        if (!target) {
            fprintf(stderr, "os-shell: cd: OLDPWD not set\n");
            return 1;
        }
        print_dir = true;
    } else {
        target = argv[1];
    }

    char old_cwd[1024];
    if (!getcwd(old_cwd, sizeof(old_cwd))) {
        old_cwd[0] = '\0';
    }

    if (chdir(target) != 0) {
        fprintf(stderr, "os-shell: cd: %s: %s\n", target, strerror(errno));
        return 1;
    }

    if (old_cwd[0] != '\0') {
        setenv("OLDPWD", old_cwd, 1);
    }

    char new_cwd[1024];
    if (getcwd(new_cwd, sizeof(new_cwd))) {
        setenv("PWD", new_cwd, 1);
        if (print_dir) {
            printf("%s\n", new_cwd);
        }
    }
    return 0;
}

static int builtin_pwd(void) {
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd))) {
        printf("%s\n", cwd);
        return 0;
    }
    const char *env_pwd = getenv("PWD");
    if (env_pwd) {
        printf("%s\n", env_pwd);
        return 0;
    }
    perror("os-shell: pwd");
    return 1;
}

static int builtin_echo(int argc, char **argv) {
    int i = 1;
    bool newline = true;
    if (i < argc && strcmp(argv[i], "-n") == 0) {
        newline = false;
        i++;
    }
    for (; i < argc; i++) {
        fputs(argv[i], stdout);
        if (i + 1 < argc) {
            putchar(' ');
        }
    }
    if (newline) {
        putchar('\n');
    }
    return 0;
}

static int cmp_env_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int builtin_export(int argc, char **argv) {
    if (argc == 1) {
        size_t count = 0;
        while (environ && environ[count]) {
            count++;
        }
        if (count == 0) {
            return 0;
        }
        char **copy = xmalloc(count * sizeof(char *));
        for (size_t i = 0; i < count; i++) {
            copy[i] = environ[i];
        }
        qsort(copy, count, sizeof(char *), cmp_env_str);
        for (size_t i = 0; i < count; i++) {
            printf("export %s\n", copy[i]);
        }
        free(copy);
        return 0;
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq || eq == argv[i]) {
            fprintf(stderr, "os-shell: export: usage: export KEY=VALUE (got '%s')\n", argv[i]);
            status = 1;
            continue;
        }
        size_t klen = (size_t)(eq - argv[i]);
        char *key = xmalloc(klen + 1);
        memcpy(key, argv[i], klen);
        key[klen] = '\0';
        const char *val = eq + 1;

        if (setenv(key, val, 1) != 0) {
            perror("os-shell: export");
            status = 1;
        } else if (strcmp(key, "PATH") == 0) {
            path_cache_invalidate();
        }
        free(key);
    }
    return status;
}

static int builtin_unset(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "os-shell: unset: usage: unset VAR...\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        unsetenv(argv[i]);
        if (strcmp(argv[i], "PATH") == 0) {
            path_cache_invalidate();
        }
    }
    return 0;
}

static int builtin_env(void) {
    for (size_t i = 0; environ && environ[i]; i++) {
        printf("%s\n", environ[i]);
    }
    return 0;
}

static int builtin_history(ShellState *sh, int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "-c") == 0) {
        for (int i = 0; i < sh->history_count; i++) {
            free(sh->history[i]);
            sh->history[i] = NULL;
        }
        sh->history_count = 0;
        shell_history_save(sh);
        printf("History cleared.\n");
        return 0;
    }

    const char *filter = (argc >= 2) ? argv[1] : NULL;
    for (int i = 0; i < sh->history_count; i++) {
        if (!filter || strstr(sh->history[i], filter) != NULL) {
            printf(" %4d  %s\n", i + 1, sh->history[i]);
        }
    }
    return 0;
}

static Job *resolve_job_arg(const char *arg, const char *cmd_name) {
    if (!arg) {
        Job *j = jobs_find_latest();
        if (!j) {
            fprintf(stderr, "os-shell: %s: no current job\n", cmd_name);
        }
        return j;
    }
    const char *num = (arg[0] == '%') ? arg + 1 : arg;
    char *end = NULL;
    long id = strtol(num, &end, 10);
    if (*num == '\0' || *end != '\0' || id <= 0) {
        fprintf(stderr, "os-shell: %s: invalid job specification '%s'\n", cmd_name, arg);
        return NULL;
    }
    Job *j = jobs_find_by_id((int)id);
    if (!j) {
        fprintf(stderr, "os-shell: %s: %%%ld: no such job\n", cmd_name, id);
    }
    return j;
}

static int builtin_jobs(ShellState *sh) {
    jobs_reap(sh, false);
    jobs_print_all();
    return 0;
}

static int builtin_fg(ShellState *sh, int argc, char **argv) {
    jobs_reap(sh, false);
    Job *job = resolve_job_arg(argc >= 2 ? argv[1] : NULL, "fg");
    if (!job) {
        return 1;
    }
    printf("%s\n", job->command);
    fflush(stdout);
    return jobs_put_foreground(sh, job, true);
}

static int builtin_bg(ShellState *sh, int argc, char **argv) {
    jobs_reap(sh, false);
    Job *job = resolve_job_arg(argc >= 2 ? argv[1] : NULL, "bg");
    if (!job) {
        return 1;
    }
    return jobs_put_background(sh, job, true);
}

static int parse_signal_spec(const char *spec) {
    if (!spec || spec[0] != '-') {
        return -1;
    }
    const char *s = spec + 1;
    if (isdigit((unsigned char)s[0])) {
        char *end = NULL;
        long sig = strtol(s, &end, 10);
        return (*end == '\0' && sig > 0 && sig < 64) ? (int)sig : -1;
    }
    if (strncmp(s, "SIG", 3) == 0) {
        s += 3;
    }
    if (strcmp(s, "TERM") == 0) return SIGTERM;
    if (strcmp(s, "KILL") == 0) return SIGKILL;
    if (strcmp(s, "INT") == 0)  return SIGINT;
    if (strcmp(s, "STOP") == 0) return SIGSTOP;
    if (strcmp(s, "CONT") == 0) return SIGCONT;
    if (strcmp(s, "HUP") == 0)  return SIGHUP;
    if (strcmp(s, "QUIT") == 0) return SIGQUIT;
    return -1;
}

static int builtin_kill(ShellState *sh, int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "os-shell: kill: usage: kill [-SIG] <pid | %%jobid>...\n");
        return 1;
    }
    int sig = SIGTERM;
    int idx = 1;
    if (argv[1][0] == '-' && argv[1][1] != '\0') {
        sig = parse_signal_spec(argv[1]);
        if (sig < 0) {
            fprintf(stderr, "os-shell: kill: unknown signal '%s'\n", argv[1]);
            return 1;
        }
        idx = 2;
    }
    if (idx >= argc) {
        fprintf(stderr, "os-shell: kill: missing pid or %%jobid\n");
        return 1;
    }

    int status = 0;
    for (; idx < argc; idx++) {
        if (argv[idx][0] == '%') {
            Job *job = resolve_job_arg(argv[idx], "kill");
            if (!job) {
                status = 1;
                continue;
            }
            shell_trace(sh, "kill(-%ld, %d) for job [%d]", (long)job->pgid, sig, job->id);
            if (kill(-job->pgid, sig) != 0) {
                perror("os-shell: kill");
                status = 1;
            }
        } else {
            char *end = NULL;
            long pid = strtol(argv[idx], &end, 10);
            if (*argv[idx] == '\0' || *end != '\0') {
                fprintf(stderr, "os-shell: kill: invalid pid '%s'\n", argv[idx]);
                status = 1;
                continue;
            }
            shell_trace(sh, "kill(%ld, %d)", pid, sig);
            if (kill((pid_t)pid, sig) != 0) {
                perror("os-shell: kill");
                status = 1;
            }
        }
    }
    return status;
}

static int builtin_toggle(const char *name, bool *flag, int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        printf("%s mode is currently \x1b[1m%s\x1b[0m (usage: %s on|off)\n",
               name, *flag ? "\x1b[32mON" : "\x1b[33mOFF", name);
        return 0;
    }
    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0) {
        *flag = true;
        printf("%s mode enabled.\n", name);
        return 0;
    }
    if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "0") == 0) {
        *flag = false;
        printf("%s mode disabled.\n", name);
        return 0;
    }
    fprintf(stderr, "os-shell: %s: expected 'on' or 'off'\n", name);
    return 1;
}

static int count_open_fds(char *buf, size_t buf_sz) {
#ifdef __linux__
    const char *fd_dir = "/proc/self/fd";
#else
    const char *fd_dir = "/dev/fd";
#endif
    DIR *dp = opendir(fd_dir);
    if (!dp) {
        snprintf(buf, buf_sz, "unavailable");
        return -1;
    }
    int self_fd = dirfd(dp);
    int count = 0;
    size_t pos = 0;
    buf[0] = '\0';

    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        int fd = atoi(ent->d_name);
        if (fd == self_fd) {
            continue;
        }
        /* Verify FD is valid on Darwin /dev/fd. */
        if (fcntl(fd, F_GETFD) == -1) {
            continue;
        }
        count++;
        if (pos + 16 < buf_sz) {
            pos += (size_t)snprintf(buf + pos, buf_sz - pos, "%s%d",
                                    (count > 1) ? ", " : "", fd);
        }
    }
    closedir(dp);
    return count;
}

static int builtin_sysinfo(ShellState *sh) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    uname(&u);

    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    char cwd[1024];
    if (!getcwd(cwd, sizeof(cwd))) {
        snprintf(cwd, sizeof(cwd), "?");
    }

    char fd_list[256];
    int fd_count = count_open_fds(fd_list, sizeof(fd_list));

    printf("\x1b[1;36m=== os-shell System & Process Telemetry ===\x1b[0m\n");
    printf("  Shell Version : %s v%s\n", OS_SHELL_NAME, OS_SHELL_VERSION);
    printf("  OS / Kernel   : %s %s (%s)\n", u.sysname, u.release, u.machine);
    printf("  Hostname      : %s\n", u.nodename);
    printf("  CPU Cores     : %ld online\n", cpus);

#ifdef __APPLE__
    uint64_t mem_bytes = 0;
    size_t len = sizeof(mem_bytes);
    if (sysctlbyname("hw.memsize", &mem_bytes, &len, NULL, 0) == 0) {
        printf("  Physical RAM  : %.2f GB\n", (double)mem_bytes / (1024.0 * 1024.0 * 1024.0));
    }
#elif defined(__linux__)
    FILE *fp = fopen("/proc/meminfo", "r");
    if (fp) {
        char line[256];
        long mem_total_kb = 0, mem_avail_kb = 0;
        while (fgets(line, sizeof(line), fp)) {
            if (sscanf(line, "MemTotal: %ld kB", &mem_total_kb) == 1) continue;
            if (sscanf(line, "MemAvailable: %ld kB", &mem_avail_kb) == 1) continue;
        }
        fclose(fp);
        if (mem_total_kb > 0) {
            printf("  Memory (RAM)  : %.2f GB available / %.2f GB total\n",
                   (double)mem_avail_kb / (1024.0 * 1024.0),
                   (double)mem_total_kb / (1024.0 * 1024.0));
        }
    }
#endif

    printf("  Shell PID/PGID: %ld / %ld (interactive=%s)\n",
           (long)getpid(), (long)getpgrp(), sh->interactive ? "yes" : "no");
    printf("  Working Dir   : %s\n", cwd);
    printf("  Active Jobs   : %d\n", jobs_count_active());
    printf("  History Items : %d / %d\n", sh->history_count, OS_SHELL_MAX_HISTORY);
    printf("  Trace / Bench : trace=%s, bench=%s\n",
           sh->trace_mode ? "ON" : "OFF", sh->bench_mode ? "ON" : "OFF");
    if (fd_count >= 0) {
        printf("  Open Shell FDs: %d [%s]\n", fd_count, fd_list);
    }
    return 0;
}

static int builtin_clear(void) {
    printf("\x1b[2J\x1b[H");
    fflush(stdout);
    return 0;
}

static int builtin_help(void) {
    printf("\x1b[1;36mos-shell v%s\x1b[0m — Operating Systems Capstone Linux Shell\n\n",
           OS_SHELL_VERSION);
    printf("\x1b[1mBuilt-in Commands:\x1b[0m\n");
    printf("  cd [dir|-|~]          Change working directory (updates PWD/OLDPWD)\n");
    printf("  pwd                   Print current working directory\n");
    printf("  echo [-n] [args...]   Print text with quote and $VAR expansion\n");
    printf("  export [KEY=VAL]      Set or inspect environment variables\n");
    printf("  unset VAR             Remove an environment variable\n");
    printf("  env                   List all environment variables\n");
    printf("  history [str | -c]    Show/filter command history, or clear (-c)\n");
    printf("  jobs / fg / bg        Manage background and Ctrl+Z stopped jobs\n");
    printf("  kill [-SIG] pid|%%id   Send signal to a PID or job ID\n");
    printf("  trace on|off          Live kernel syscall diagnostics (fork/pipe/dup2/wait)\n");
    printf("  bench on|off          Display wall/user/sys execution timings per command\n");
    printf("  sysinfo               Show OS telemetry and open file descriptor check\n");
    printf("  clear / help / exit   Screen clear, this help, or exit shell\n\n");
    printf("\x1b[1mOperators & Shell Extras:\x1b[0m\n");
    printf("  |                     Arbitrary multi-stage pipelines (cmd1 | cmd2 | cmd3)\n");
    printf("  <, >, >>, 2>, 2>&1    File descriptor I/O redirections (&> redirects both)\n");
    printf("  &, ;, &&, ||          Background execution and conditional chaining\n");
    printf("  !! / !n               Re-run previous command or history entry #n\n");
    printf("  Live Highlights       Valid commands glow green; unknown commands glow red\n");
    printf("  Smart Extras          Ghost autosuggestions (Right Arrow), Tab completion, auto-cd\n");
    return 0;
}

static int builtin_exit(ShellState *sh, int argc, char **argv) {
    int code = sh->last_status;
    if (argc >= 2) {
        char *end = NULL;
        long val = strtol(argv[1], &end, 10);
        if (*argv[1] == '\0' || *end != '\0') {
            fprintf(stderr, "os-shell: exit: numeric argument required: '%s'\n", argv[1]);
            code = 2;
        } else {
            code = (int)(val & 0xFF);
        }
    }
    sh->running = false;
    return code;
}

int run_builtin(ShellState *sh, int argc, char **argv) {
    if (argc <= 0 || !argv || !argv[0]) {
        return 0;
    }
    const char *cmd = argv[0];

    if (strcmp(cmd, "cd") == 0)      return builtin_cd(sh, argc, argv);
    if (strcmp(cmd, "pwd") == 0)     return builtin_pwd();
    if (strcmp(cmd, "echo") == 0)    return builtin_echo(argc, argv);
    if (strcmp(cmd, "export") == 0)  return builtin_export(argc, argv);
    if (strcmp(cmd, "unset") == 0)   return builtin_unset(argc, argv);
    if (strcmp(cmd, "env") == 0)     return builtin_env();
    if (strcmp(cmd, "history") == 0) return builtin_history(sh, argc, argv);
    if (strcmp(cmd, "jobs") == 0)    return builtin_jobs(sh);
    if (strcmp(cmd, "fg") == 0)      return builtin_fg(sh, argc, argv);
    if (strcmp(cmd, "bg") == 0)      return builtin_bg(sh, argc, argv);
    if (strcmp(cmd, "kill") == 0)    return builtin_kill(sh, argc, argv);
    if (strcmp(cmd, "trace") == 0)   return builtin_toggle("trace", &sh->trace_mode, argc, argv);
    if (strcmp(cmd, "bench") == 0)   return builtin_toggle("bench", &sh->bench_mode, argc, argv);
    if (strcmp(cmd, "sysinfo") == 0) return builtin_sysinfo(sh);
    if (strcmp(cmd, "clear") == 0)   return builtin_clear();
    if (strcmp(cmd, "help") == 0)    return builtin_help();
    if (strcmp(cmd, "exit") == 0)    return builtin_exit(sh, argc, argv);

    return 127;
}
