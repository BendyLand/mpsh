#!/usr/bin/env bash
# Modular Test Runner for mpsh
# Runs all suites under tests/suites/ (or a filtered subset passed on the command line).
#
# Usage:
#   ./tests/run_tests.sh                # run all 14 test suites
#   ./tests/run_tests.sh scope globs    # run only suites matching 'scope' or 'globs'
#   ./tests/run_tests.sh --list         # list available suites

set -uo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MPSH="${MPSH_BIN:-$ROOT_DIR/mpsh}"
SUITES_DIR="$ROOT_DIR/tests/suites"

if [[ ! -x "$MPSH" ]]; then
    echo "ERROR: $MPSH binary not found or not executable (run 'make' first)" >&2
    exit 1
fi

FILTERS=()
LIST_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --list|-l)
            LIST_ONLY=1
            ;;
        --help|-h)
            echo "usage: $(basename "$0") [--list] [suite_filter ...]"
            exit 0
            ;;
        *)
            FILTERS+=("$arg")
            ;;
    esac
done

shopt -s nullglob
ALL_SUITES=( "$SUITES_DIR"/[0-9][0-9]_* )
shopt -u nullglob

if [[ "$LIST_ONLY" -eq 1 ]]; then
    echo "Available mpsh test suites (${#ALL_SUITES[@]}):"
    for s in "${ALL_SUITES[@]}"; do
        echo "  - $(basename "$s")"
    done
    exit 0
fi

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/mpsh-tests.XXXXXX")"
trap 'rm -rf "$TMP_WORK"' EXIT

export MPSH_BIN="$MPSH"
export TMP_WORK

TOTAL_SUITES=0
PASSED_SUITES=0
FAILED_SUITES=0
TOTAL_CASES_PASS=0
TOTAL_CASES_FAIL=0
FAILED_SUITE_NAMES=()

matches_filter() {
    local name="$1"
    if [[ ${#FILTERS[@]} -eq 0 ]]; then
        return 0
    fi
    for f in "${FILTERS[@]}"; do
        if [[ "$name" == *"$f"* ]]; then
            return 0
        fi
    done
    return 1
}

for suite_path in "${ALL_SUITES[@]}"; do
    suite_file="$(basename "$suite_path")"
    if ! matches_filter "$suite_file"; then
        continue
    fi

    TOTAL_SUITES=$((TOTAL_SUITES + 1))
    suite_tmp="$TMP_WORK/suite_${TOTAL_SUITES}"
    mkdir -p "$suite_tmp"

    echo "=== [$TOTAL_SUITES] $suite_file ==="

    raw_out=""
    rc=0
    case "$suite_file" in
        *.xsh)
            raw_out="$(TMP_WORK="$suite_tmp" "$MPSH" --no-rc -DTMP_WORK="$suite_tmp" "$suite_path" 2>&1)" || rc=$?
            ;;
        *.sh)
            raw_out="$(TMP_WORK="$suite_tmp" MPSH_BIN="$MPSH" bash "$suite_path" 2>&1)" || rc=$?
            ;;
        *.py)
            raw_out="$(TMP_WORK="$suite_tmp" MPSH_BIN="$MPSH" python3 "$suite_path" 2>&1)" || rc=$?
            ;;
        *)
            echo "  [SKIP] unrecognized suite extension: $suite_file"
            continue
            ;;
    esac

    s_pass=0
    s_fail=0
    saw_summary=0

    while IFS= read -r line; do
        if [[ "$line" == __SUITE_SUMMARY__\ * ]]; then
            read -r _ s_pass s_fail <<<"$line"
            saw_summary=1
        else
            echo "$line"
        fi
    done <<<"$raw_out"

    if [[ "$saw_summary" -eq 0 ]]; then
        s_fail=$((s_fail + 1))
        rc=1
    fi

    TOTAL_CASES_PASS=$((TOTAL_CASES_PASS + s_pass))
    TOTAL_CASES_FAIL=$((TOTAL_CASES_FAIL + s_fail))

    if [[ "$rc" -eq 0 && "$s_fail" -eq 0 ]]; then
        PASSED_SUITES=$((PASSED_SUITES + 1))
    else
        FAILED_SUITES=$((FAILED_SUITES + 1))
        FAILED_SUITE_NAMES+=("$suite_file")
        if [[ "$saw_summary" -eq 0 ]]; then
            echo "  [FAIL] suite exited abnormally (status $rc) before summary"
        fi
    fi
done

if [[ "$TOTAL_SUITES" -eq 0 ]]; then
    echo "No test suites matched filter: ${FILTERS[*]}" >&2
    exit 2
fi

echo ""
echo "================================================================"
echo "Suites : $PASSED_SUITES/$TOTAL_SUITES passed ($FAILED_SUITES failed)"
echo "Checks : $TOTAL_CASES_PASS passed, $TOTAL_CASES_FAIL failed"
if [[ ${#FAILED_SUITE_NAMES[@]} -gt 0 ]]; then
    echo "Failed : ${FAILED_SUITE_NAMES[*]}"
fi
echo "================================================================"

[[ "$FAILED_SUITES" -eq 0 && "$TOTAL_CASES_FAIL" -eq 0 ]]
