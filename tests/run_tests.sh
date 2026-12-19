#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MPSH="$ROOT_DIR/mpsh"

if [[ ! -x "$MPSH" ]]; then
    echo "ERROR: $MPSH binary not found or not executable" >&2
    exit 1
fi

PASS=0
FAIL=0

assert_eq() {
    local name="$1"
    local actual="$2"
    local expected="$3"
    if [[ "$actual" == "$expected" ]]; then
        echo "  [PASS] $name"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] $name"
        echo "         expected: $(printf '%q' "$expected")"
        echo "         actual:   $(printf '%q' "$actual")"
        FAIL=$((FAIL + 1))
    fi
}

assert_contains() {
    local name="$1"
    local actual="$2"
    local needle="$3"
    if [[ "$actual" == *"$needle"* ]]; then
        echo "  [PASS] $name"
        PASS=$((PASS + 1))
    else
        echo "  [FAIL] $name"
        echo "         expected substring: $(printf '%q' "$needle")"
        echo "         actual:             $(printf '%q' "$actual")"
        FAIL=$((FAIL + 1))
    fi
}

TMP_WORK="$(mktemp -d)"
trap 'rm -rf "$TMP_WORK"' EXIT

echo "=== 1. Architecture & Fast-Path Classification ==="
assert_contains "pure shell bypasses Python compiler" \
    "$("$MPSH" --dump-transpile "git status -s | head -n 5")" \
    "[PURE_SHELL]"

assert_contains "cd builtin takes pure shell fast-path" \
    "$("$MPSH" --dump-transpile "cd ..")" \
    "[PURE_SHELL]"

assert_eq "pure python passes straight through" \
    "$("$MPSH" --dump-transpile "a = list(range(1, 5))")" \
    "a = list(range(1, 5))"

echo "=== 2. C Scope Lookup Disambiguation (ls -l vs ls = 10; ls - 5) ==="
OUT="$("$MPSH" --no-rc <<'EOF'
# Before defining ls in Python, ls runs as a shell command
r1 = $(ls -d /tmp)
print("CMD:", r1)
# Once ls is defined as a Python variable, ls - 3 evaluates as Python math!
ls = 10
l = 3
print("MATH:", ls - l)
EOF
)"
assert_eq "ls command vs ls Python variable math" "$OUT" $'CMD: /tmp\nMATH: 7'

OUT="$("$MPSH" --no-rc -c 'id $(whoami)')"
assert_contains "Python builtin name id with subproc arg dispatches to /usr/bin/id" "$OUT" "uid="

echo "=== 3. Subprocess Operators: \$(), !(), ![], \$[], @\$() ==="
OUT="$("$MPSH" --no-rc <<'EOF'
# $(cmd) single line vs multiline & decorators
s1 = $(echo hello)
assert s1 == "hello", f"got {s1!r}"
s2 = $(printf "line1\nline2\n")
assert s2 == "line1\nline2\n", f"got {s2!r}"
lines = $(@lines printf "a\nb\nc\n")
assert lines == ["a", "b", "c"], f"got {lines!r}"
j = $(@json echo '{"answer": 42, "ok": true}')
assert j["answer"] == 42 and j["ok"] is True
assert $(echo @(b'bytes!')) == "bytes!"

# !(cmd) CommandPipeline casting, non-blocking, iteration, stderr
p_ok = !(echo 1)
p_fail = !(nonexistent_cmd_xyz_123)
assert bool(p_ok) is True
assert bool(p_fail) is False
assert int(p_ok) == 0
assert p_ok == 0
assert !(printf "exact") == "exact"
assert str(p_ok) == "1"
assert p_ok.raw_out == b"1\n"

p_err = !(sh -c "echo out_msg; echo err_msg >&2; exit 3")
assert p_err.out == "out_msg"
assert p_err.err == "err_msg\n"
assert p_err.rtn == 3

it_lines = [ln.strip() for ln in !(printf "first\nsecond\n")]
assert it_lines == ["first", "second"], f"got {it_lines!r}"

