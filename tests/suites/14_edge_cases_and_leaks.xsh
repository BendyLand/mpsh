#!/usr/bin/env mpsh
# Suite 14: Data Edge Cases, Binary Output, Nasty Filenames/Env & File Descriptor Leak Checks
import gc
import os
from testlib import ok, eq, finish

work = f"{$TMP_WORK}/edge_arena"
rm -rf @(work)
mkdir -p @(work)
orig_dir = $PWD
cd @(work)

# 1. File descriptor leak check across 60+ pipelines, redirections, subshells, $(), !(), @$()
def count_open_fds():
    if p"/proc/self/fd".is_dir():
        # Open + iterate + close directory via ilistdir; subtract the directory fd itself
        entries = [e[0] for e in os.ilistdir("/proc/self/fd")]
        return len(entries)
    # Portable fallback if /proc/self/fd is not mounted
    cnt = 0
    for fd in range(256):
        try:
            os.stat(f"/dev/fd/{fd}")
            cnt += 1
        except OSError:
            pass
    return cnt

@aliases.register
def _fd_alias(args, stdin=None):
    return (stdin or "").strip() + "_ok\n"

# Warm up allocator / stdio / GC once before baseline snapshot
_ = $(printf "warmup\n" | tr "a-z" "A-Z")
gc.collect()
fd_baseline = count_open_fds()

for i in range(60):
    # Multi-stage pipeline capture with callable alias stage
    s = $(printf "item_%d\n" @(i) | tr "a-z" "A-Z" | fd_alias)
    # Awaited CommandPipeline
    p1 = !(sh -c "printf 'o'; printf 'e' >&2")
    _ = (p1.rtn, p1.out, p1.err)
    # Unawaited CommandPipeline (relies on finalizer cleanup)
    p2 = !(true)
    p2 = None
    # Redirections (including failed redirection)
    printf "line_%d\n" @(i) > @(f"{work}/fd_tmp.txt")
    _ = $(cat < @(f"{work}/fd_tmp.txt"))
    _ = !(echo nope > /no/such/mpsh_fd_leak_dir/x.txt)
    # Subshell + token injection
    if i % 10 == 0:
        _ = $((cd @(work); printf "sub_ok"))
        _ = $(showcmd @$(printf "a b\n"))

p1 = None
_ = None
gc.collect()
fd_after = count_open_fds()
eq("zero file descriptor leaks after 60+ pipelines/redirections/subshells/captures",
   fd_after, fd_baseline)

# 2. Non-UTF-8 / binary stdout & stderr capture (invalid UTF-8 bytes + embedded NULs)
bin_cmd = !(printf '\377\376\000\001\200\303')
eq("!(...).raw_out preserves exact binary & NUL bytes without UnicodeDecodeError",
   bin_cmd.raw_out, b"\xff\xfe\x00\x01\x80\xc3")

bin_err = !(sh -c "printf '\\377\\000\\376' >&2")
eq("!(...).raw_err preserves exact binary & NUL bytes",
   bin_err.raw_err, b"\xff\x00\xfe")

# Accessing .out / str() / $(...) on non-UTF-8 bytes must not raise UnicodeDecodeError
no_decode_crash = True
try:
    _ = bin_cmd.out
    _ = str(bin_cmd)
    _ = $(printf '\377\376\200abc')
except Exception as e:
    no_decode_crash = False
ok("accessing .out / str() / $() on non-UTF-8 output does not raise UnicodeDecodeError",
   no_decode_crash)

# 3. Nasty filenames: spaces, single/double quotes, $, glob metacharacters (*, ?, [a]), UTF-8 & CJK
nasty_dir = f"{work}/nasty_files"
mkdir -p @(nasty_dir)
cd @(nasty_dir)

nasty_names = [
    "spaces in file name.txt",
    "single'quote'file.txt",
    'double"quote"file.txt',
    "dollar$literal$100.txt",
    "glob_*_qmark_?_class_[a].txt",
    "utf8_café_你好_🚀.txt",
]

# Create decoy file `glob_X_qmark_Y_class_a.txt` to ensure glob metachars in filenames do NOT accidentally expand!
printf "DECOY\n" > glob_X_qmark_Y_class_a.txt

for idx, fname in enumerate(nasty_names):
    payload = f"payload_{idx}:{fname}"
    printf "%s" @(payload) > @(fname)
    got = $(cat < @(fname))
    eq(f"round-trip write/read nasty filename {fname!r}", got, payload)

# Verify quoted literal access to special filenames without globbing or $ expansion
eq("quoted glob metachar filename accesses literal file, not decoy",
   $(cat "glob_*_qmark_?_class_[a].txt"), "payload_4:glob_*_qmark_?_class_[a].txt")
eq("raw-quoted dollar filename preserves literal '$'",
   $(cat r'dollar$literal$100.txt'), "payload_3:dollar$literal$100.txt")
eq("UTF-8 & CJK filename matched by g`utf8_*` glob",
   list(g`utf8_*`), ["utf8_café_你好_🚀.txt"])

# 4. Nasty environment variable values (embedded newlines, multiple '=' signs, quotes, UTF-8)
$NASTY_MULTILINE = "row1=a=b\nrow2==c\nrow3='quoted' \"dq\" 你好"
child_val = $(sh -c r'printf "%s" "$NASTY_MULTILINE"')
eq("env var with newlines, '=' signs, quotes, and CJK transmitted intact to child",
   child_val, "row1=a=b\nrow2==c\nrow3='quoted' \"dq\" 你好")

with @.env.swap(INLINE_EQ="x=1=2\ny=3=4"):
    eq("env.swap preserves multiline & '=' env var",
       $(sh -c r'printf "%s" "$INLINE_EQ"'), "x=1=2\ny=3=4")

del $NASTY_MULTILINE

# 5. Bare '@' and '$' tokens inside hybrid subprocess arguments (e.g. user@host, git@..., lone $)
eq("bare '@' and '$' inside hybrid $() arguments transpile and pass literally",
   $(echo user@example.com git@host:repo.git $), "user@example.com git@host:repo.git $")

cd @(orig_dir)
finish()
