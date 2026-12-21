#!/usr/bin/env bash
# Suite 08: Transpiler Classification (--dump-transpile), CLI Options, RC Loading & Exit Codes
set -uo pipefail

MPSH="${MPSH_BIN:?MPSH_BIN required}"
TMP_WORK="${TMP_WORK:?TMP_WORK required}"

PASSED=0
FAILED=0

ok() {
    local name="$1" cond="$2" detail="${3:-}"
    if [[ "$cond" == "1" ]]; then
        echo "  [PASS] $name"
        PASSED=$((PASSED + 1))
    else
        echo "  [FAIL] $name${detail:+ ($detail)}"
        FAILED=$((FAILED + 1))
    fi
}

eq() {
    local name="$1" actual="$2" expected="$3"
    if [[ "$actual" == "$expected" ]]; then
        ok "$name" 1
    else
        ok "$name" 0 "expected $(printf '%q' "$expected"), got $(printf '%q' "$actual")"
    fi
}

contains() {
    local name="$1" actual="$2" needle="$3"
    if [[ "$actual" == *"$needle"* ]]; then
        ok "$name" 1
    else
        ok "$name" 0 "expected $(printf '%q' "$needle") in $(printf '%q' "$actual")"
    fi
}

# 1. --dump-transpile fast-path & rewrite classification
contains "pure shell pipeline classified as [PURE_SHELL]" \
    "$("$MPSH" --dump-transpile "git status -s | head -n 5")" "[PURE_SHELL]"
contains "cd builtin classified as [PURE_SHELL]" \
    "$("$MPSH" --dump-transpile "cd ..")" "[PURE_SHELL]"
eq "whitespace/comment classified as [EMPTY]" \
    "$("$MPSH" --dump-transpile "   # comment only")" "[EMPTY]"
eq "pure Python statement passes straight through" \
    "$("$MPSH" --dump-transpile "nums = [x * 2 for x in range(5)]")" \
    "nums = [x * 2 for x in range(5)]"
contains "hybrid \$(cmd) rewrites to __sh_cap" \
    "$("$MPSH" --dump-transpile 'x = $(ls src)')" "__sh_cap("

# 2. --version, --help, -X heapsize, -DNAME=VAL, -DFLAG
contains "--version prints mpsh version banner" "$("$MPSH" --version)" "mpsh 0.2.0"
contains "--help prints usage summary" "$("$MPSH" --help)" "usage:"
eq "-DKEY=VAL and bare -DFLAG populate @.env" \
    "$("$MPSH" --no-rc -DENV_MODE=staging -DFEATURE_X -c 'print($ENV_MODE, $FEATURE_X)')" \
    "staging True"
eq "-X heapsize=4M boots and executes cleanly" \
    "$("$MPSH" --no-rc -X heapsize=4M -c 'print(21 * 2)')" "42"

# 3. Script execution with shebang, positional $ARGS / $ARG0..$ARG2, and sys.argv
cat > "$TMP_WORK/cli_script.xsh" <<'EOF'
#!/usr/bin/env mpsh
import sys
assert $ARG1 == "first" and $ARG2 == "second"
assert len($ARGS) == 3
assert sys.argv[1:] == ["first", "second"]
print("SCRIPT_ARGS_OK")
EOF
eq ".xsh script receives \$ARGS, \$ARG1..\$ARG2, and sys.argv" \
    "$("$MPSH" --no-rc "$TMP_WORK/cli_script.xsh" first second)" "SCRIPT_ARGS_OK"

# 4. Pure-shell fast-path quoting & escaping via -c
eq "pure-shell -c preserves empty quotes and escaped \$USER" \
    "$("$MPSH" --no-rc -c 'showcmd "" '\'''\'' \$USER "\$USER"')" \
    "['', '', '\$USER', '\$USER']"
eq "pure-shell -c expands \"\${VAR}_suffix\" inside double quotes" \
    "$("$MPSH" --no-rc -DPFX=hello -c 'echo "${PFX}_world"')" \
    "hello_world"