# ![cmd] with walrus & $XONSH_CAPTURE_ALWAYS
$XONSH_CAPTURE_ALWAYS = True
if r := ![echo streamed_and_captured]:
    assert r.returncode == 0
    assert r.out == "streamed_and_captured"
$XONSH_CAPTURE_ALWAYS = False

# $[cmd] returns None
ret = $[true]
assert ret is None

# @$(cmd) quote-aware token injection
inj = $(showcmd @$(printf 'one "two words" three\n'))
assert inj == "['one', 'two words', 'three']", f"got {inj!r}"
print("SUBPROC_OK")
EOF
)"
assert_eq "all 5 subprocess operators pass" "$OUT" $'streamed_and_captured\nSUBPROC_OK'

echo "=== 4. Environment (@.env, \$VAR, \${expr}, swap, DELETE_VAR, PATH list) ==="
OUT="$("$MPSH" --no-rc -DCLI_FLAG=from_cli <<'EOF'
assert $CLI_FLAG == "from_cli"
$USER = "snail"
k = "USER"
assert k in ${...}
assert k in @.env
assert ${"U" + "SER"} == "snail"

# Walrus on env var
val = ($WAKKA := 42)
assert val == 42 and $WAKKA == 42

# Typed env vars & list splicing in subprocess
$MY_LIST = ["x", "y"]
$MY_NUM = 99
assert $(showcmd $MY_NUM $MY_LIST) == "['99', 'x', 'y']"

# $PATH as list
assert isinstance($PATH, list)
orig_len = len($PATH)
$PATH.append("/custom/test/bin")
assert len($PATH) == orig_len + 1
assert "/custom/test/bin" in $(sh -c 'echo "$PATH"')

# @.env.swap & @.env.DELETE_VAR
$TEMP_KEEP = "original"
$TO_MASK = "secret"
with @.env.swap(TEMP_KEEP="swapped", TO_MASK=@.env.DELETE_VAR):
    assert $TEMP_KEEP == "swapped"
    assert "TO_MASK" not in @.env
    assert $(sh -c 'echo "${TEMP_KEEP}:${TO_MASK:-unset}"') == "swapped:unset"
assert $TEMP_KEEP == "original"
assert $TO_MASK == "secret"

# Inline per-command env override & DELETE_VAR
inline_out = $($FOO='bar' $TO_MASK=@.env.DELETE_VAR sh -c 'echo "$FOO:${TO_MASK:-gone}"')
assert inline_out == "bar:gone", f"got {inline_out!r}"
assert $TO_MASK == "secret"

# Callable / dynamic __str__ object in env
class CounterEnv:
    def __init__(self):
        self.n = 0
    def __str__(self):
        self.n += 1
        return f"cnt_{self.n}"

$DYN = CounterEnv()
v1 = $(echo $DYN)
v2 = $(echo $DYN)
assert v1 == "cnt_1" and v2 != v1 and v2.startswith("cnt_")

del $WAKKA
assert "WAKKA" not in @.env
print("ENV_OK")
EOF
)"
assert_eq "environment features pass" "$OUT" "ENV_OK"

echo "=== 5. Hybrid Blocks, Splicing, Outer-Product, F-Strings, @.imp ==="
OUT="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
cd $TMP_WORK
mkdir -p parts
for n in range(3):
    printf "item_%d" @(n) > @(f"parts/part_{n}.txt")

files = sorted(@.imp.os.listdir("parts"))
assert files == ["part_0.txt", "part_1.txt", "part_2.txt"], f"got {files!r}"
assert $(cat parts/part_2.txt) == "item_2"

# Generator, tuple, None, and outer-product splicing
assert $(showcmd @(i*i for i in range(4))) == "['0', '1', '4', '9']"
assert $(showcmd @("a", 7) @(None) end) == "['a', '7', 'end']"
assert $(showcmd a@([1, 2])b) == "['a1b', 'a2b']"

# F-strings with Xonsh expressions
$GREET_WHO = "mpsh"
msg = f"hello {$GREET_WHO} from {$(echo subproc)}"
assert msg == "hello mpsh from subproc", f"got {msg!r}"

