# os-shell — Mini Linux Shell (OS Capstone)

A lightweight, pure-C POSIX Linux shell built around kernel process & I/O system calls (`fork`, `execvp`, `waitpid`, `pipe`, `dup2`, `open`, `chdir`, `sigaction`, `tcsetpgrp`, `termios`), enhanced with modern developer ergonomics.

## Features

### Core & Advanced OS Mechanics
- **Built-in Commands:** `cd` (`~`, `-`, `$PWD`/`$OLDPWD`), `pwd`, `echo`, `export`, `unset`, `env`, `history`, `jobs`, `fg`, `bg`, `kill`, `clear`, `help`, `exit`
- **External Process Execution:** Any Linux/Unix binary in `$PATH` via `fork()` + `execvp()` + `waitpid()`
- **Background Execution (`&`) & Job Control:** Non-blocking background tasks (`[job_id] pid`), zombie-free async reaping via `SIGCHLD`, plus full `Ctrl+Z` / `jobs` / `fg` / `bg` process-group control
- **Arbitrary Multi-Stage Pipelines (`|`):** `cmd1 | cmd2 | cmd3 | ...` with zero leaked file descriptors
- **Complete Redirections:** `<`, `>`, `>>`, `2>`, `2>>`, `2>&1`, `&>` (including redirection on built-ins)
- **Quoting, Expansion & Chaining:** `'single'`, `"double"`, `\`, `~`, `$VAR`, `$?`, `$$`, plus `;`, `&&`, `||`

### "Extra & Better Than Bash" Highlights
- **Live Syntax Highlighting (`termios` raw mode):** Valid commands highlight **green**, built-ins **cyan**, invalid commands **red** *as you type*
- **Ghost History Autosuggestions:** Faint inline history suggestions accepted with `Right Arrow` or `Ctrl+E`
- **Tab Autocompletion:** Completes built-ins, `$PATH` executables, and file/directory paths
- **Live Kernel Syscall Trace Mode (`trace on` / `-t`):** Prints real-time `[OS-TRACE]` diagnostics for `pipe()`, `fork()`, `dup2()`, `open()`, `execvp()`, and `waitpid()`
- **Execution Benchmarking (`bench on` / `-b`):** Prints wall-clock, user CPU, and kernel sys CPU timings via `clock_gettime` and `getrusage`
- **`sysinfo` Telemetry Built-in:** Inspects OS/Kernel, CPU cores, RAM, Shell PID/PGID, active jobs, and live open file descriptors (`/proc/self/fd` on Linux, `/dev/fd` on macOS)
- **Smart Typo Correction & Auto-CD:** Suggests `"did you mean 'mkdir'?"` using edit distance and supports typing a folder path directly to `cd` into it

## Architecture

```text
Makefile
include/
  shell.h       # ShellState, trace & history APIs
  lexer.h       # Quote-aware tokenizer definitions
  parser.h      # Command, Redirection, Pipeline, CommandList AST
  jobs.h        # Process groups, SIGINT/SIGTSTP/SIGCHLD & job table
  executor.h    # Pipeline execution, FD plumbing, $PATH cache, typo hints
  builtins.h    # Built-in command dispatcher
  lineedit.h    # Raw termios line editor interface
src/
  main.c        # CLI flags, history persistence, prompt builder, REPL
  lexer.c       # Tokenizer
  parser.c      # Parser & quote/variable expansion
  jobs.c        # Signal handlers, job control & reaping
  executor.c    # Process creation, pipes, redirections & timing
  builtins.c    # Built-ins & sysinfo telemetry
  lineedit.c    # Syntax highlighting, autosuggestions & Tab completion
tests/
  test_shell.sh # Automated integration test suite
```

## Build & Run (macOS & Kali Linux)

```bash
# Build
make

# Launch interactively
./os-shell

# Launch with live kernel syscall tracing enabled
./os-shell --trace

# Run automated integration tests
make test

# Build with AddressSanitizer + UndefinedBehaviorSanitizer
make asan && ./os-shell -c "ls | wc -l"
```

### Verification on Kali Linux VM
Copy this folder to your Kali Linux VM and run:

```bash
make clean && make test
make valgrind   # Verifies 0 memory leaks and 0 leaked file descriptors
strace -f ./os-shell -c "ls | wc -l"
```
