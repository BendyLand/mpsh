#!/usr/bin/env mpsh
# Suite 02: Subprocess Capture & Execution Operators ($(), !(), ![], $[], @$())
import time
from testlib import ok, eq, finish

# 1. $(cmd) single-line vs multi-line stripping & decorators (@lines, @json)
eq("$(cmd) strips trailing newline on single line", $(echo hello), "hello")
eq("$(cmd) preserves newlines on multi-line output", $(printf "l1\nl2\n"), "l1\nl2\n")
eq("$(@lines cmd) splits output into list of lines", $(@lines printf "a\nb\nc\n"), ["a", "b", "c"])

parsed = $(@json printf '{"name": "mpsh", "fast": true, "items": [1, 2, 3]}')
eq("$(@json cmd) parses JSON dictionary", parsed, {"name": "mpsh", "fast": True, "items": [1, 2, 3]})

# 2. !(cmd) CommandPipeline status, casting, attributes, and line iteration
p_ok = !(printf "exact_out\n")
p_fail = !(nonexistent_binary_mpsh_test_999)

ok("bool(!(ok)) is True", bool(p_ok) is True)
ok("bool(!(fail)) is False", bool(p_fail) is False)
eq("int(!(ok)) is 0", int(p_ok), 0)
ok("!(ok) == 0 compares returncode", p_ok == 0)
ok("!(ok) == 'exact_out' compares formatted stdout", p_ok == "exact_out")
eq("str(!(ok)) returns formatted stdout", str(p_ok), "exact_out")
eq("!(ok).raw_out returns raw bytes", p_ok.raw_out, b"exact_out\n")
eq("missing command returns exit code 127", p_fail.rtn, 127)

p_mix = !(sh -c "printf 'stdout_part\n'; printf 'stderr_part\n' >&2; exit 5")
eq("!(cmd).out captures stdout only", p_mix.out, "stdout_part")
eq("!(cmd).err captures stderr only", p_mix.err, "stderr_part\n")
eq("!(cmd).rtn and .returncode match exit code", (p_mix.rtn, p_mix.returncode), (5, 5))

iter_lines = [ln.strip() for ln in !(printf "row1\nrow2\nrow3\n")]
eq("iterating over !(cmd) yields stdout lines", iter_lines, ["row1", "row2", "row3"])

# 3. Non-blocking !(cmd) behavior
t0 = time.time()
bg_pipe = !(sleep 0.25)
launch_dt = time.time() - t0
ok("!(sleep 0.25) launches non-blockingly (<0.18s)", launch_dt < 0.18, f"took {launch_dt}s")
eq("bg_pipe.rtn waits and returns 0", bg_pipe.rtn, 0)

# 4. ![cmd] hidden object capture & logical && / || chaining in Python mode
$XONSH_CAPTURE_ALWAYS = True
if r := ![printf "captured_via_hcap\n" > /dev/null]:
    eq("![cmd] returns CommandPipeline with returncode 0", r.returncode, 0)

r_and = ![true] && ![printf "and_ok\n" > /dev/null]
eq("![true] && ![...] evaluates RHS", r_and.returncode, 0)
r_or = ![false] || ![printf "or_ok\n" > /dev/null]
eq("![false] || ![...] evaluates fallback RHS", r_or.returncode, 0)
$XONSH_CAPTURE_ALWAYS = False

# 5. $[cmd] uncaptured operator returns None
ret_uncap = $[true]
ok("$[cmd] returns None", ret_uncap is None)

# 6. @$(cmd) quote-aware token injection
injected = $(showcmd @$(printf 'alpha "two words" '\''single quoted'\'' omega\n'))
eq("@$(cmd) splits tokens preserving inner quotes", injected, "['alpha', 'two words', 'single quoted', 'omega']")

# 7. Large (>128 KB) concurrent stdout + stderr capture without pipe deadlock
big = !(sh -c "dd if=/dev/zero bs=1024 count=140 2>/dev/null | tr '\\0' 'A'; dd if=/dev/zero bs=1024 count=80 2>/dev/null | tr '\\0' 'E' >&2")
eq("large >128KB stdout captured without truncation or deadlock", len(big.raw_out), 140 * 1024)
eq("large >64KB stderr captured concurrently without deadlock", len(big.raw_err), 80 * 1024)

finish()