# Raw @!(expr) source macro and subprocess ! bang raw rest
assert $(echo @!(2 + 2)) == "2 + 2"
assert $(showcmd echo!x + y) == "['echo', 'x + y']"
print("HYBRID_OK")
EOF
)"
assert_eq "hybrid blocks, splicing, outer-product, and f-strings pass" "$OUT" "HYBRID_OK"

echo "=== 6. Globbing (g, r, m, f, custom), XonshList, and PosixPath ==="
OUT="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
cd $TMP_WORK
mkdir -p globtest/sub1 globtest/sub2
touch globtest/a globtest/aa globtest/aaa globtest/aba globtest/abba globtest/abcba
touch globtest/.hidden globtest/sub1/one.py globtest/sub2/two.py

cd globtest
# Regex backtick glob
rx = `a(a+|b+)a`
assert rx == ["aaa", "aba", "abba"], f"got {rx!r}"

# Normal & recursive glob + $DOTGLOB
assert ".hidden" not in g`*`
$DOTGLOB = True
assert ".hidden" in g`*`
$DOTGLOB = False

py_files = g`**/*.py`.files().sorted()
assert py_files == ["sub1/one.py", "sub2/two.py"], f"got {py_files!r}"

# Match glob with capture groups + XonshList.select().unique().sorted()
pairs = m`(sub[0-9])/(.*\.py)`
assert pairs == [("sub1", "one.py"), ("sub2", "two.py")], f"got {pairs!r}"
assert pairs.select(0).unique().sorted() == ["sub1", "sub2"]
assert pairs.select(1).sorted() == ["one.py", "two.py"]

# Formatted glob & custom @func`pat` search
pat = "ab"
assert gf`{pat}*` == ["aba", "abba", "abcba"]
def upsearch(p):
    return [p.upper()]
assert @upsearch`hello` == ["HELLO"]

# PosixPath p'...' and pf'...'
base = p"sub1"
fp = base / "one.py"
assert fp.exists() and fp.is_file() and not fp.is_dir()
assert fp.name == "one.py" and fp.stem == "one" and fp.suffix == ".py"
assert str(fp.parent) == "sub1"
print("GLOB_OK")
EOF
)"
assert_eq "globbing, XonshList, and PosixPath pass" "$OUT" "GLOB_OK"

echo "=== 7. Pipelines, Redirections, Logical Chains, Subshells, Aliases, Dirstack ==="
OUT="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
cd $TMP_WORK
mkdir -p dir_a dir_b/nested

# Pipelines & Xonsh redirections (o>, e>, e>o, a>, <)
printf "alpha\nbeta\ngamma\n" | grep -E "alpha|gamma" > filtered.txt
assert $(cat < filtered.txt) == "alpha\ngamma\n"

sh -c "echo out_line; echo err_line >&2" e> only_err.txt o> only_out.txt
assert $(cat only_out.txt) == "out_line"
assert $(cat only_err.txt) == "err_line"

# Pipe stderr via e>p
piped_err = $(sh -c "echo err_piped >&2" e>p | tr 'a-z' 'A-Z')
assert piped_err == "ERR_PIPED", f"got {piped_err!r}"

# Logical && and || chains + @.lastcmd.rtn
false && echo should_not_run > bad.txt
assert not p"bad.txt".exists()
false || echo fallback_ran > ok.txt
assert $(cat ok.txt) == "fallback_ran"

sh -c "exit 7"
assert @.lastcmd.rtn == 7

# Subshell isolation (cd inside (...) does not mutate parent PWD)
orig_pwd = $PWD
sub_pwd = $((cd dir_a; pwd))
assert $PWD == orig_pwd
assert sub_pwd.endswith("/dir_a")

# Dirstack: cd, $CDPATH, pushd, popd
$CDPATH = [$TMP_WORK + "/dir_b"]
cd nested
assert $PWD.endswith("/dir_b/nested")
cd $TMP_WORK
pushd dir_a
assert $PWD.endswith("/dir_a")
popd > /dev/null
assert $PWD == $TMP_WORK

