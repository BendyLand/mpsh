#!/usr/bin/env mpsh
# Suite 04: Environment (@.env, $VAR, ${expr}, swap, DELETE_VAR, *PATH Lists, Unwind Safety)
import os
from testlib import ok, eq, finish

# 1. Basic read/write/membership/@.env/${...} & dynamic ${expr}
$SUITE_USER = "falcon"
key = "SUITE_USER"
ok("key in @.env", key in @.env)
ok("key in ${...}", key in ${...})
eq("${dynamic_expr} lookup", ${"SUITE_" + "USER"}, "falcon")

# 2. Walrus assignment ($VAR := expr) and deletion (del $VAR)
w = ($WALRUS_ENV := 123)
eq("($VAR := expr) sets env and returns value", (w, $WALRUS_ENV), (123, 123))
del $WALRUS_ENV
ok("del $VAR removes key from @.env", "WALRUS_ENV" not in @.env)

# 3. Typed env variables (lists, ints, custom __str__ objects) & child detyping
$PORT_NUM = 8080
$EXTRA_FLAGS = ["--fast", "--quiet"]
eq("typed int and list env vars splice cleanly into subprocess",
   $(showcmd $PORT_NUM $EXTRA_FLAGS), "['8080', '--fast', '--quiet']")

class SeqCounter:
    def __init__(self):
        self.n = 0
    def __str__(self):
        self.n += 1
        return f"tick_{self.n}"

$DYN_COUNTER = SeqCounter()
c1 = $(echo $DYN_COUNTER)
c2 = $(echo $DYN_COUNTER)
ok("custom __str__ object detypes dynamically per subprocess call",
   c1 == "tick_1" and c2.startswith("tick_") and c2 != c1)

# 4. *PATH / *DIRS automatic list representation & colon-joined child detyping
ok("$PATH is a Python list", isinstance($PATH, list))
orig_path_len = len($PATH)
$PATH.append("/opt/mpsh_suite_bin")
eq("$PATH.append increases length", len($PATH), orig_path_len + 1)
ok("child process receives ':'-joined PATH string",
   "/opt/mpsh_suite_bin" in $(sh -c 'printf "%s" "$PATH"'))
$PATH.pop()

# 5. @.env.swap() & @.env.DELETE_VAR (normal exit + exception unwind!)
$OUTER_VAR = "keep_me"
$SECRET_TOKEN = "top_secret"

with @.env.swap(OUTER_VAR="temporary", SECRET_TOKEN=@.env.DELETE_VAR, ONLY_IN_SWAP="yes"):
    eq("swapped var inside with-block", $OUTER_VAR, "temporary")
    ok("DELETE_VAR masks variable inside @.env", "SECRET_TOKEN" not in @.env)
    eq("child process sees swapped & deleted env",
       $(sh -c 'printf "%s:%s:%s" "$OUTER_VAR" "${SECRET_TOKEN:-masked}" "$ONLY_IN_SWAP"'),
       "temporary:masked:yes")

eq("OUTER_VAR restored after normal swap exit", $OUTER_VAR, "keep_me")
eq("SECRET_TOKEN restored after normal swap exit", $SECRET_TOKEN, "top_secret")
ok("scoped var removed after normal swap exit", "ONLY_IN_SWAP" not in @.env)

caught = False
try:
    with @.env.swap(OUTER_VAR="broken", TEMP_LEAK="nope"):
        raise RuntimeError("mid-swap failure")
except RuntimeError:
    caught = True

ok("exception caught from inside @.env.swap", caught)
eq("OUTER_VAR restored even after exception unwind", $OUTER_VAR, "keep_me")
ok("TEMP_LEAK cleaned up even after exception unwind", "TEMP_LEAK" not in @.env)

# 6. Inline per-command $KEY=VAL and DELETE_VAR overrides
inline = $($FOO='inline_val' $SECRET_TOKEN=@.env.DELETE_VAR sh -c 'printf "%s|%s" "$FOO" "${SECRET_TOKEN:-gone}"')
eq("inline per-command env override and DELETE_VAR", inline, "inline_val|gone")
eq("inline override does not mutate parent $SECRET_TOKEN", $SECRET_TOKEN, "top_secret")

# 7. $UPDATE_OS_ENVIRON syncs @.env to os.getenv()
$UPDATE_OS_ENVIRON = True
$OS_SYNC_TEST = "synced_ok"
eq("$UPDATE_OS_ENVIRON syncs to Python os.getenv()", os.getenv("OS_SYNC_TEST"), "synced_ok")
del $OS_SYNC_TEST
$UPDATE_OS_ENVIRON = False

finish()
