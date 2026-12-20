#!/usr/bin/env mpsh
# Suite 03: Python Splicing @(), Outer Products, Quoting, Escaping, F-Strings & Macros
from testlib import ok, eq, finish

# 1. @(expr) splicing scalars, bytes, lists, tuples, generators, and None
eq("@(bytes) decodes cleanly into argument", $(echo @(b"raw_bytes")), "raw_bytes")
eq("@(generator) splices lazy sequence", $(showcmd @(i * i for i in range(4))), "['0', '1', '4', '9']")
eq("@(tuple) and @(None) splice 2 and 0 args", $(showcmd @("a", 7) @(None) tail), "['a', '7', 'tail']")

# 2. Custom class without __iter__ must splice as single str(obj), while custom __iter__ splices items
class SingleToken:
    def __str__(self):
        return "one_token"

class MultiTokens:
    def __iter__(self):
        yield "t1"
        yield "t2"

eq("non-iterable class instance splices as single str()", $(showcmd @(SingleToken())), "['one_token']")
eq("custom __iter__ class splices yielded items", $(showcmd @(MultiTokens())), "['t1', 't2']")
eq("PosixPath splices as single path argument", $(showcmd @(p"/tmp/demo")), "['/tmp/demo']")

# 3. Adjacent @() outer-product concatenation
eq("prefix@([1,2])suffix outer product", $(showcmd a@([1, 2])b), "['a1b', 'a2b']")
eq("2x2 @() cartesian outer product", $(showcmd @(["x", "y"])_@([1, 2])), "['x_1', 'x_2', 'y_1', 'y_2']")

# 4. Quoting, empty arguments, $VAR / ${VAR} in quotes, raw r'...', and \$ escaping
$TAG = "v1"
eq("empty double and single quotes preserve empty argv slots", $(showcmd "" '' "a b"), "['', '', 'a b']")
eq("quoted $TAG and ${TAG}_rc expand defined env vars", $(echo "$TAG" "${TAG}_rc"), "v1 v1_rc")
eq("raw r'$TAG' and escaped \\$TAG prevent env expansion", $(echo r"$TAG" \$TAG "\$TAG"), "$TAG $TAG $TAG")
eq("undefined $NO_SUCH_MPSH_VAR unquoted becomes empty arg", $(showcmd $NO_SUCH_MPSH_VAR), "['']")
eq("'#' inside quotes is literal while trailing '#' is comment",
   $(printf "%s" "hash#in#quotes"), "hash#in#quotes") # trailing comment with $(1/0)

# 5. Triple-quoted Python strings containing shell syntax must NEVER execute
sentinel = f"{$TMP_WORK}/must_not_exist_sentinel"
trap = """
$(touch /tmp/mpsh_never_touch_this)
ls -la | grep foo
@(1 / 0)
"""
ok("triple-quoted string preserves literal $() text", "$(touch" in trap)
ok("triple-quoted string did not execute $()", not p"/tmp/mpsh_never_touch_this".exists())

# 6. Hybrid f-strings & f"{expr=}" debug specifier
$WHO = "hybrid"
f_res = f"mode={$WHO}, sum={10 + 5}, cmd={$(printf 'sub_ok')}"
eq("f-string evaluates $ENV, Python math, and $(cmd)", f_res, "mode=hybrid, sum=15, cmd=sub_ok")
eq("f-string debug specifier f'{$WHO=}'", f"{$WHO=}", "$WHO='hybrid'")

# 7. Raw expression macro @!(expr) and subprocess '!' raw rest-of-line
eq("@!(expr) captures unevaluated expression source", $(echo @!(2 + 2 * 5)), "2 + 2 * 5")
eq("cmd! raw rest-of-line passes literal text", $(showcmd echo!x + y | z), "['echo', 'x + y | z']")

finish()