# Recursive string/list aliases & Python callable aliases + pipeline lambda!
aliases["say"] = "echo prefix"
aliases["loudsay"] = ["say", "LOUD"]
assert $(loudsay hi) == "prefix LOUD hi"

@aliases.register
def _upper_filter(args, stdin=None):
    tag = args[0] if args else "TAG"
    return f"{tag}:{(stdin or '').strip().upper()}\n"

assert $(echo "hello alias" | upper_filter MSG) == "MSG:HELLO ALIAS"
assert $(echo hello | @(lambda a, s=None: f"{s.strip()}-{a[0]}!") world) == "hello-world!"

# $RAISE_SUBPROC_ERROR
$RAISE_SUBPROC_ERROR = True
caught = False
try:
    sh -c "exit 5"
except RuntimeError:
    caught = True
assert caught is True
$RAISE_SUBPROC_ERROR = False
print("SHELL_OK")
EOF
)"
assert_eq "pipelines, redirections, subshells, dirstack, and aliases pass" "$OUT" "SHELL_OK"

echo "=== 8. Script Execution (.xsh), \$ARGS, Non-Blocking !(), \$UPDATE_OS_ENVIRON, Help ? ==="
cat > "$TMP_WORK/demo.xsh" <<'EOF'
#!/usr/bin/env mpsh
import os, time

# Positional script arguments ($ARGS, $ARG0, $ARG1)
assert $ARG1 == "alpha" and $ARG2 == "beta", f"ARGS={$ARGS!r}"

# Non-blocking !(cmd): launch background sleep and verify immediate return
t0 = time.time()
worker = !(sleep 0.25)
elapsed_launch = time.time() - t0
assert elapsed_launch < 0.20, f"!(cmd) blocked for {elapsed_launch}s"
assert worker.rtn == 0

# $UPDATE_OS_ENVIRON syncs @.env -> os.getenv()
$UPDATE_OS_ENVIRON = True
$SYNCED_KEY = "hello_os"
assert os.getenv("SYNCED_KEY") == "hello_os"

# Logical && / || on ![...] expressions in Python mode
$XONSH_CAPTURE_ALWAYS = True
r_and = ![true] && ![echo and_branch]
assert r_and.out == "and_branch"
r_or = ![false] || ![echo or_branch]
assert r_or.out == "or_branch"

# Help introspection ($VAR? and expr?)
$SYNCED_KEY?
print("SCRIPT_OK")
EOF

SCRIPT_OUT="$("$MPSH" --no-rc "$TMP_WORK/demo.xsh" alpha beta)"
assert_contains ".xsh script with shebang, \$ARGS, non-blocking !(), and ? help passes" "$SCRIPT_OUT" "SCRIPT_OK"
assert_contains "help introspection prints variable metadata" "$SCRIPT_OUT" "Name:        \$SYNCED_KEY"

echo "=== 9. source-bash (Aliases, Functions, mkcd PWD Sync, Transitive mtime Cache) ==="
export XDG_CACHE_HOME="$TMP_WORK/xdg_cache"
mkdir -p "$XDG_CACHE_HOME"

cat > "$TMP_WORK/sub_aliases.sh" <<'EOF'
alias greet='echo hello_from_alias'
alias shout_pipe='tr a-z A-Z | sed '\''s/$/!/g'\'''
EOF

cat > "$TMP_WORK/mock_bashrc" <<EOF
# Standard Ubuntu/Debian non-interactive guard — must pass in source-bash!
case \$- in
    *i*) ;;
      *) return;;
esac

# Count how many times bash actually executes this file (to prove mtime cache hits!)
echo x >> "$TMP_WORK/bash_exec_count"

export BASHRC_EDITOR="nvim"
export PATH="/opt/bashrc_prepend/bin:\$PATH:/opt/bashrc_append/bin"

. "$TMP_WORK/sub_aliases.sh"

_priv_tag() {
    printf "[%s]" "\${1:-TAG}"
}

