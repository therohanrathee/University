#ifndef BUILTINS_H
#define BUILTINS_H

#include "shell.h"
#include <stdbool.h>
#include <stddef.h>

/* Returns true if name is handled internally by os-shell. */
bool is_builtin(const char *name);

/* Executes a built-in command and returns its exit status (0 = success). */
int run_builtin(ShellState *sh, int argc, char **argv);

/* Returns array of all built-in command names for highlighting and completion. */
const char *const *get_builtin_names(size_t *count);

#endif /* BUILTINS_H */
