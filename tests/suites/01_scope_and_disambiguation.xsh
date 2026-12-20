#!/usr/bin/env mpsh
# Suite 01: Scope Disambiguation, Local Shadowing, Closures & Operator Ambiguity
from testlib import ok, eq, contains, finish

# 1. Unbound command vs Python variable shadowing & del restoration
eq("unbound ls dispatches to shell command", $(ls -d .), ".")

ls = 10
l = 3
eq("bound ls variable performs Python subtraction", ls - l, 7)

del ls
del l
ls -d . > /dev/null
eq("del ls restores bare shell command dispatch", @.lastcmd.rtn, 0)

# 2. Function parameters shadowing shell commands must NOT leak out of def scope
def compute_offsets(ls, cp=4, cat=20):
    grep, rm = 15, 5
    base = (ls - cp) + (cat - rm) + (grep // 3)
    seq = [ls - i for i in range(3)]
    return base, seq

diff, seq = compute_offsets(10)
eq("def params/tuple-unpacked locals shadow ls/cp/cat/grep/rm for math", diff, 26)
eq("list comprehension inside def uses local ls", seq, [10, 9, 8])

# Bare top-level ls, cat, grep must still dispatch as shell commands after def ends!
ls -d . > /dev/null
eq("top-level ls still dispatches as shell after def(ls)", @.lastcmd.rtn, 0)
cat < /dev/null
eq("top-level cat still dispatches as shell after tuple-local cat", @.lastcmd.rtn, 0)

# 3. Nested closures with nonlocal mutating state across hybrid subprocess calls
def make_runner(prefix):
    calls = 0
    def run_one(label):
        nonlocal calls
        calls += 1
        return $(printf "%s-%d:%s" @(prefix) @(calls) @(label))
    return run_one

runner = make_runner("task")
eq("closure call 1 with subprocess capture", runner("alpha"), "task-1:alpha")
eq("closure call 2 with mutated nonlocal state", runner("beta"), "task-2:beta")

# 4. Python '|' (bitwise OR & set union) vs shell pipeline '|'
eq("Python bitwise OR on ints", 0b0101 | 0b1010, 0b1111)
eq("Python set union with '|'", {"vm", "gc"} | {"gc", "cli"}, {"vm", "gc", "cli"})
eq("shell pipeline with '|'", $(printf "hello\n" | tr "a-z" "A-Z"), "HELLO")

# 5. Multi-line bracketed Python expression with leading operators
matrix = [
    100 - 25,
    12 // 3,
    (1 << 4)
    | 0x03,
]
eq("multi-line Python list with leading '|' operator", matrix, [75, 4, 19])

# 6. Python builtin names that also exist as executables on $PATH (e.g. id)
py_id = id(matrix)
ok("id(obj) calls Python builtin id()", isinstance(py_id, int) and py_id > 0)
contains("id $(whoami) dispatches to /usr/bin/id", $(id $(whoami)), "uid=")
ok("id -u dispatches to /usr/bin/id CLI flag", int($(id -u)) >= 0)

# 7. Path division vs executable path & with/except 'as' local binding
class ValBox:
    def __init__(self, v):
        self.v = v
    def __enter__(self):
        return self.v
    def __exit__(self, t, v, tb):
        return False

def ctx_and_exc_math():
    out = []
    with ValBox(30) as cat:
        out.append(cat - 12)
    try:
        raise ValueError("7")
    except ValueError as ls:
        out.append(int(str(ls)) + 3)
    return out

eq("with-as and except-as bind local Python names without running shell", ctx_and_exc_math(), [18, 10])

finish()
