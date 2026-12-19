# mpsh — Xonsh-Inspired Hybrid Shell in C on MicroPython

`mpsh` is a native C implementation of the architecture described in `idea.md`: a fast POSIX shell and hybrid Python 3 shell host built on top of MicroPython (`py/` and `extmod/` left completely untouched), with feature parity modeled against Xonsh's specification.

## Architecture

1. **Untouched MicroPython Core (`micropython/py/`):** Compiles out-of-tree against MicroPython's core VM, POSIX VFS, and Unix port modules (`os`, `sys`, `time`, `json`, `re`, `io`, `math`, `random`, `termios`, `socket`, `ffi`, `readline`) into a ~685 KB standalone binary. Zero Xonsh code is included.
2. **Three-Path Native C Dispatcher ([src/transpile.c](src/transpile.c)):**
   - **Pure Shell Fast-Path:** Top-level shell commands and pipelines (`git status -s | head -n 5`, `cd ..`, redirections, `&&`/`||`, background jobs `&`) bypass the Python compiler completely and execute directly in the native C POSIX job controller ([src/jobs.c](src/jobs.c)).
   - **Pure Python Blocks:** Standard Python statements and multi-line blocks compile directly through `mp_lexer_new_from_str_len` $\rightarrow$ `mp_parse` $\rightarrow$ `mp_compile`.
   - **Hybrid Source-to-Source Transpiler:** Rewrites Xonsh hybrid syntax (`$VAR`, `${expr}`, `@(expr)`, `$(cmd)`, `!(cmd)`, `![cmd]`, `$[cmd]`, `@$(cmd)`, `g`...``, `r`...``, `m`...``, `p'...'`, `@.env`, `@.imp`, `@.lastcmd`, f-string Xonsh expressions, outer-product token splicing) into compact MicroPython calls backed by native C builtins ([src/xonsh_rt.c](src/xonsh_rt.c)).
3. **Nanosecond C Scope Disambiguation:** Uses `qstr_find_strn` + `mp_map_lookup` on `mp_globals_get()` / `mp_locals_get()` so `ls -l` dispatches as a shell command when `ls` is unbound, while `ls = 10; ls - 3` evaluates as Python math (`7`).

## Building & Testing

```bash
make -j4
make test
```

## Usage

```bash
# Interactive hybrid REPL
./mpsh

# Run a one-liner
./mpsh -c 'for f in g`src/*.c`: wc -l @(f)'

# Run a .xsh script with environment defines and positional $ARGS
./mpsh -DENV=dev script.xsh arg1 arg2

# Inspect how any line is classified / transpiled
./mpsh --dump-transpile 'git status -s | head -n 5'
./mpsh --dump-transpile 'files = $(@lines ls src); echo @(files[:2])'
```
