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
contains "--version prints mpsh version banner" "$("$MPSH" --version)" "mpsh 0.1.0"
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

echo "__SUITE_SUMMARY__ $PASSED $FAILED"
[[ $FAILED -eq 0 ]]
