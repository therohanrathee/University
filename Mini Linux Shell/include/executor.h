#ifndef EXECUTOR_H
#define EXECUTOR_H

#include "parser.h"
#include "shell.h"
#include <stdbool.h>

/* Executes a parsed CommandList respecting ;, &&, ||, pipes, redirections, and &. */
int execute_command_list(ShellState *sh, const CommandList *list);

/* Convenience helper: tokenizes, parses, and executes a single raw command string. */
int execute_line(ShellState *sh, const char *line);

/* Checks whether a command exists as a built-in, executable path, or in $PATH. */
bool command_exists_in_path(const char *name);

/* Finds closest matching built-in or $PATH binary (Levenshtein <= 2), or NULL. Caller frees. */
char *suggest_similar_command(const char *typed);

/* Invalidates cached $PATH command index (called after export/unset PATH). */
void path_cache_invalidate(void);

/* Collects matching commands in built-ins + $PATH for autocomplete. Caller frees entries & array. */
char **collect_path_matches(const char *prefix, size_t *out_count);

#endif /* EXECUTOR_H */