# 5. Exact process exit codes (shell exit, sys.exit, exception, pure-shell cmd, hybrid cmd, untaken branch)
"$MPSH" --no-rc -c 'exit 13'
eq "'exit 13' builtin exits with status 13" "$?" "13"

"$MPSH" --no-rc -c 'import sys; sys.exit(21)'
eq "'sys.exit(21)' exits with status 21" "$?" "21"

"$MPSH" --no-rc -c '1 / 0' 2>/dev/null
eq "uncaught ZeroDivisionError exits with status 1" "$?" "1"

"$MPSH" --no-rc -c 'sh -c "exit 6"'
eq "pure-shell -c propagates command exit status 6" "$?" "6"

"$MPSH" --no-rc -c 'sh -c @("exit 6")'
eq "hybrid -c propagates command exit status 6" "$?" "6"

"$MPSH" --no-rc <<'EOF'
if False:
    sh -c "exit 9"
EOF
eq "untaken 'if False:' shell branch exits with status 0" "$?" "0"

"$MPSH" --no-rc <<'EOF'
sh -c "exit 9"
x = 1 + 1
EOF
eq "script ending in Python statement after failed command exits 0" "$?" "0"

"$MPSH" --no-rc "$TMP_WORK/no_such_script.xsh" 2>/dev/null
eq "missing script file exits with status 2" "$?" "2"

# 6. Startup & RC Loading (~/.mpshrc, ~/.mpshrc.xsh, --no-rc, --rc, and error resilience)
RC_HOME="$TMP_WORK/rc_home_normal"
mkdir -p "$RC_HOME"
cat > "$RC_HOME/.mpshrc" <<'EOF'
$FROM_MPSHRC = "loaded_home_rc"
aliases["rc_greet"] = "echo RC_ALIAS_OK"
EOF

cat > "$TMP_WORK/check_rc.xsh" <<'EOF'
print("FROM_MPSHRC" in @.env)
EOF

eq "non-interactive -c does not load ~/.mpshrc" \
    "$(HOME="$RC_HOME" "$MPSH" -c 'print("FROM_MPSHRC" in @.env)')" "False"
eq "non-interactive script execution does not load ~/.mpshrc" \
    "$(HOME="$RC_HOME" "$MPSH" "$TMP_WORK/check_rc.xsh")" "False"
eq "non-interactive piped stdin does not load ~/.mpshrc" \
    "$(HOME="$RC_HOME" "$MPSH" <<< 'print("FROM_MPSHRC" in @.env)')" "False"

run_pty_rc_probe() {
    local home_dir="$1"
    shift
    HOME="$home_dir" MPSH_BIN="$MPSH" python3 - "$@" <<'PY'
import fcntl, os, pty, select, subprocess, sys, termios, time

mpsh = os.environ["MPSH_BIN"]
cmd_to_run = sys.argv[1]
extra_args = sys.argv[2:]

master, slave = pty.openpty()
def setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

proc = subprocess.Popen(
    [mpsh] + extra_args,
    stdin=slave, stdout=slave, stderr=slave,
    preexec_fn=setup, close_fds=True,
)
os.close(slave)

def drain_until(marker: bytes, timeout: float = 4.0) -> bytes:
    buf = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        r, _, _ = select.select([master], [], [], 0.03)
        if r:
            try:
                chunk = os.read(master, 4096)
                if not chunk:
                    break
                buf += chunk
                if marker in buf:
                    break
            except OSError:
                break
    return buf

PROMPT = b"@\x1b[0m "
boot_out = drain_until(PROMPT)
os.write(master, (cmd_to_run + "\r").encode())
cmd_out = drain_until(PROMPT)
os.write(master, b"\x04")
proc.wait(timeout=3.0)
os.close(master)
sys.stdout.write((boot_out + b"\n---CMD---\n" + cmd_out).decode("utf-8", "replace"))
PY
}

PTY_RC_NORMAL="$(run_pty_rc_probe "$RC_HOME" 'print($FROM_MPSHRC, $(rc_greet))')"
contains "interactive startup loads ~/.mpshrc env and aliases" "$PTY_RC_NORMAL" "loaded_home_rc"
contains "interactive startup executes alias defined in ~/.mpshrc" "$PTY_RC_NORMAL" "RC_ALIAS_OK"

