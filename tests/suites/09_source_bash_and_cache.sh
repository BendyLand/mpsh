#!/usr/bin/env bash
# Suite 09: source-bash (Aliases, Functions, mkcd/Export Sync, Transitive mtime Cache, Flags & zoxide)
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

export XDG_CACHE_HOME="$TMP_WORK/sb_xdg_cache"
mkdir -p "$XDG_CACHE_HOME"

cat > "$TMP_WORK/sub_aliases.sh" <<'EOF'
alias greet='echo hello_from_alias'
alias shout_pipe='tr a-z A-Z | sed '\''s/$/!/g'\'''
EOF

cat > "$TMP_WORK/mock_bashrc" <<EOF
# Debian/Ubuntu non-interactive guard — must pass in source-bash
case \$- in
    *i*) ;;
      *) return;;
esac

echo x >> "$TMP_WORK/bash_exec_count"

export BASHRC_EDITOR="nvim"
export BASHRC_COMPLEX_EQ="k1=v1=v2==end"
export BASHRC_MULTILINE=$'first=1\nsecond=2\nthird==3'
export PATH="/opt/bashrc_prepend/bin:\$PATH:/opt/bashrc_append/bin"
__local_prefix="pfx#"

. "$TMP_WORK/sub_aliases.sh"

_priv_tag() {
    printf "[%s]" "\${1:-TAG}"
}

fancy_fn() {
    local prefix
    prefix="\$(_priv_tag "\$1")"
    if [[ -n "\$2" ]]; then
        echo "\${prefix} \${__local_prefix}\${2^^}"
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
    export PROJ_COMPLEX=$'alpha=1=2\nbeta=3=4'
}
EOF

# 1. Cold cache run: imports aliases, functions, non-exported state, PATH deltas, mkcd & export sync
OUT1="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/mock_bashrc"
assert $BASHRC_EDITOR == "nvim"
assert $BASHRC_COMPLEX_EQ == "k1=v1=v2==end"
assert $BASHRC_MULTILINE == "first=1\nsecond=2\nthird==3"
assert $PATH[0] == "/opt/bashrc_prepend/bin"
assert "/opt/bashrc_append/bin" in $PATH
assert "_priv_tag" not in aliases

assert $(greet world) == "hello_from_alias world"
assert $(echo "quiet" | shout_pipe) == "QUIET!"
assert $(fancy_fn dev hello) == "[dev] pfx#HELLO"
assert $(fancy_fn ops) == "[ops] default"
assert $(echo "payload" | pipe_wrap end) == "wrapped:payload:end"

cd $TMP_WORK
mkcd "$TMP_WORK/created_by_mkcd"
assert $PWD == $TMP_WORK + "/created_by_mkcd"

activate_proj turbo
assert $PROJ_MODE == "turbo"
assert $PROJ_COMPLEX == "alpha=1=2\nbeta=3=4"
print("COLD_OK")
EOF
)"
eq "source-bash cold run imports aliases, functions, non-exported vars, and syncs mkcd/exports" "$OUT1" "COLD_OK"
eq "cold run spawned bash once" "$(wc -l < "$TMP_WORK/bash_exec_count" | tr -d ' ')" "1"

# 2. Warm cache hit in fresh process: 0 bash invocations!
OUT2="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/mock_bashrc"
assert $BASHRC_EDITOR == "nvim"
assert $BASHRC_COMPLEX_EQ == "k1=v1=v2==end"
assert $BASHRC_MULTILINE == "first=1\nsecond=2\nthird==3"
assert $(greet cached) == "hello_from_alias cached"
assert $(fancy_fn hit ok) == "[hit] pfx#OK"
print("WARM_OK")
EOF
)"
eq "source-bash warm cache hit restores full state" "$OUT2" "WARM_OK"
eq "warm cache hit did NOT spawn bash" "$(wc -l < "$TMP_WORK/bash_exec_count" | tr -d ' ')" "1"

# 3. Transitive sourced file edit invalidates cache automatically
cat >> "$TMP_WORK/sub_aliases.sh" <<'EOF'
alias added_later='echo fresh_reload'
EOF
OUT3="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
source-bash "$TMP_WORK/mock_bashrc"
assert $(added_later) == "fresh_reload"
print("INVAL_OK")
EOF
)"
eq "editing transitive sourced file invalidates mtime cache" "$OUT3" "INVAL_OK"
eq "cache invalidation spawned bash once more" "$(wc -l < "$TMP_WORK/bash_exec_count" | tr -d ' ')" "2"

# 4. Option flags (--no-aliases, --no-funcs, --all-funcs, --no-overwrite-aliases) & cache isolation
cat > "$TMP_WORK/second_rc" <<'EOF'
alias greet='echo overridden_greet'
alias second_only='echo two'
_helper_fn() { echo helper_ran; }
EOF

OUT4="$("$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" <<'EOF'
aliases["greet"] = "echo keep_existing"
source-bash --no-overwrite-aliases --all-funcs "$TMP_WORK/second_rc"
assert $(greet) == "keep_existing"
assert $(second_only) == "two"
assert "_helper_fn" in aliases and $(_helper_fn) == "helper_ran"
print("FLAGS_OK")
EOF
)"
eq "source-bash --no-overwrite-aliases and --all-funcs flags work without cache collision" "$OUT4" "FLAGS_OK"

# 5. zoxide integration (if zoxide is installed on host)
if command -v zoxide >/dev/null 2>&1; then
    mkdir -p "$TMP_WORK/zo_db" "$TMP_WORK/zoxide_jump_dir"
    cat > "$TMP_WORK/zoxide_rc" <<'EOF'
eval "$(zoxide init bash)"
EOF
    ZO_OUT="$(_ZO_DATA_DIR="$TMP_WORK/zo_db" "$MPSH" --no-rc -DTMP_WORK="$TMP_WORK" 2>&1 <<'EOF'
source-bash "$TMP_WORK/zoxide_rc"
cd "$TMP_WORK/zoxide_jump_dir"
cd /tmp
z zoxide_jump_dir
assert $PWD.endswith("/zoxide_jump_dir")
print("ZOXIDE_OK")
EOF
)"
    eq "zoxide directory tracking hook and 'z' jump work without _ZO_DOCTOR warning" "$ZO_OUT" "ZOXIDE_OK"
fi

echo "__SUITE_SUMMARY__ $PASSED $FAILED"
[[ $FAILED -eq 0 ]]
