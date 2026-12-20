#!/usr/bin/env python3
# Suite 12: Interactive PTY Multi-Line Block Editor (Alignment, Auto-Indent, Auto-Dedent, Shift-Tab)
import fcntl
import os
import pty
import re
import select
import struct
import subprocess
import sys
import termios
import time

MPSH = os.environ["MPSH_BIN"]
PASSED = 0
FAILED = 0


def ok(name, cond, detail=""):
    global PASSED, FAILED
    if cond:
        print(f"  [PASS] {name}")
        PASSED += 1
    else:
        print(f"  [FAIL] {name}" + (f" ({detail})" if detail else ""))
        FAILED += 1


master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))


def child_setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)


proc = subprocess.Popen(
    [MPSH, "--no-rc"],
    stdin=slave,
    stdout=slave,
    stderr=slave,
    preexec_fn=child_setup,
    close_fds=True,
)
os.close(slave)

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
PROMPT_MK = b"@\x1b[0m "


def strip_ansi(s: str) -> str:
    return ANSI_RE.sub("", s)


def drain_until(marker: bytes, timeout: float = 4.0) -> str:
    buf = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        r, _, _ = select.select([master], [], [], 0.03)
        if r:
            try:
                chunk = os.read(master, 4096)
                if not chunk:
                    break
                buf += chunk
                if marker in buf:
                    return buf.decode("utf-8", "replace")
            except OSError:
                break
    return buf.decode("utf-8", "replace")


banner_and_ps1 = drain_until(PROMPT_MK)
ps1_visible = strip_ansi(banner_and_ps1.splitlines()[-1])
ps1_cols = len(ps1_visible)

# 1. Continuation prompt `... ` column alignment + 4-space auto-indent after `def ...:`
os.write(master, b"def classify(nums):\r")
cont1 = drain_until(b"...") + drain_until(b"    ", timeout=1.0)
cont1_line = strip_ansi(cont1.split("\r\n")[-1])
ok("continuation prompt '... ' right-aligns to PS1 column + 4-space auto-indent",
   len(cont1_line) == ps1_cols + 4,
   f"got {len(cont1_line)} ({cont1_line!r}), expected {ps1_cols + 4}")

# 2. Nested for/if, live auto-dedent on `else:`, smart 4-space Backspace x2, `return` dedent, single-Enter submit
os.write(master, b"out = []\r")
drain_until(b"...")
os.write(master, b"for n in nums:\r")
drain_until(b"...")
os.write(master, b"if n % 2 == 0:\r")
drain_until(b"...")
os.write(master, b'out.append("E")\r')
drain_until(b"...")
os.write(master, b"else:\r")
drain_until(b"...")
os.write(master, b'out.append("O")\r')
drain_until(b"...")
os.write(master, b'\x7f\x7freturn "-".join(out)\r')
drain_until(b"...")
os.write(master, b"\r")
drain_until(PROMPT_MK)

os.write(master, b"print(classify([1, 2, 3, 4]))\r")
res = drain_until(PROMPT_MK)
ok("live 'else:' auto-dedent, smart Backspace, 'return' dedent, and single-Enter submit",
   "O-E-O-E" in res, repr(res))

# 3. Bracket continuation `[` auto-indent and `]` auto-dedent
os.write(master, b"items = [\r")
drain_until(b"...")
os.write(master, b'"alpha",\r')
drain_until(b"...")
os.write(master, b'"beta",\r')
drain_until(b"...")
os.write(master, b"]\r")
drain_until(PROMPT_MK)

# 4. Shift-Tab (`\x1b[Z`) live 4-space dedent
os.write(master, b"if True:\r")
drain_until(b"...")
os.write(master, b"    x_st = 99\x1b[Z\r")
drain_until(b"...")
os.write(master, b"\r")
drain_until(PROMPT_MK)

os.write(master, b"print(items, x_st)\r")
res2 = drain_until(PROMPT_MK)
ok("open/close bracket auto-indent/dedent and Shift-Tab dedent",
   "['alpha', 'beta'] 99" in res2, repr(res2))

# 5. Triple-quoted multi-line string preserves empty blank lines without premature submission
os.write(master, b'doc = """line_a\r')
drain_until(b"...")
os.write(master, b"\r")  # blank line INSIDE triple-quoted string must NOT terminate block!
drain_until(b"...")
os.write(master, b'line_b"""\r')
drain_until(PROMPT_MK)

os.write(master, b"print(repr(doc))\r")
res3 = drain_until(PROMPT_MK)
ok("blank line inside triple-quoted string preserved without premature submit",
   r"'line_a\n\nline_b'" in res3, repr(res3))

os.write(master, b"exit\r")
proc.wait(timeout=3.0)
os.close(master)

print(f"__SUITE_SUMMARY__ {PASSED} {FAILED}")
sys.exit(1 if FAILED else 0)