fancy_fn() {
    local prefix
    prefix="\$(_priv_tag "\$1")"
    if [[ -n "\$2" ]]; then
        echo "\${prefix} \${2^^}"
    else
        echo "\${prefix} default"
    fi
}

pipe_wrap() {
    local line
    read -r line
    echo "wrapped:\$line:\$1"
}

mkcd() {
    mkdir -p "\$1" && cd "\$1"
}

activate_proj() {
    export PROJ_MODE="\$1"
}
EOF

# 1st run: cold cache -> executes bash once
SB_OUT1="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/mock_bashrc"
assert $BASHRC_EDITOR == "nvim"
assert $PATH[0] == "/opt/bashrc_prepend/bin", f"PATH[0]={$PATH[0]!r}"
assert "/opt/bashrc_append/bin" in $PATH
assert "_priv_tag" not in aliases

# Simple alias + complex piped alias with single-quote escape
assert $(greet world) == "hello_from_alias world"
assert $(echo "quiet" | shout_pipe) == "QUIET!"

# Bash function using [[ ]], ${var^^}, local, and private _priv_tag helper
assert $(fancy_fn dev hello) == "[dev] HELLO"
assert $(fancy_fn ops) == "[ops] default"

# Piped stdin into Bash function
assert $(echo "payload" | pipe_wrap end) == "wrapped:payload:end"

# mkcd Bash function syncs working directory back to mpsh!
cd $TMP_WORK
mkcd "$TMP_WORK/created_by_mkcd"
assert $PWD == $TMP_WORK + "/created_by_mkcd", f"PWD={$PWD!r}"

# Export inside Bash function syncs back to mpsh @.env!
activate_proj turbo
assert $PROJ_MODE == "turbo"
print("SB_RUN1_OK")
EOF
)"
assert_eq "source-bash cold run imports aliases, functions, env, and syncs mkcd/exports" "$SB_OUT1" "SB_RUN1_OK"
assert_eq "cold run executed bash exactly once" "$(wc -l < "$TMP_WORK/bash_exec_count" | tr -d ' ')" "1"

# 2nd run in a brand-new mpsh process: warm mtime cache -> 0 bash executions!
SB_OUT2="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/mock_bashrc"
assert $BASHRC_EDITOR == "nvim"
assert $PATH[0] == "/opt/bashrc_prepend/bin"
assert $(greet cached) == "hello_from_alias cached"
assert $(fancy_fn hit ok) == "[hit] OK"
print("SB_CACHE_HIT_OK")
EOF
)"
assert_eq "source-bash warm cache hit restores full environment/aliases/functions" "$SB_OUT2" "SB_CACHE_HIT_OK"
assert_eq "warm cache hit did NOT spawn bash" "$(wc -l < "$TMP_WORK/bash_exec_count" | tr -d ' ')" "1"

# Modify transitive sourced file (sub_aliases.sh) -> auto-invalidates cache!
cat >> "$TMP_WORK/sub_aliases.sh" <<'EOF'
alias newly_added='echo fresh_from_reload'
EOF

SB_OUT3="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/mock_bashrc"
assert $(newly_added) == "fresh_from_reload"
print("SB_INVALIDATE_OK")
EOF
)"
assert_eq "editing transitive sourced file auto-invalidates cache" "$SB_OUT3" "SB_INVALIDATE_OK"
assert_eq "cache invalidation re-ran bash once" "$(wc -l < "$TMP_WORK/bash_exec_count" | tr -d ' ')" "2"

# Regression test: two distinct bash files must produce distinct 64-bit hex cache files (never collide)
cat > "$TMP_WORK/second_rc" <<'EOF'
alias only_in_second='echo from_second'
EOF
SB_OUT4="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/second_rc"
assert $(only_in_second) == "from_second"
assert "greet" not in aliases
print("SB_DISTINCT_OK")
EOF
)"
assert_eq "distinct sourced files get distinct cache entries without collision" "$SB_OUT4" "SB_DISTINCT_OK"

if command -v zoxide >/dev/null 2>&1; then
    mkdir -p "$TMP_WORK/zo_data" "$TMP_WORK/zoxide_target_alpha"
    cat > "$TMP_WORK/zoxide_rc" <<'EOF'
