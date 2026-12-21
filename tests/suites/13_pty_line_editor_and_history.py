#!/usr/bin/env python3
# Suite 13: Interactive PTY Line Editor, History Persistence, Error Recovery & Unicode/CJK Alignment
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
import unicodedata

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


ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
PROMPT_MK = b"@\x1b[0m "


def strip_ansi(s: str) -> str:
    return ANSI_RE.sub("", s)


def display_cols(s: str) -> int:
    cols = 0
    for ch in s:
        if unicodedata.combining(ch):
            continue
        eaw = unicodedata.east_asian_width(ch)
        cols += 2 if eaw in ("W", "F") else 1
    return cols


def spawn_pty_repl(home_dir: str, cols: int = 100):
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, cols, 0, 0))

    def child_setup():
        os.setsid()
        fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

    env = os.environ.copy()
    env["HOME"] = home_dir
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
    return master, proc


def drain_until(master: int, marker: bytes, timeout: float = 4.0) -> str:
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


hist_home = os.path.join(TMP_WORK, "editor_hist_home")
os.makedirs(hist_home, exist_ok=True)

master, proc = spawn_pty_repl(hist_home, cols=100)
drain_until(master, PROMPT_MK)

# 1. Mid-line cursor movement: Left/Right arrows, Home/End (Ctrl-A/Ctrl-E), insert & Delete
# Start with `echo ac`, move Left (`\x1b[D`), insert `b` -> `echo abc`,
# Ctrl-A (`\x01`), move Right 5 (`\x1b[C` * 5), insert `MID_` -> `echo MID_abc`,
# Ctrl-E (`\x05`), append `_END` -> `echo MID_abc_END`
os.write(
    master,
    b"echo ac\x1b[Db\x01" + (b"\x1b[C" * 5) + b"MID_\x05_END\r",
)
out_mid = drain_until(master, PROMPT_MK)
ok("Left/Right arrows, Ctrl-A/Ctrl-E, and mid-line insertion",
   "MID_abc_END" in out_mid, repr(out_mid))

# Home (`\x1b[H`), End (`\x1b[F`), Delete (`\x1b[3~`), and mid-line Ctrl-D (`\x04`)
# Type `echo XYgoodZ`, Left 7 -> before `X`, Delete (`\x1b[3~`) removes `X`,
# Ctrl-D (`\x04`) removes `Y`, End (`\x1b[F`), Left 1, Delete removes `Z` -> `echo good`
os.write(
    master,
    b"echo XYgoodZ" + (b"\x1b[D" * 7) + b"\x1b[3~\x04\x1b[F\x1b[D\x1b[3~\r",
)
out_del = drain_until(master, PROMPT_MK)
ok("Home/End keys, Delete key (\\x1b[3~), and mid-line Ctrl-D",
   "\r\ngood\r\n" in out_del, repr(out_del))

# 2. Kill-line & word editing: Ctrl-K, Ctrl-U, Ctrl-W, Alt-B / Alt-F
# Type `echo alpha beta_drop`, Ctrl-W kills `beta_drop`, type `gamma_tail`,
# Alt-B (`\x1bb`), Left 0 -> before `gamma_tail`, Ctrl-K kills `gamma_tail`, type `omega` -> `echo alpha omega`
os.write(master, b"echo alpha beta_drop\x17gamma_tail\x1bb\x0bomega\r")
out_kw = drain_until(master, PROMPT_MK)
ok("Ctrl-W backward-kill-word, Alt-B backward-word, and Ctrl-K kill-to-end",
   "\r\nalpha omega\r\n" in out_kw, repr(out_kw))

# Ctrl-U kills from cursor back to start of line
os.write(master, b"discard_prefix_completely\x15echo KEPT_AFTER_CTRL_U\r")
out_cu = drain_until(master, PROMPT_MK)
ok("Ctrl-U kills from cursor to start of line",
   "\r\nKEPT_AFTER_CTRL_U\r\n" in out_cu and "discard_prefix" not in out_cu.split("\r\n")[1],
   repr(out_cu))

