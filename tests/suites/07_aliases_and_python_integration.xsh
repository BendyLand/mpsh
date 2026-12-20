#!/usr/bin/env mpsh
# Suite 07: Aliases (String, List, Recursive, Callable Pipeline Stages), OOP/Generators & Introspection
from testlib import ok, eq, contains, finish

# 1. String, list, recursive alias chains & cycle termination
aliases["greet_base"] = "printf '%s_%s'"
aliases["greet_loud"] = ["greet_base", "LOUD"]
eq("recursive list -> string alias expansion", $(greet_loud world), "LOUD_world")

# Self-referential alias cycle must terminate cleanly (e.g. `alias ls='ls --color'`)
aliases["echo"] = ["echo", "[TAG]"]
eq("self-referential alias terminates without infinite loop", $(echo hi), "[TAG] hi")
del aliases["echo"]

# 2. Callable Python aliases: arities (0, 1, 2 args) & return conventions (None, int, str, tuple)
aliases["zero_arg_al"] = lambda: "from_zero\n"
eq("0-arg callable alias returning str", $(zero_arg_al), "from_zero")

aliases["one_arg_al"] = lambda args: f"cnt={len(args)}:{','.join(args)}\n"
eq("1-arg callable alias", $(one_arg_al a b c), "cnt=3:a,b,c")

aliases["tuple_ret_al"] = lambda args, stdin=None: ("tup_out\n", "tup_err\n", 4)
p_tup = !(tuple_ret_al)
eq("callable alias returning (out, err, rc) tuple",
   (p_tup.out, p_tup.err, p_tup.rtn), ("tup_out", "tup_err\n", 4))

# 3. @aliases.register (leading '_' stripped) & multi-stage shell pipelines (start / middle / end)
@aliases.register
def _sum_scale(args, stdin=None):
    nums = [int(t) for t in stdin.split()] if stdin is not None else [int(x) for x in args]
    scale = int(args[0]) if (stdin is not None and len(args) > 0) else 1
    print(sum(nums) * scale)
    return 0

eq("@aliases.register strips leading '_' for direct call", $(sum_scale 10 20 30), "60")
eq("callable alias as pipeline sink", $(printf "2\n4\n6\n8\n" | sum_scale 3), "60")

@aliases.register
def tag_lines(args, stdin=None):
    prefix = args[0] if args else "L"
    for ln in (stdin or "").splitlines():
        print(f"{prefix}:{ln.upper()}")

eq("callable alias in middle of 3-stage shell pipeline",
   $(printf "beta\nalpha\n" | tag_lines item | sort),
   "item:ALPHA\nitem:BETA\n")

eq("inline @(lambda ...) as pipeline stage",
   $(printf "hello" | @(lambda a, s=None: f"{s.strip()}-{a[0]}!") there),
   "hello-there!")

# 4. Custom Python context manager class + exception unwind across chdir
work = f"{$TMP_WORK}/oop_arena"
rm -rf @(work)
mkdir -p @(f"{work}/inner")
orig = $PWD

class PushDir:
    def __init__(self, target):
        self.target = target
        self.prev = None
    def __enter__(self):
        self.prev = $PWD
        cd @(self.target)
        return $PWD
    def __exit__(self, et, ev, tb):
        cd @(self.prev)
        return False

try:
    with PushDir(f"{work}/inner") as active:
        ok("PushDir.__enter__ changed directory", active.endswith("/oop_arena/inner"))
        touch visited.marker
        raise ValueError("unwind test")
except ValueError:
    pass

eq("PushDir.__exit__ restored $PWD on exception", $PWD, orig)
ok("shell command inside context manager ran before exception",
   p(f"{work}/inner/visited.marker").is_file() if False else (p"{}".format if False else pf"{work}/inner/visited.marker".is_file()))

# 5. Python generator driving shell file creation with early break
def gen_chunks(limit):
    a, b = 1, 2
    while a <= limit:
        yield f"chunk_{a:02d}.dat"
        a, b = b, a + b

created = []
for fn in gen_chunks(20):
    printf "%s\n" @(fn) > @(f"{work}/{fn}")
    created.append(fn)
    if len(created) == 4:
        break

eq("generator-driven shell loop created exact files",
   g`@(work)/*.dat` if False else sorted([x.split("/")[-1] for x in gf`{work}/*.dat`]),
   ["chunk_01.dat", "chunk_02.dat", "chunk_03.dat", "chunk_05.dat"])

# 6. @.imp inline module importer & ? introspection
dumped = @.imp.json.dumps({"imp": [1, 2]})
eq("@.imp.json.dumps inline import", dumped, '{"imp": [1, 2]}')

$INTROSPECT_ME = "hello_help"
help_out = $(./mpsh --no-rc -DINTROSPECT_ME=hello_help -c r'$INTROSPECT_ME?')
contains("? introspection prints variable metadata", help_out, "Name:        $INTROSPECT_ME")

finish()