eval "$(zoxide init bash)"
EOF
    ZO_OUT="$(_ZO_DATA_DIR="$TMP_WORK/zo_data" "$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" 2>&1 <<'EOF'
source-bash "$TMP_WORK/zoxide_rc"
cd "$TMP_WORK/zoxide_target_alpha"
cd /tmp
z zoxide_target_alpha
assert $PWD.endswith("/zoxide_target_alpha"), f"z failed: PWD={$PWD!r}"
print("ZOXIDE_OK")
EOF
)"
    assert_eq "zoxide z jump and chdir hook work without _ZO_DOCTOR warning" "$ZO_OUT" "ZOXIDE_OK"
fi

echo "=== 10. Interactive Controlling PTY Foreground Job Race Stress Test (SIGTTOU) ==="
PTY_OUT="$(MPSH_BIN="$MPSH" python3 - <<'PYEOF'
import fcntl, os, pty, select, subprocess, termios, time

mpsh_bin = os.environ["MPSH_BIN"]
master, slave = pty.openpty()

def child_setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

p = subprocess.Popen(
    [mpsh_bin, "--no-rc"],
    stdin=slave, stdout=slave, stderr=slave,
    preexec_fn=child_setup, close_fds=True
)
os.close(slave)

def drain_until(marker, timeout=5.0):
    buf = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        r, _, _ = select.select([master], [], [], 0.05)
        if r:
            try:
                chunk = os.read(master, 4096)
                if not chunk:
                    break
                buf += chunk
                if marker in buf:
                    return buf.decode("utf-8", "replace")
            except OSError:
                break
    return buf.decode("utf-8", "replace")

# Wait for initial prompt (contains ANSI colored `@\x1b[0m `)
drain_until(b"@\x1b[0m ")

# Launch 30 rapid interactive foreground commands that touch the TTY (stty size)
for i in range(30):
    os.write(master, f"sh -c 'stty size >/dev/null && echo RUN_{i}_OK'\r".encode())
    got = drain_until(f"RUN_{i}_OK".encode(), timeout=3.0)
    if "Stopped" in got or f"RUN_{i}_OK" not in got:
        print(f"STOP_RACE_AT_{i}:{got!r}")
        os.write(master, b"exit\r")
        raise SystemExit(1)
    drain_until(b"@\x1b[0m ", timeout=2.0)

os.write(master, b"exit\r")
p.wait(timeout=3)
os.close(master)
print("PTY_NO_SIGTTOU_OK")
PYEOF
)"
assert_eq "30 rapid interactive TTY foreground spawns have zero SIGTTOU stops" "$PTY_OUT" "PTY_NO_SIGTTOU_OK"

echo "=== 11. Interactive Tab Completion (Commands, Aliases, Files/Dirs, cd, \$ENV, @.attr, LCP) ==="
TAB_OUT="$(MPSH_BIN="$MPSH" TMP_WORK="$TMP_WORK" python3 - <<'PYEOF'
import fcntl, os, pty, select, subprocess, termios, time

mpsh_bin = os.environ["MPSH_BIN"]
tmp = os.environ["TMP_WORK"]
comp_dir = os.path.join(tmp, "tab_arena")
os.makedirs(os.path.join(comp_dir, "only_subdir"), exist_ok=True)
open(os.path.join(comp_dir, "only_file.txt"), "w").write("hello_tab\n")
open(os.path.join(comp_dir, "space file.txt"), "w").write("spaced\n")
open(os.path.join(comp_dir, "multi_alpha.log"), "w").write("a\n")
open(os.path.join(comp_dir, "multi_beta.log"), "w").write("b\n")

master, slave = pty.openpty()

def child_setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

p = subprocess.Popen(
    [mpsh_bin, "--no-rc"],
    stdin=slave, stdout=slave, stderr=slave,
    preexec_fn=child_setup, close_fds=True
)
os.close(slave)