PTY_NO_RC="$(run_pty_rc_probe "$RC_HOME" 'print("NO_RC_CHECK=" + str("FROM_MPSHRC" in @.env))' --no-rc)"
contains "interactive startup with --no-rc skips ~/.mpshrc" "$PTY_NO_RC" "NO_RC_CHECK=False"

RC_XSH_HOME="$TMP_WORK/rc_home_xsh"
mkdir -p "$RC_XSH_HOME"
cat > "$RC_XSH_HOME/.mpshrc.xsh" <<'EOF'
$FROM_MPSHRC_XSH = "xsh_fallback_ok"
EOF
PTY_RC_XSH="$(run_pty_rc_probe "$RC_XSH_HOME" 'print($FROM_MPSHRC_XSH)')"
contains "interactive startup falls back to ~/.mpshrc.xsh" "$PTY_RC_XSH" "xsh_fallback_ok"

cat > "$TMP_WORK/custom_rc.xsh" <<'EOF'
$CUSTOM_RC_VAR = "custom_rc_loaded"
EOF
eq "--rc <path> loads custom RC file for -c" \
    "$(HOME="$RC_HOME" "$MPSH" --rc "$TMP_WORK/custom_rc.xsh" -c 'print($CUSTOM_RC_VAR, "FROM_MPSHRC" in @.env)')" \
    "custom_rc_loaded False"
eq "--rc=<path> loads custom RC file" \
    "$(HOME="$RC_HOME" "$MPSH" --rc="$TMP_WORK/custom_rc.xsh" -c 'print($CUSTOM_RC_VAR)')" \
    "custom_rc_loaded"
PTY_CUSTOM_RC="$(run_pty_rc_probe "$RC_HOME" 'print($CUSTOM_RC_VAR, "FROM_MPSHRC" in @.env)' --rc "$TMP_WORK/custom_rc.xsh")"
contains "interactive --rc <path> overrides ~/.mpshrc" "$PTY_CUSTOM_RC" "custom_rc_loaded False"

# Runtime error inside ~/.mpshrc prints diagnostic and drops into working REPL
RC_RTERR_HOME="$TMP_WORK/rc_home_rterr"
mkdir -p "$RC_RTERR_HOME"
cat > "$RC_RTERR_HOME/.mpshrc" <<'EOF'
$SURVIVED_BEFORE_ERR = "before_boom"
1 / 0
$AFTER_ERR = "never_reached"
EOF
PTY_RC_RTERR="$(run_pty_rc_probe "$RC_RTERR_HOME" 'print("REPL_RTERR_OK", $SURVIVED_BEFORE_ERR, "AFTER_ERR" in @.env)')"
contains "runtime error in ~/.mpshrc prints ZeroDivisionError diagnostic" "$PTY_RC_RTERR" "ZeroDivisionError"
contains "runtime error in ~/.mpshrc still drops into working REPL" "$PTY_RC_RTERR" "REPL_RTERR_OK before_boom False"

# Syntax error inside ~/.mpshrc prints diagnostic and drops into working REPL
RC_SYNERR_HOME="$TMP_WORK/rc_home_synerr"
mkdir -p "$RC_SYNERR_HOME"
cat > "$RC_SYNERR_HOME/.mpshrc" <<'EOF'
def broken_rc_func(:
    pass
EOF
PTY_RC_SYNERR="$(run_pty_rc_probe "$RC_SYNERR_HOME" 'echo REPL_AFTER_SYNTAX_ERR_OK')"
contains "syntax error in ~/.mpshrc prints SyntaxError diagnostic" "$PTY_RC_SYNERR" "SyntaxError"
contains "syntax error in ~/.mpshrc still drops into working REPL" "$PTY_RC_SYNERR" "REPL_AFTER_SYNTAX_ERR_OK"

echo "__SUITE_SUMMARY__ $PASSED $FAILED"
[[ $FAILED -eq 0 ]]