# 3. Long input line (>140 chars) exceeding 100-col terminal width with mid-line edit
long_payload = "L" * 65 + "_" + "R" * 65
# Type `echo <long_payload>`, Home (`\x1b[H`), Right 5 (`echo `), insert `WRAP_` -> `WRAP_<long_payload>`
os.write(master, f"echo {long_payload}".encode() + b"\x1b[H" + (b"\x1b[C" * 5) + b"WRAP_\r")
out_wrap = drain_until(master, PROMPT_MK)
ok("line exceeding 100-col terminal width wraps and edits cleanly",
   f"WRAP_{long_payload}" in out_wrap, repr(out_wrap))

# 4. History navigation (Up/Down arrows, draft preservation, multi-line recall, `history` builtin)
os.write(master, b"echo HIST_FIRST_ITEM\r")
drain_until(master, PROMPT_MK)
os.write(master, b"echo HIST_SECOND_ITEM\r")
drain_until(master, PROMPT_MK)

# Type a draft `echo DRAFT_SAVED`, press Up twice (`HIST_SECOND_ITEM`, `HIST_FIRST_ITEM`),
# then Down twice back to the saved draft, and press Enter!
os.write(master, b"echo DRAFT_SAVED\x1b[A\x1b[A\x1b[B\x1b[B\r")
out_draft = drain_until(master, PROMPT_MK)
ok("Up/Down history navigation preserves and restores unsubmitted draft line",
   "\r\nDRAFT_SAVED\r\n" in out_draft, repr(out_draft))

# Press Up x3 to recall `echo HIST_FIRST_ITEM` and execute it
os.write(master, b"\x1b[A\x1b[A\x1b[A\r")
out_recall = drain_until(master, PROMPT_MK)
ok("Up arrow recalls and executes earlier history entry",
   "\r\nHIST_FIRST_ITEM\r\n" in out_recall, repr(out_recall))

# Multi-line block history recall + `history` builtin listing
os.write(master, b"if True:\r")
drain_until(master, b"...")
os.write(master, b"ml_hist_val = 777\r")
drain_until(master, b"...")
os.write(master, b"\r")
drain_until(master, PROMPT_MK)

os.write(master, b"history\r")
hist_list = drain_until(master, PROMPT_MK)
ok("'history' builtin lists single-line and multi-line block entries",
   "HIST_FIRST_ITEM" in hist_list and "ml_hist_val = 777" in hist_list,
   repr(hist_list))

# 5. REPL syntax error recovery (unclosed quotes, malformed @(), bad redirections, aborted block)
os.write(master, b'echo "unclosed_quote_oops\r')
err_quote = drain_until(master, PROMPT_MK)
os.write(master, b"echo RECOVER_AFTER_QUOTE\r")
rec_quote = drain_until(master, PROMPT_MK)
ok("unclosed quote in REPL prints error and executes next command cleanly",
   "syntax error" in err_quote.lower() and "\r\nRECOVER_AFTER_QUOTE\r\n" in rec_quote,
   f"err={err_quote!r}, rec={rec_quote!r}")

os.write(master, b"echo @(1 + )\r")
err_at = drain_until(master, PROMPT_MK)
os.write(master, b"echo RECOVER_AFTER_AT\r")
rec_at = drain_until(master, PROMPT_MK)
ok("malformed '@(1 + )' prints SyntaxError and executes next command cleanly",
   "SyntaxError" in err_at and "\r\nRECOVER_AFTER_AT\r\n" in rec_at,
   f"err={err_at!r}, rec={rec_at!r}")

os.write(master, b"echo >\r")
err_redir = drain_until(master, PROMPT_MK)
os.write(master, b"echo RECOVER_AFTER_REDIR\r")
rec_redir = drain_until(master, PROMPT_MK)
ok("dangling redirection 'echo >' prints syntax error and executes next command cleanly",
   "syntax error" in err_redir.lower() and "\r\nRECOVER_AFTER_REDIR\r\n" in rec_redir,
   f"err={err_redir!r}, rec={rec_redir!r}")