def drain_until(marker, timeout=4.0):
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
                    return buf.decode("utf-8", "replace")
            except OSError:
                break
    return buf.decode("utf-8", "replace")

drain_until(b"@\x1b[0m ")

def run_cmd(s):
    os.write(master, (s + "\r").encode())
    return drain_until(b"@\x1b[0m ")

run_cmd(f"cd {comp_dir}")
run_cmd("aliases['uniq_hello_al'] = 'echo ALIAS_TAB_WIN'")
run_cmd("$UNIQ_TAB_VAR = 'ENV_TAB_WIN'")

# 1. Alias command completion: `uniq_hel<Tab>` -> `uniq_hello_al `
os.write(master, b"uniq_hel\t\r")
out = drain_until(b"@\x1b[0m ")
assert "ALIAS_TAB_WIN" in out, f"alias tab failed: {out!r}"

# 2. File completion after space + filename with spaces auto-quoting: `cat sp<Tab>` -> `cat "space file.txt" `
os.write(master, b"cat sp\t\r")
out = drain_until(b"@\x1b[0m ")
assert "spaced" in out, f"spaced file tab failed: {out!r}"

# 3. `cd` completes directories ONLY (`only_<Tab>` must pick `only_subdir/`, ignoring `only_file.txt`!)
os.write(master, b"cd only_\t\r")
out = drain_until(b"@\x1b[0m ")
out_pwd = run_cmd("pwd")
assert "only_subdir" in out_pwd, f"cd dir-only tab failed: {out_pwd!r}"
run_cmd("cd ..")

# 4. $ENV and ${ENV} completion
os.write(master, b"echo $UNIQ_TAB_\t\r")
out = drain_until(b"@\x1b[0m ")
assert "ENV_TAB_WIN" in out, f"$ENV tab failed: {out!r}"

os.write(master, b"echo ${UNIQ_TAB_\t\r")
out = drain_until(b"@\x1b[0m ")
assert "ENV_TAB_WIN" in out, f"${{ENV}} tab failed: {out!r}"

# 4b. Python `import` module completion (`import js<Tab>` -> `import json `)
run_cmd("import js\t")
out = run_cmd("print(json.dumps({'tab': 1}))")
assert '{"tab": 1}' in out, f"import tab failed: {out!r}"

# 5. Python / @.env dotted attribute completion (`@.env.DEL<Tab>` -> `@.env.DELETE_VAR`)
os.write(master, b"print(@.env.DEL\t)\r")
out = drain_until(b"@\x1b[0m ")
assert "<DELETE_VAR>" in out, f"@.env.DEL tab failed: {out!r}"

# 6. Longest Common Prefix + multi-column grid (`cat mul<Tab>` fills `multi_` and shows candidates, then `a<Tab>` completes `multi_alpha.log`)
os.write(master, b"cat mul\t")
grid = drain_until(b"multi_beta.log")
assert "multi_alpha.log" in grid and "multi_beta.log" in grid, f"grid failed: {grid!r}"
drain_until(b"cat multi_")
os.write(master, b"a\t\r")
out = drain_until(b"@\x1b[0m ")
assert "\r\na\r\n" in out, f"LCP follow-up tab failed: {out!r}"

os.write(master, b"exit\r")
p.wait(timeout=3)
os.close(master)
print("TAB_COMPLETE_ALL_OK")
PYEOF
)"
assert_eq "tab completion works for aliases, commands, files, spaces, cd dirs, \$ENV, @.attr, and LCP grid" "$TAB_OUT" "TAB_COMPLETE_ALL_OK"

echo "=== 12. Multi-Line Block Auto-Indent, Prompt Column Alignment, Auto-Dedent & Shift-Tab ==="
BLOCK_OUT="$(MPSH_BIN="$MPSH" python3 - <<'PYEOF'
import fcntl, os, pty, re, select, struct, subprocess, termios, time

mpsh_bin = os.environ["MPSH_BIN"]
master, slave = pty.openpty()
# Set 100x30 terminal size so prompt alignment isn't capped by narrow fallback
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))

def child_setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

