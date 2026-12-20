#!/usr/bin/env mpsh
# Suite 06: Pipelines, Redirections, Logical Chains, Subshells, Dirstack & Builtins
from testlib import ok, eq, contains, raises, finish

work = f"{$TMP_WORK}/pipe_arena"
rm -rf @(work)
mkdir -p @(f"{work}/alpha") @(f"{work}/beta/deep")
orig_dir = $PWD
cd @(work)

# 1. Multi-stage pipelines & input/output redirections (<, >, >>, o>, e>, a>, e>o, e>p, a>p)
printf "cherry\napple\nbanana\napple\n" | sort | uniq > fruits.txt
eq("3-stage pipeline with '>' and '<' input redir", $(cat < fruits.txt), "apple\nbanana\ncherry\n")

printf "date\n" >> fruits.txt
eq("'>>' append redirection", $(@lines cat fruits.txt)[-1], "date")

sh -c "printf 'out_msg\n'; printf 'err_msg\n' >&2" o> out_only.txt e> err_only.txt
eq("Xonsh o> stdout redirection", $(cat out_only.txt), "out_msg")
eq("Xonsh e> stderr redirection", $(cat err_only.txt), "err_msg")

sh -c "printf 'both_1\n'; printf 'both_2\n' >&2" &> both.txt
lines_both = sorted($(@lines cat both.txt))
eq("'&>' combined stdout+stderr redirection", lines_both, ["both_1", "both_2"])

eq("'e>p' pipes stderr into next pipeline stage",
   $(sh -c "printf 'warn_line\n' >&2" e>p | tr "a-z" "A-Z"), "WARN_LINE")

merged_pipe = sorted($(@lines sh -c "printf 's_out\n'; printf 's_err\n' >&2" a>p | tr "a-z" "A-Z"))
eq("'a>p' pipes both stdout and stderr", merged_pipe, ["S_ERR", "S_OUT"])

# 2. Logical chains (&&, ||, ;) and @.lastcmd
false && printf "never" > bad_and.txt
ok("'false && cmd' skips RHS", not p"bad_and.txt".exists())

false || printf "recovered" > good_or.txt
eq("'false || cmd' runs RHS", $(cat good_or.txt), "recovered")

true && printf "step1" > chain.txt && printf "_step2" >> chain.txt
eq("chained '&&' executes all stages on success", $(cat chain.txt), "step1_step2")

sh -c "exit 19"
eq("@.lastcmd.rtn records last statement exit status", @.lastcmd.rtn, 19)

# 3. Subshell (...) isolation (PWD and exported vars must not leak to parent)
before_pwd = $PWD
sub_out = $((cd alpha; pwd))
eq("subshell '(cd ...)' does not mutate parent $PWD", $PWD, before_pwd)
ok("subshell executed inside child directory", sub_out.endswith("/alpha"))

# 4. Directory navigation: cd -, $CDPATH, pushd, popd, dirs, $AUTO_PUSHD
cd alpha
cd - > /dev/null
eq("'cd -' returns to OLDPWD", $PWD, work)

$CDPATH = [f"{work}/beta"]
cd deep
ok("$CDPATH resolves relative subdirectory", $PWD.endswith("/beta/deep"))
cd @(work)
del $CDPATH

pushd alpha
ok("pushd changes directory", $PWD.endswith("/alpha"))
contains("dirs lists current directory and stack", $(dirs), "/alpha")
popd > /dev/null
eq("popd restores stacked directory", $PWD, work)

$AUTO_PUSHD = True
cd alpha
cd @(work)
# Both transitions pushed onto stack; popd returns to alpha, then work
popd > /dev/null
ok("$AUTO_PUSHD automatically pushes old directory on cd", $PWD.endswith("/alpha"))
popd > /dev/null
$AUTO_PUSHD = False

# 5. Builtins: export, unset, which, showcmd
export MPSH_EXPORT_TEST=exported_123
eq("export builtin sets @.env and child env", $(sh -c 'printf "%s" "$MPSH_EXPORT_TEST"'), "exported_123")
unset MPSH_EXPORT_TEST
ok("unset builtin clears @.env and child env",
   "MPSH_EXPORT_TEST" not in @.env and $(sh -c 'printf "%s" "${MPSH_EXPORT_TEST:-empty}"') == "empty")

contains("which identifies shell built-in", $(which cd), "shell built-in")
ok("which resolves external binary on PATH", $(which sh).endswith("/sh"))
eq("which returns exit code 1 on missing command", !(which no_such_cmd_mpsh_xyz).rtn, 1)

# 6. $RAISE_SUBPROC_ERROR
$RAISE_SUBPROC_ERROR = True
def run_failing_cmd():
    sh -c "exit 9"
raises("$RAISE_SUBPROC_ERROR raises RuntimeError on non-zero exit", RuntimeError, run_failing_cmd)
$RAISE_SUBPROC_ERROR = False

cd @(orig_dir)
finish()
