#!/usr/bin/env mpsh

# 1. Function parameter named 'ls' and 'cp' must do math, NOT spawn /bin/ls
def compute_offsets(ls, cp=4):
    base = ls - cp
    seq = [ls - i for i in range(3)]
    return base, seq

diff, items = compute_offsets(10)
assert diff == 6, f"Expected 6, got {diff}"
assert items == [10, 9, 8], f"Expected [10, 9, 8], got {items}"

# Top-level 'ls' should STILL work as a shell command afterward
top_check = $(ls -d .).strip()
assert top_check == ".", f"Expected '.', got {top_check!r}"

# 2. Closures with 'nonlocal' mutating state across hybrid subprocess calls
def make_runner(prefix):
    calls = 0
    def run_one(label):
        nonlocal calls
        calls += 1
        out = $(printf "%s-%d:%s" @(prefix) @(calls) @(label))
        return out.strip()
    return run_one

runner = make_runner("job")
assert runner("alpha") == "job-1:alpha"
assert runner("beta") == "job-2:beta"

# 3. Nested comprehension capturing subprocess output from local loop vars
words = ["one word", "two words", "three   spaces"]
lengths = [int($(printf "%s" @(w) | wc -c).strip()) for w in words]
assert lengths == [8, 9, 14], f"Unexpected lengths: {lengths}"

print("[PASS] test_scopes_and_closures.xsh")
