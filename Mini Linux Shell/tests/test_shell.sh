#!/usr/bin/env bash
set -u

SHELL_BIN="${1:-./os-shell}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

assert_eq() {
    local name="$1"
    local expected="$2"
    local actual="$3"
    if [ "$expected" = "$actual" ]; then
        printf "  [PASS] %s\n" "$name"
        PASS=$((PASS + 1))
    else
        printf "  [FAIL] %s\n    expected: [%s]\n    actual:   [%s]\n" "$name" "$expected" "$actual"
        FAIL=$((FAIL + 1))
    fi
}

echo "Running os-shell test suite against: $SHELL_BIN"

# 1. Basic echo & quoting
out=$("$SHELL_BIN" -c 'echo hello world')
assert_eq "basic echo" "hello world" "$out"

out=$("$SHELL_BIN" -c 'echo "a | b > c"')
assert_eq "quoted operators ignored" "a | b > c" "$out"

out=$("$SHELL_BIN" -c "echo '\$HOME'")
assert_eq "single quotes prevent expansion" '$HOME' "$out"

out=$("$SHELL_BIN" -c 'export TEST_VAR=OS_ROCKS && echo "$TEST_VAR"')
assert_eq "export and double-quote expansion" "OS_ROCKS" "$out"

# 2. Built-in pwd, cd, mkdir, ls, cat
out=$("$SHELL_BIN" -c "cd $TMP_DIR && mkdir sub && cd sub && pwd")
expected_sub="$(cd "$TMP_DIR" && mkdir -p sub && cd sub && pwd -P)"
actual_sub="$(cd "$out" 2>/dev/null && pwd -P || echo "$out")"
assert_eq "mkdir and cd/pwd" "$expected_sub" "$actual_sub"

# 3. Redirections (<, >, >>, 2>, 2>&1, &>)
out=$("$SHELL_BIN" -c "echo line1 > $TMP_DIR/f.txt && echo line2 >> $TMP_DIR/f.txt && cat < $TMP_DIR/f.txt")
assert_eq "stdout > >> and stdin <" $'line1\nline2' "$out"

out=$("$SHELL_BIN" -c "ls $TMP_DIR/does_not_exist 2> $TMP_DIR/err.txt; wc -l < $TMP_DIR/err.txt" | tr -d ' ')
assert_eq "stderr redirection 2>" "1" "$out"

out=$("$SHELL_BIN" -c "ls $TMP_DIR/does_not_exist > $TMP_DIR/both.txt 2>&1; grep -c does_not_exist $TMP_DIR/both.txt")
assert_eq "stderr to stdout 2>&1" "1" "$out"

# 4. Multi-stage pipes
out=$("$SHELL_BIN" -c "printf 'banana\napple\ncherry\napple\n' | sort | uniq | wc -l" | tr -d ' ')
assert_eq "4-stage pipeline" "3" "$out"

out=$("$SHELL_BIN" -c "echo alpha beta gamma | tr ' ' '\n' | grep beta")
assert_eq "builtin piped to external" "beta" "$out"

# 5. Conditional chaining (&&, ||, ;) and $?
out=$("$SHELL_BIN" -c 'false && echo BAD || echo GOOD')
assert_eq "&& and || short-circuit" "GOOD" "$out"

out=$("$SHELL_BIN" -c 'true || echo BAD && echo OK')
assert_eq "left-to-right || then &&" "OK" "$out"

out=$("$SHELL_BIN" -c 'false; echo $?')
assert_eq "exit status variable \$?" "1" "$out"

# 6. Background execution & exit cleanup (no hang, no failure)
out=$("$SHELL_BIN" -c 'sleep 0.1 & echo started')
assert_eq "background & launches without blocking" "1" "$(printf '%s\n' "$out" | grep -c started)"

# 7. Typo suggestion & non-zero exit code 127
err=$("$SHELL_BIN" -c 'mkdri' 2>&1 >/dev/null; echo "EXIT:$?")
assert_eq "typo suggestion suggests mkdir" "1" "$(printf '%s\n' "$err" | grep -c 'mkdir')"
assert_eq "missing command exits 127" "1" "$(printf '%s\n' "$err" | grep -c 'EXIT:127')"

# 8. Auto-cd into directory
out=$("$SHELL_BIN" -c "$TMP_DIR && pwd" 2>/dev/null)
expected_tmp="$(cd "$TMP_DIR" && pwd -P)"
actual_tmp="$(cd "$out" 2>/dev/null && pwd -P || echo "$out")"
assert_eq "auto-cd into directory" "$expected_tmp" "$actual_tmp"

# 9. Trace mode output
err=$("$SHELL_BIN" -t -c 'echo hi | cat' 2>&1 >/dev/null)
assert_eq "trace mode logs pipe() and fork()" "1" "$(printf '%s\n' "$err" | grep -c '\[OS-TRACE\] pipe()')"

# 10. Non-interactive script piping via stdin
out=$(printf "pwd\necho piped_ok\nexit 0\n" | "$SHELL_BIN" | tail -n 1)
assert_eq "stdin piped script mode" "piped_ok" "$out"

# 11. Combined &> redirection & cd -
out=$("$SHELL_BIN" -c "ls $TMP_DIR/missing &> $TMP_DIR/all.txt; grep -c missing $TMP_DIR/all.txt")
assert_eq "combined &> redirection" "1" "$out"

out=$("$SHELL_BIN" -c "cd $TMP_DIR && cd / && cd - >/dev/null && pwd")
assert_eq "cd - restores OLDPWD" "$expected_tmp" "$out"

# 12. Background job finishes & gets reaped cleanly
out=$(printf "sleep 0.1 &\nsleep 0.3\njobs\nexit 0\n" | "$SHELL_BIN")
assert_eq "background job reaped with no lingering jobs" "1" "$(printf '%s\n' "$out" | grep -c 'No active background or stopped jobs')"

# 13. sysinfo telemetry reports open FDs cleanly
out=$("$SHELL_BIN" -c "sysinfo")
assert_eq "sysinfo reports Open Shell FDs" "1" "$(printf '%s\n' "$out" | grep -c 'Open Shell FDs:')"

echo ""
echo "Results: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
