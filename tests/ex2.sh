#!/usr/bin/env mpsh

# 1. Python '|' (bitwise OR & set union) vs shell pipeline '|'
flags = 0b0101 | 0b1010
assert flags == 0b1111, f"Bitwise OR broken: {flags}"

s1 = {"ast", "vm"}
s2 = {"vm", "lsp"}
merged = s1 | s2
assert merged == {"ast", "vm", "lsp"}, f"Set union broken: {merged}"

piped = $(printf "hello world\n" | tr "a-z" "A-Z").strip()
assert piped == "HELLO WORLD", f"Shell pipe broken: {piped!r}"

# 2. Triple-quoted strings containing fake shell traps that must NOT execute
trap_doc = """
ls -la | grep nonexistent
$(touch /tmp/mpsh_must_never_exist)
@(1 / 0)
"""
assert "$(touch" in trap_doc
assert not !(test -e /tmp/mpsh_must_never_exist), "Triple-quoted string executed $()!"

# 3. Multi-line bracketed Python expressions with operators at line starts/ends
matrix = [
    100 - 25,
    12 / 3,
    (1 << 4)
    | 0x03,
]
assert matrix == [75, 4.0, 19], f"Multi-line list broken: {matrix}"

# 4. '#' inside quotes vs trailing Python/shell comments
raw = $(printf "%s" "hash#inside#quotes").strip() # trailing comment with $(false)
assert raw == "hash#inside#quotes", f"Hash quoting broken: {raw!r}"

print("[PASS] test_multiline_and_operators.xsh")
