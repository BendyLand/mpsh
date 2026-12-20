#!/usr/bin/env mpsh

# 1. Python generator driving lazy subprocess work with early break
def fib_names(limit):
    a, b = 1, 2
    while a <= limit:
        yield f"chunk_{a:02d}.dat"
        a, b = b, a + b

work = "/tmp/mpsh_gen_test"
rm -rf @(work)
mkdir -p @(work)

created = []
for fname in fib_names(20):
    full = f"{work}/{fname}"
    printf "%s\n" @(fname) > @(full)
    created.append(fname)
    if len(created) == 5:
        break

on_disk = sorted($(ls @(work)).split())
assert on_disk == ["chunk_01.dat", "chunk_02.dat", "chunk_03.dat", "chunk_05.dat", "chunk_08.dat"], f"Got: {on_disk}"
rm -rf @(work)

# 2. Callable Python alias participating in shell invocations and pipelines
def _sum_ints(args, stdin=None):
    if stdin is not None:
        raw = stdin.read() if hasattr(stdin, "read") else str(stdin)
        nums = [int(tok) for tok in raw.split()]
    else:
        nums = [int(x) for x in args]
    scale = int(args[0]) if (stdin is not None and len(args) > 0) else 1
    print(sum(nums) * scale)
    return 0

aliases["sum-ints"] = _sum_ints

direct = $(sum-ints 10 20 30).strip()
assert direct == "60", f"Callable alias direct args failed: {direct!r}"

piped = $(printf "2\n4\n6\n8\n" | sum-ints 3).strip()
assert piped == "60", f"Callable alias stdin pipeline failed: {piped!r}"

print("[PASS] test_generators_and_callable_aliases.xsh")
