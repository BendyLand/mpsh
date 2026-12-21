#!/usr/bin/env python3
# Suite 10: Interactive Controlling-PTY Job Control, Signals (Ctrl-C, Ctrl-Z, SIGPIPE), Multi-Job & Zombie Reaping
import fcntl
import os
import pty
import re
import select
import signal
import subprocess
import sys
import termios
import time

MPSH = os.environ["MPSH_BIN"]
TMP_WORK = os.environ["TMP_WORK"]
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


def is_pid_alive_or_zombie(pid: int) -> bool:
    """Return True if pid still exists in process table (including as a <defunct>/Z zombie)."""
    stat_path = f"/proc/{pid}/stat"
    if os.path.exists(stat_path):
        return True
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def wait_pid_gone(pid: int, timeout: float = 1.5) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not is_pid_alive_or_zombie(pid):
            return True
        time.sleep(0.03)
    return not is_pid_alive_or_zombie(pid)


master, slave = pty.openpty()


def child_setup():
    os.setsid()
    fcntl.ioctl(slave, termios.TIOCSCTTY, 0)


env = os.environ.copy()
env["HOME"] = os.path.join(TMP_WORK, "job_pty_home")
os.makedirs(env["HOME"], exist_ok=True)

proc = subprocess.Popen(
    [MPSH, "--no-rc"],
    stdin=slave,
    stdout=slave,
    stderr=slave,
    env=env,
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


def run_cmd(cmd: str, timeout: float = 4.0) -> str:
    os.write(master, (cmd + "\r").encode())
    return drain_until(PROMPT_MK, timeout=timeout)


PROMPT_MK = b"@\x1b[0m "
banner = drain_until(PROMPT_MK)
ok("interactive REPL prints startup banner and colored prompt", "mpsh 0.2.0" in banner)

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

# 2. Ctrl-C at idle prompt cancels partially typed line without exiting shell
os.write(master, b"echo SHOULD_NOT_RUN\x03")
after_ctrl_c = drain_until(PROMPT_MK, timeout=2.0)
alive_out = run_cmd("echo AFTER_SIGINT_ALIVE")
ok("Ctrl-C on unsubmitted prompt cancels line and leaves REPL alive",
   "SHOULD_NOT_RUN\r\nSHOULD_NOT_RUN" not in after_ctrl_c and "AFTER_SIGINT_ALIVE" in alive_out)

# 3. Ctrl-C interrupting an active foreground child process (`sleep`)
os.write(master, b"sh -c 'echo FG_CHILD_PID=$$; exec sleep 20'\r")
fg_start = drain_until(b"FG_CHILD_PID=", timeout=3.0) + drain_until(b"\n", timeout=1.0)
m_fg = re.search(r"FG_CHILD_PID=(\d+)", fg_start)
fg_pid = int(m_fg.group(1)) if m_fg else -1
time.sleep(0.05)  # allow exec sleep 20 to enter sleep
os.write(master, b"\x03")
drain_until(PROMPT_MK, timeout=3.0)
fg_died = (fg_pid > 0) and wait_pid_gone(fg_pid, timeout=1.5)
fg_rtn = run_cmd("print('SIGINT_RC=' + str(@.lastcmd.rtn))")
tty_check = run_cmd("sh -c 'stty size >/dev/null && echo FG_TTY_REGAINED'")
ok("Ctrl-C kills active foreground child, regains controlling TTY, and sets exit status 130",
   fg_died and "SIGINT_RC=130" in fg_rtn and "FG_TTY_REGAINED" in tty_check,
   f"fg_died={fg_died}, fg_rtn={fg_rtn!r}, tty={tty_check!r}")

# 4. Ctrl-C interrupting an active 2-stage foreground pipeline
os.write(master, b"sh -c 'echo PIPE_FG_READY; exec sleep 20' | cat\r")
drain_until(b"PIPE_FG_READY", timeout=3.0)
time.sleep(0.05)
os.write(master, b"\x03")
drain_until(PROMPT_MK, timeout=3.0)
pipe_rtn = run_cmd("print('PIPE_SIGINT_RC=' + str(@.lastcmd.rtn))")
ok("Ctrl-C interrupts active 2-stage foreground pipeline with status 130",
   "PIPE_SIGINT_RC=130" in pipe_rtn, repr(pipe_rtn))

# 5. Ctrl-C interrupting an infinite Python loop (`while True: pass`)
os.write(master, b"if True:\r")
drain_until(b"...")
os.write(master, b'print("PY_LOOP_ACTIVE")\r')
drain_until(b"...")
os.write(master, b"while True: pass\r")
drain_until(b"...")
os.write(master, b"\r")
drain_until(b"PY_LOOP_ACTIVE", timeout=3.0)
time.sleep(0.05)
os.write(master, b"\x03")
py_intr = drain_until(PROMPT_MK, timeout=3.0)
py_after = run_cmd("print('PY_RECOVERED', 19 + 23)")
ok("Ctrl-C interrupts Python 'while True: pass' with KeyboardInterrupt and recovers REPL",
   "KeyboardInterrupt" in py_intr and "PY_RECOVERED 42" in py_after,
   f"intr={py_intr!r}, after={py_after!r}")

# 6. Suspend & resume (`Ctrl-Z` / SIGTSTP -> `jobs` Stopped -> `bg %1` Running -> `fg %1`)
gate_file = os.path.join(TMP_WORK, "tstp_gate")
if os.path.exists(gate_file):
    os.unlink(gate_file)
os.write(
    master,
    f"sh -c 'echo TSTP_READY; while [ ! -f {gate_file} ]; do sleep 0.05; done; echo TSTP_RESUMED_OK'\r".encode(),
)
drain_until(b"TSTP_READY", timeout=3.0)
time.sleep(0.05)
os.write(master, b"\x1a")  # Ctrl-Z
tstp_out = drain_until(PROMPT_MK, timeout=3.0)
ok("Ctrl-Z suspends foreground job and prints Stopped notification",
   "Stopped" in tstp_out, repr(tstp_out))

jobs_stopped = run_cmd("jobs")
ok("'jobs' reports suspended job as Stopped",
   "[1]" in jobs_stopped and "Stopped" in jobs_stopped, repr(jobs_stopped))

bg_out = run_cmd("bg %1")
jobs_running = run_cmd("jobs")
ok("'bg %1' resumes stopped job in background as Running",
   "[1]" in bg_out and "Running" in jobs_running,
   f"bg={bg_out!r}, jobs={jobs_running!r}")

# Release gate after bringing job back to foreground via `fg %1`
os.write(master, b"fg %1\r")
time.sleep(0.08)
with open(gate_file, "w") as gf:
    gf.write("go\n")
fg_resumed = drain_until(PROMPT_MK, timeout=4.0)
ok("'fg %1' brings background job back to foreground until completion",
   "TSTP_RESUMED_OK" in fg_resumed and "no such job" not in fg_resumed,
   repr(fg_resumed))

# 7. Deterministic background '&', `jobs`, and `fg` (no timing race / false-pass)
bg_gate = os.path.join(TMP_WORK, "bg_fg_gate")
if os.path.exists(bg_gate):
    os.unlink(bg_gate)
bg_launch = run_cmd(
    f"sh -c 'while [ ! -f {bg_gate} ]; do sleep 0.05; done; echo BG_FINISHED_DETERMINISTIC' &"
)
ok("background job '&' prints job notification immediately", "[1]" in bg_launch, repr(bg_launch))

jobs_live = run_cmd("jobs")
ok("'jobs' deterministically lists Running background job",
   "[1]" in jobs_live and "Running" in jobs_live, repr(jobs_live))

os.write(master, b"fg\r")
time.sleep(0.08)
with open(bg_gate, "w") as gf:
    gf.write("done\n")
fg_live = drain_until(PROMPT_MK, timeout=4.0)
ok("'fg' deterministically waits for background job output",
   "BG_FINISHED_DETERMINISTIC" in fg_live and "no such job" not in fg_live,
   repr(fg_live))

# 8. SIGPIPE / broken-pipe handling in interactive PTY
sigpipe_out = run_cmd("sh -c 'while echo sigpipe_line; do :; done' | head -n 4")
sigpipe_rc = run_cmd("print('SP_RC=' + str(@.lastcmd.rtn))")
ok("SIGPIPE pipeline in interactive PTY exits cleanly with status 0",
   sigpipe_out.count("sigpipe_line") >= 4 and "BrokenPipeError" not in sigpipe_out and "SP_RC=0" in sigpipe_rc,
   f"out={sigpipe_out!r}, rc={sigpipe_rc!r}")

# 9. Multi-job management (%1/%2/%3), `kill %N`, and zombie reaping while sitting idle at prompt
j1_out = run_cmd("sleep 30 &")
j2_out = run_cmd("sleep 30 &")
j3_out = run_cmd("sleep 0.15 &")

m1 = re.search(r"\[1\]\s+(\d+)", j1_out)
m2 = re.search(r"\[2\]\s+(\d+)", j2_out)
m3 = re.search(r"\[3\]\s+(\d+)", j3_out)
pid1 = int(m1.group(1)) if m1 else -1
pid2 = int(m2.group(1)) if m2 else -1
pid3 = int(m3.group(1)) if m3 else -1

ok("launched 3 distinct background jobs [1], [2], [3]",
   pid1 > 0 and pid2 > 0 and pid3 > 0,
   f"j1={j1_out!r}, j2={j2_out!r}, j3={j3_out!r}")

# Do NOT send any input to mpsh! Verify pid3 is reaped while mpsh sits idle at prompt!
reaped_at_idle_prompt = wait_pid_gone(pid3, timeout=1.5)
ok("exited background job is reaped automatically without lingering as <defunct> zombie at idle prompt",
   reaped_at_idle_prompt, f"pid3={pid3}")

# Target %1 and %2 specifically via `kill %1` and `kill -9 %2`
kill1_out = run_cmd("kill %1")
killed1_gone = wait_pid_gone(pid1, timeout=1.5)
jobs_mid = run_cmd("jobs")
ok("'kill %1' terminates job %1 while leaving job %2 running",
   killed1_gone and "[2]" in jobs_mid and "Running" in jobs_mid,
   f"gone1={killed1_gone}, jobs_mid={jobs_mid!r}")

kill2_out = run_cmd("kill -9 %2")
killed2_gone = wait_pid_gone(pid2, timeout=1.5)
jobs_empty = run_cmd("jobs")
ok("'kill -9 %2' terminates job %2 and clears job table",
   killed2_gone and "Running" not in jobs_empty and "Stopped" not in jobs_empty,
   f"gone2={killed2_gone}, jobs_empty={jobs_empty!r}")

# 10. Ctrl-D on empty prompt exits cleanly with code 0
os.write(master, b"\x04")
rc = proc.wait(timeout=3.0)
os.close(master)
ok("Ctrl-D on empty prompt exits REPL cleanly with status 0", rc == 0, f"rc={rc}")

print(f"__SUITE_SUMMARY__ {PASSED} {FAILED}")
sys.exit(1 if FAILED else 0)
