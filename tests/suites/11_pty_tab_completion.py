#!/usr/bin/env python3
# Suite 11: Interactive PTY Context-Aware Tab Completion
import fcntl
import os
import pty
import select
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


comp_dir = os.path.join(TMP_WORK, "tab_suite_arena")
os.makedirs(os.path.join(comp_dir, "only_subdir"), exist_ok=True)
with open(os.path.join(comp_dir, "only_file.txt"), "w") as f:
    f.write("hello_tab\n")
with open(os.path.join(comp_dir, "space file.txt"), "w") as f:
    f.write("spaced_payload\n")
with open(os.path.join(comp_dir, "multi_alpha.log"), "w") as f:
    f.write("alpha_val\n")
with open(os.path.join(comp_dir, "multi_beta.log"), "w") as f:
    f.write("beta_val\n")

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

PROMPT_MK = b"@\x1b[0m "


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


drain_until(PROMPT_MK)


def run_cmd(s: str) -> str:
    os.write(master, (s + "\r").encode())
    return drain_until(PROMPT_MK)


run_cmd(f"cd {comp_dir}")
run_cmd("aliases['uniq_hello_al'] = 'echo ALIAS_TAB_WIN'")
run_cmd("$UNIQ_TAB_VAR = 'ENV_TAB_WIN'")

# 1. Alias completion in command position
os.write(master, b"uniq_hel\t\r")
out = drain_until(PROMPT_MK)
ok("command-position alias Tab completion", "ALIAS_TAB_WIN" in out, repr(out))

# 2. Filename with spaces auto-quoting
os.write(master, b"cat sp\t\r")
out = drain_until(PROMPT_MK)
ok("filename with spaces auto-quoted on Tab", "spaced_payload" in out, repr(out))

# 3. `cd` completes directories ONLY (ignores `only_file.txt`)
os.write(master, b"cd only_\t\r")
drain_until(PROMPT_MK)
pwd_out = run_cmd("pwd")
ok("'cd' Tab completion filters for directories only", "only_subdir" in pwd_out, repr(pwd_out))
run_cmd("cd ..")

# 4. $ENV and ${ENV} variable name completion
os.write(master, b"echo $UNIQ_TAB_\t\r")
out1 = drain_until(PROMPT_MK)
os.write(master, b"echo ${UNIQ_TAB_\t\r")
out2 = drain_until(PROMPT_MK)
ok("$ENV and ${ENV} Tab completion", "ENV_TAB_WIN" in out1 and "ENV_TAB_WIN" in out2)

# 5. `source-bash --` flag completion
os.write(master, b"source-bash --no-over\t --help\r")
sb_out = drain_until(PROMPT_MK)
ok("'source-bash --flag' Tab completion", "--no-overwrite-aliases" in sb_out, repr(sb_out))

# 6. Python `import` module completion
run_cmd("import js\t")
imp_out = run_cmd("print(json.dumps({'ok': 7}))")
ok("Python 'import <mod>' Tab completion", '{"ok": 7}' in imp_out, repr(imp_out))

# 7. Live Python / @.env dotted attribute completion
os.write(master, b"print(@.env.DEL\t)\r")
attr_out = drain_until(PROMPT_MK)
ok("live '@.env.<attr>' dotted Tab completion", "<DELETE_VAR>" in attr_out, repr(attr_out))

# 8. Longest Common Prefix (LCP) expansion + multi-column candidate grid
os.write(master, b"cat mul\t")
grid = drain_until(b"multi_beta.log")
ok("ambiguous Tab expands LCP and displays candidate grid",
   "multi_alpha.log" in grid and "multi_beta.log" in grid, repr(grid))
drain_until(b"cat multi_")
os.write(master, b"a\t\r")
lcp_out = drain_until(PROMPT_MK)
ok("follow-up char + Tab after LCP completes target file", "alpha_val" in lcp_out, repr(lcp_out))

os.write(master, b"exit\r")
proc.wait(timeout=3.0)
os.close(master)

print(f"__SUITE_SUMMARY__ {PASSED} {FAILED}")
sys.exit(1 if FAILED else 0)