p = subprocess.Popen(
    [mpsh_bin, "--no-rc"],
    stdin=slave, stdout=slave, stderr=slave,
    preexec_fn=child_setup, close_fds=True
)
os.close(slave)

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")

def strip_ansi(s):
    return ANSI_RE.sub("", s)

def drain_until(marker, timeout=4.0):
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
                    return buf.decode("utf-8", "replace")
            except OSError:
                break
    return buf.decode("utf-8", "replace")

banner_and_ps1 = drain_until(b"@\x1b[0m ")
ps1_visible = strip_ansi(banner_and_ps1.splitlines()[-1])
ps1_cols = len(ps1_visible)
assert ps1_cols >= 10, f"unexpected ps1: {ps1_visible!r}"

# 1. Start a `def` block -> verify continuation prompt aligns to exact column `ps1_cols` + 4 auto-indent spaces!
os.write(master, b"def classify(nums):\r")
cont1 = drain_until(b"...").encode() + drain_until(b"    ", timeout=1.0).encode()
cont1_line = strip_ansi(cont1.decode("utf-8", "replace").split("\r\n")[-1])
# cont1_line is `<padding>... ` (ps1_cols chars) + `    ` (4 auto-indent spaces)
assert len(cont1_line) == ps1_cols + 4, f"misaligned continuation: got {len(cont1_line)} ({cont1_line!r}), expected {ps1_cols + 4} (ps1={ps1_visible!r})"

# 2. Type nested for/if/else WITHOUT pressing Backspace on `else:`, then smart 4-space Backspace x2 before `return`, then single Enter!
os.write(master, b"out = []\r")
drain_until(b"...")
os.write(master, b"for n in nums:\r")
drain_until(b"...")
os.write(master, b"if n % 2 == 0:\r")
drain_until(b"...")
os.write(master, b'out.append("E")\r')
drain_until(b"...")
# Type `else:` directly at indent 12 -> live auto-dedents to indent 8!
os.write(master, b"else:\r")
drain_until(b"...")
os.write(master, b'out.append("O")\r')
drain_until(b"...")
# Two smart Backspaces dedent 12 -> 8 -> 4; `return` auto-dedents next line 4 -> 0!
os.write(master, b'\x7f\x7freturn "-".join(out)\r')
drain_until(b"...")
# Single Enter on blank continuation line submits the function!
os.write(master, b"\r")
drain_until(b"@\x1b[0m ")

os.write(master, b"print(classify([1, 2, 3, 4]))\r")
res = drain_until(b"@\x1b[0m ")
assert "O-E-O-E" in res, f"classify execution failed: {res!r}"

# 3. Shift-Tab (`\x1b[Z`) dedent + closing bracket `]` auto-dedent
os.write(master, b"items = [\r")
drain_until(b"...")
os.write(master, b'"alpha",\r')
drain_until(b"...")
os.write(master, b'"beta",\r')
drain_until(b"...")
os.write(master, b"]\r")
drain_until(b"@\x1b[0m ")

os.write(master, b"if True:\r")
drain_until(b"...")
os.write(master, b"    x_st = 99\x1b[Z\r")  # typed 4 extra spaces (total 8), Shift-Tab dedents back to 4!
drain_until(b"...")
os.write(master, b"\r")  # single Enter on auto-indented blank line!
drain_until(b"@\x1b[0m ")

os.write(master, b"print(items, x_st)\r")
res2 = drain_until(b"@\x1b[0m ")
assert "['alpha', 'beta'] 99" in res2, f"bracket/shift-tab block failed: {res2!r}"

os.write(master, b"exit\r")
p.wait(timeout=3)
os.close(master)
print("BLOCK_QOL_ALL_OK")
PYEOF
)"
assert_eq "column-aligned continuation prompt, auto-indent, auto-dedent, smart Backspace, Shift-Tab, and single-Enter submit pass" "$BLOCK_OUT" "BLOCK_QOL_ALL_OK"

echo ""
echo "========================================="
echo "Test Summary: $PASS passed, $FAIL failed"
echo "========================================="
[[ $FAIL -eq 0 ]]
