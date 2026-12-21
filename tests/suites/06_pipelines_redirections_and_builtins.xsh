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

sh -c "printf 'aboth_1\n'; printf 'aboth_2\n' >&2" a> aboth.txt
sh -c "printf 'aboth_3\n' >&2" a>> aboth.txt
eq("'a>' and 'a>>' Xonsh all-stream redirection",
   sorted($(@lines cat aboth.txt)), ["aboth_1", "aboth_2", "aboth_3"])

sh -c "printf 'eo_out\n'; printf 'eo_err\n' >&2" > eo_merged.txt e>o
eq("'e>o' merges stderr into redirected stdout file",
   sorted($(@lines cat eo_merged.txt)), ["eo_err", "eo_out"])

eq("'e>o' before '|' merges stderr into stdout pipe",
   sorted($(@lines sh -c "printf 'p_out\n'; printf 'p_err\n' >&2" e>o | tr "a-z" "A-Z")),
   ["P_ERR", "P_OUT"])

eq("'e>p' pipes stderr into next pipeline stage",
   $(sh -c "printf 'warn_line\n' >&2" e>p | tr "a-z" "A-Z"), "WARN_LINE")

merged_pipe = sorted($(@lines sh -c "printf 's_out\n'; printf 's_err\n' >&2" a>p | tr "a-z" "A-Z"))
eq("'a>p' pipes both stdout and stderr", merged_pipe, ["S_ERR", "S_OUT"])

# 1b. Classic POSIX FD redirection ordering (> file 2>&1 vs 2>&1 > file, 1>&2, 2>/dev/null)
# Hybrid mode
r_order1 = !(sh -c "printf 'ord1_out\n'; printf 'ord1_err\n' >&2" > order1.txt 2>&1)
eq("hybrid '> file 2>&1' sends both streams to file",
   (sorted($(@lines cat order1.txt)), r_order1.out, r_order1.err),
   (["ord1_err", "ord1_out"], "", ""))

r_order2 = !(sh -c "printf 'ord2_out\n'; printf 'ord2_err\n' >&2" 2>&1 > order2.txt)
eq("hybrid '2>&1 > file' sends stderr to pipe and stdout to file",
   ($(cat order2.txt), r_order2.out, r_order2.err),
   ("ord2_out", "ord2_err", ""))

r_1to2 = !(sh -c "printf 'redirected_to_stderr\n'" 1>&2)
eq("hybrid '1>&2' redirects stdout to stderr", (r_1to2.out, r_1to2.err), ("", "redirected_to_stderr\n"))

r_null = !(sh -c "printf 'keep_out\n'; printf 'drop_err\n' >&2" 2>/dev/null)
eq("hybrid '2>/dev/null' suppresses stderr only", (r_null.out, r_null.err), ("keep_out", ""))

# Pure-shell fast-path mode (via -c)
ps_ord1 = !(@($MPSH_BIN) --no-rc -c 'sh -c "echo ps1_out; echo ps1_err >&2" > ps_order1.txt 2>&1')
ps_ord1.end()
eq("pure-shell '> file 2>&1' sends both streams to file",
   (sorted($(@lines cat ps_order1.txt)), ps_ord1.out, ps_ord1.err),
   (["ps1_err", "ps1_out"], "", ""))

ps_ord2 = !(@($MPSH_BIN) --no-rc -c 'sh -c "echo ps2_out; echo ps2_err >&2" 2>&1 > ps_order2.txt')
ps_ord2.end()
eq("pure-shell '2>&1 > file' sends stderr to stdout and stdout to file",
   ($(cat ps_order2.txt), ps_ord2.out, ps_ord2.err),
   ("ps2_out", "ps2_err", ""))

ps_1to2 = !(@($MPSH_BIN) --no-rc -c 'echo ps_to_err 1>&2')
eq("pure-shell '1>&2' redirects stdout to stderr", (ps_1to2.out, ps_1to2.err), ("", "ps_to_err\n"))

ps_null = !(@($MPSH_BIN) --no-rc -c 'sh -c "echo ps_keep; echo ps_drop >&2" 2>/dev/null')
eq("pure-shell '2>/dev/null' suppresses stderr only", (ps_null.out, ps_null.err), ("ps_keep", ""))

# 1c. Failed redirection recovery (shell stdio must remain intact)
bad_out_p = !(echo should_not_write > /no/such/mpsh_dir_999/out.txt)
ok("output redir to missing directory returns non-zero and captures stderr",
   bad_out_p.rtn != 0 and "mpsh:" in bad_out_p.err)
bad_in_p = !(cat < /no/such/mpsh_dir_999/in.txt)
ok("input redir from missing file returns non-zero and captures stderr",
   bad_in_p.rtn != 0 and "mpsh:" in bad_in_p.err)
bad_builtin_p = !(pwd > /no/such/mpsh_dir_999/pwd.txt)
ok("builtin output redir to missing directory returns non-zero",
   bad_builtin_p.rtn != 0 and "mpsh:" in bad_builtin_p.err)
eq("shell stdout/stdin remain uncorrupted after failed redirections",
   $(cat < fruits.txt | head -n 1), "apple")

# 1d. Pipeline exit codes & SIGPIPE broken-pipe handling
false | true
eq("statement 'false | true' has @.lastcmd.rtn == 0", @.lastcmd.rtn, 0)
true | false
eq("statement 'true | false' has @.lastcmd.rtn == 1", @.lastcmd.rtn, 1)
eq("!(false | true).rtn is 0", !(false | true).rtn, 0)
eq("!(true | false).rtn is 1", !(true | false).rtn, 1)
eq("3-stage pipeline returns last stage exit status",
   !(sh -c "exit 4" | sh -c "exit 9" | sh -c "exit 3").rtn, 3)

sigpipe_res = !(sh -c "while echo x; do :; done" | head -n 5)
eq("SIGPIPE broken-pipe pipeline exits cleanly without hanging",
   (sigpipe_res.rtn, sigpipe_res.out.splitlines(), sigpipe_res.err),
   (0, ["x", "x", "x", "x", "x"], ""))

# 1e. Execution error codes: 126 (directory / non-executable) vs 127 (not found)
printf "#!/bin/sh\necho should_not_run\n" > noexec_target.sh
chmod 0644 noexec_target.sh
eq("executing a directory returns 126", !(./alpha).rtn, 126)
eq("executing a non-executable file returns 126", !(./noexec_target.sh).rtn, 126)
eq("executing a missing ./path returns 127", !(./no_such_local_file_xyz).rtn, 127)
eq("executing a missing command name returns 127", !(no_such_cmd_mpsh_xyz_127).rtn, 127)
ps_dir_rc = !(@($MPSH_BIN) --no-rc -c './alpha 2>/dev/null')
ps_noexec_rc = !(@($MPSH_BIN) --no-rc -c './noexec_target.sh 2>/dev/null')
eq("pure-shell executing directory and non-exec file returns 126",
   (ps_dir_rc.rtn, ps_noexec_rc.rtn), (126, 126))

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