# Abort multi-line continuation with Ctrl-C -> resets continuation state cleanly
os.write(master, b"def unfinished_fn(x):\r")
drain_until(master, b"...")
os.write(master, b"return x\x03")
drain_until(master, PROMPT_MK)
os.write(master, b"echo RECOVER_AFTER_MULTILINE_CTRL_C\r")
rec_ml = drain_until(master, PROMPT_MK)
ok("Ctrl-C inside multi-line block resets continuation state cleanly",
   "\r\nRECOVER_AFTER_MULTILINE_CTRL_C\r\n" in rec_ml, repr(rec_ml))

# 6. Unicode & CJK in PTY: Backspace, Left/Right mid-line editing, and CJK prompt width alignment
# Type `echo caféX` (`é` is 2-byte UTF-8) + `你好世界` (4 CJK chars, 3 bytes & 2 cols each):
# `echo café你好世界` -> Backspace x2 deletes `界` and `世` (6 bytes, 4 cols) -> `echo café你好`
# Left x2 moves before `你好`, Backspace x1 deletes `é` (2 bytes, 1 col) -> `echo caf你好`!
utf8_seq = "echo café你好世界".encode("utf-8") + b"\x7f\x7f\x1b[D\x1b[D\x7f\r"
os.write(master, utf8_seq)
out_utf8 = drain_until(master, PROMPT_MK)
ok("UTF-8 & CJK multi-byte Backspace and Left-arrow delete full codepoints cleanly",
   "\r\ncaf你好\r\n" in out_utf8, repr(out_utf8))

# Configure CJK + Greek symbol `$PROMPT = "你好 λ > "` (display width: 4 + 1 + 1 + 1 + 1 + 1 = 9 cols)
CJK_PROMPT_MK = "你好 λ > ".encode("utf-8")
os.write(master, '$PROMPT = "你好 λ > "\r'.encode("utf-8"))
drain_until(master, CJK_PROMPT_MK)

os.write(master, b"if True:\r")
cont_cjk = drain_until(master, b"...") + drain_until(master, b"    ", timeout=1.0)
cont_visible = strip_ansi(cont_cjk.split("\r\n")[-1])
expected_cols = display_cols("你好 λ > ") + 4  # 9 + 4 = 13
ok("CJK + Unicode prompt width aligns continuation '... ' to exact East Asian display columns",
   display_cols(cont_visible) == expected_cols,
   f"got {display_cols(cont_visible)} cols ({cont_visible!r}), expected {expected_cols}")
os.write(master, b"cjk_ok = 1\r")
drain_until(master, b"...")
os.write(master, b"\r")
drain_until(master, CJK_PROMPT_MK)

# Add recognizable last command before closing Session 1 so Session 2 can recall it from disk!
os.write(master, b"echo PERSISTED_ACROSS_SESSIONS_42\r")
drain_until(master, CJK_PROMPT_MK)

# Exit Session 1 cleanly via Ctrl-D (flushes ~/.mpsh_history to disk)
os.write(master, b"\x04")
rc1 = proc.wait(timeout=3.0)
os.close(master)

hist_file = os.path.join(hist_home, ".mpsh_history")
ok("Session 1 persisted ~/.mpsh_history to disk on clean exit",
   rc1 == 0 and os.path.isfile(hist_file), f"rc1={rc1}, exists={os.path.isfile(hist_file)}")

# 7. Session 2: fresh PTY process loads ~/.mpsh_history and recalls command with Up arrow
master2, proc2 = spawn_pty_repl(hist_home, cols=100)
drain_until(master2, PROMPT_MK)
os.write(master2, b"\x1b[A\r")
out_sess2 = drain_until(master2, PROMPT_MK)
ok("Session 2 recalls and runs persisted history command from Session 1 via Up arrow",
   "\r\nPERSISTED_ACROSS_SESSIONS_42\r\n" in out_sess2, repr(out_sess2))

os.write(master2, b"\x04")
proc2.wait(timeout=3.0)
os.close(master2)

print(f"__SUITE_SUMMARY__ {PASSED} {FAILED}")
sys.exit(1 if FAILED else 0)
