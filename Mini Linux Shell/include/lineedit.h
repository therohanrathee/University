#ifndef LINEEDIT_H
#define LINEEDIT_H

#include "shell.h"
#include <stddef.h>

/**
 * Reads a line interactively using raw termios mode (with live syntax
 * highlighting, history navigation, ghost autosuggestions, and Tab completion).
 * Falls back automatically to getline() when stdin is not a TTY.
 * Returns heap-allocated NUL-terminated string, or NULL on EOF.
 */
char *lineedit_read(ShellState *sh, const char *prompt, size_t prompt_visible_len);

#endif /* LINEEDIT_H */
