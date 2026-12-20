#!/usr/bin/env python3
# Suite 10: Interactive Controlling-PTY Job Control, SIGTTOU Race, Ctrl-C & Background Jobs
import fcntl
import os
import pty
import select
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


PROMPT_MK = b"@\x1b[0m "
banner = drain_until(PROMPT_MK)
ok("interactive REPL prints startup banner and colored prompt", "mpsh 0.1.0" in banner)

# 1. 30 rapid foreground TTY-touching commands (`stty size`) -> zero SIGTTOU stops
race_clean = True
race_detail = ""
for i in range(30):
    os.write(master, f"sh -c 'stty size >/dev/null && echo FG_OK_{i}'\r".encode())
    got = drain_until(f"FG_OK_{i}".encode(), timeout=3.0)
    if "Stopped" in got or f"FG_OK_{i}" not in got:
        race_clean = False
        race_detail = f"iteration {i}: {got!r}"
        break
    drain_until(PROMPT_MK, timeout=2.0)
ok("30 rapid foreground TTY spawns have zero SIGTTOU stops", race_clean, race_detail)

# 2. Ctrl-C at interactive prompt cancels partially typed line without exiting shell
os.write(master, b"echo SHOULD_NOT_RUN\x03")
after_ctrl_c = drain_until(PROMPT_MK, timeout=2.0)
os.write(master, b"echo AFTER_SIGINT_ALIVE\r")
alive_out = drain_until(PROMPT_MK, timeout=2.0)
ok("Ctrl-C cancels typed line and leaves interactive REPL alive",
   "SHOULD_NOT_RUN\r\nSHOULD_NOT_RUN" not in after_ctrl_c and "AFTER_SIGINT_ALIVE" in alive_out)

# 3. Background job '&', `jobs` listing, and `fg` wait
os.write(master, b"sh -c 'sleep 0.35; echo BG_FINISHED_OK' &\r")
bg_launch = drain_until(PROMPT_MK, timeout=2.0)
ok("background job '&' prints job notification immediately", "[1]" in bg_launch)

os.write(master, b"jobs\r")
jobs_out = drain_until(PROMPT_MK, timeout=2.0)
ok("'jobs' lists running background job", "Running" in jobs_out or "BG_FINISHED_OK" in jobs_out)

os.write(master, b"fg\r")
fg_out = drain_until(PROMPT_MK, timeout=3.0)
ok("'fg' brings job to foreground or reaps completed output",
   "BG_FINISHED_OK" in fg_out or "BG_FINISHED_OK" in jobs_out or "no such job" in fg_out)

# 4. Ctrl-D on empty prompt exits cleanly with code 0
os.write(master, b"\x04")
rc = proc.wait(timeout=3.0)
os.close(master)
ok("Ctrl-D on empty prompt exits REPL cleanly with status 0", rc == 0, f"rc={rc}")

print(f"__SUITE_SUMMARY__ {PASSED} {FAILED}")
sys.exit(1 if FAILED else 0)
