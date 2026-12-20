# mpsh

`mpsh` is a fast, Xonsh-inspired hybrid POSIX shell and Python 3 environment written in C on top of **MicroPython**. It compiles into a ~700 KB standalone binary that starts in **~1.7 ms**, letting you mix standard POSIX shell pipelines, Python 3 control flow, and Xonsh hybrid expressions at the interactive prompt or in `.xsh` scripts without the startup or per-command overhead of a pure-Python shell parser.

## Architecture

- **Untouched MicroPython VM Core:** Builds out-of-tree against MicroPython's C compiler/VM (`py/`), POSIX VFS (`extmod/`), and Unix port modules (`os`, `sys`, `time`, `json`, `re`, `io`, `math`, `random`, `termios`, `socket`, `ffi`, `_thread`) without modifying MicroPython's core grammar or parser.
- **Three-Path Native C Dispatcher ([src/transpile.c](src/transpile.c)):**
  1. **Pure Shell Fast-Path:** Top-level shell commands and pipelines (`git status -s | head -n 5`, `cd ..`, redirections, `&&`/`||`, background jobs `&`) bypass the Python compiler entirely and execute directly in the native C POSIX job controller ([src/jobs.c](src/jobs.c)).
  2. **Pure Python Blocks:** Standard Python statements, functions, classes, and multi-line blocks pass straight into MicroPython's C lexer and bytecode compiler (`mp_parse` $\rightarrow$ `mp_compile`).
  3. **Hybrid Source-to-Source Transpiler:** Rewrites hybrid Python/shell statements and expressions into compact MicroPython calls backed by native C runtime types and builtins ([src/xonsh_rt.c](src/xonsh_rt.c)).
- **Nanosecond C Scope Disambiguation:** Resolves ambiguous expressions like `ls -l` vs. `ls - 3` or `bin/tool` vs. `a / b` by querying MicroPython's live `mp_globals_get()` / `mp_locals_get()` hash maps directly in C (`qstr_find_strn` + `mp_map_lookup`). Unbound identifiers dispatch as shell commands; live Python variables evaluate as Python expressions.

## Features

### Subprocess & Hybrid Operators
- `$(cmd)` — Capture `stdout` as a `str` (supports `@lines` and `@json` decorators: `$(@lines ls src)`, `$(@json cat config.json)`).
- `!(cmd)` — Non-blocking captured `CommandPipeline` object (`.out`, `.output`, `.err`, `.raw_out`, `.rtn`/`.returncode`, `.end()`, truthiness on exit code `0`, `int()`/`str()`/`==` casting, line iteration).
- `![cmd]` — Stream output to terminal and return a `CommandPipeline` (captures `.out` too when `$XONSH_CAPTURE_ALWAYS = True`).
- `$[cmd]` — Stream directly to terminal and return `None`.
- `@$(cmd)` — Capture `stdout`, split shell-aware tokens, and splice into command arguments.
- `@(expr)` — Evaluate any Python expression and splice into arguments (strings, numbers, lists, tuples, generators, callables in pipeline stages, and outer-product adjacent tokens such as `a@([1, 2])b` $\rightarrow$ `a1b a2b`).
- `@!(expr)` and `cmd! raw args` — Raw expression source capture and literal rest-of-line subprocess macros.
- F-strings with hybrid expressions: `f"user={$USER}, branch={$(git branch --show-current)}"`.

### Environment, Paths, Globbing & Session (`@`)
- **Typed Environment (`@.env`):** Read, assign, and delete via `$VAR`, `${expr}`, `del $VAR`, and walrus `($VAR := val)`. `*PATH` and `*DIRS` variables behave as Python lists (`$PATH.append('/opt/bin')`) and detype automatically to `:`-joined strings for child processes.
- **Scoped Overrides:** `with @.env.swap(LANG='C', SECRET=@.env.DELETE_VAR):` and inline per-command prefixes `$FOO=bar $SECRET=@.env.DELETE_VAR cmd`.
- **Globbing & `XonshList`:** Normal and recursive globs (``g`**/*.c` ``), regex globs (`` `a(a+|b+)a` `` / ``r`\w+\.c` ``), capture-group match globs (``m`src/(.*)\.c` ``), formatted globs (``gf`{prefix}*` ``), and custom `@func`pat`` search, returning chainable `XonshList` objects (`.files()`, `.dirs()`, `.exists()`, `.visible()`, `.hidden()`, `.paths()`, `.select()`, `.filter()`, `.unique()`, `.sorted()`).
- **Path Literals:** `p'/path/to/file'` and `pf'{base}/sub'` returning `PosixPath` objects (`/` join operator, `.exists()`, `.is_file()`, `.is_dir()`, `.name`, `.stem`, `.suffix`, `.parent`, `.expanduser()`, `.resolve()`).
- **Session Helpers:** `@.imp.<module>` inline dynamic importer (`@.imp.json.dumps(...)`), `@.lastcmd` for the previous pipeline result, `aliases` dictionary + `@aliases.register` decorator, and `?` object/env introspection (`$PATH?`, `range?`).

### Interactive Shell, Job Control & Tab Completion
- **POSIX Job Control:** Multi-stage pipelines (`|`, `e>p`, `a>p`), POSIX and Xonsh redirections (`>`, `>>`, `<`, `o>`, `e>`, `2>`, `a>`, `&>`, `2>&1`, `e>o`, `o>e`), logical chains (`&&`, `||`, `;`), subshells `(...)`, background jobs `&`, and `jobs` / `fg` / `bg`.
- **Directory Stack & Builtins:** `cd` (with `cd -`, `$CDPATH`, and `$AUTO_PUSHD`), `pushd`, `popd`, `dirs`, `export`, `unset`, `which`, `showcmd`, `history`, `exit`.
- **Context-Aware Tab Completion ([src/complete.c](src/complete.c), [src/readline_mpsh.c](src/readline_mpsh.c)):** Completes commands, aliases, `$PATH` executables, file/directory paths (preserving `~/` and `$VAR/` prefixes and auto-quoting spaces), `cd` directories, `$ENV`/`${ENV}` variables, `import` modules, `source-bash` flags, and live Python/`@.` dotted attributes, with longest-common-prefix expansion and a multi-column candidate grid.
- **Multi-Line Block Editing:** Right-aligns continuation prompts (`... `) to the exact visual column of the primary prompt, auto-indents after `:` headers and open `(`, `[`, `{` brackets, auto-dedents after `return`/`break`/`continue`/`raise`/`pass`, live-dedents `else:`/`elif`/`except`/`finally:`/`case` and closing `)`/`]`/`}` in place, supports 4-space tab-stop `Backspace`/`Tab` and `Shift-Tab` dedent anywhere on the line, and submits blocks on a single `Enter` from an auto-indented blank line.
- **Startup & History:** Loads `~/.mpshrc` (or `~/.mpshrc.xsh`), persists history to `~/.mpsh_history`, and supports custom string or callable `$PROMPT`.

### Bash Compatibility (`source-bash`)
Import your existing Bash aliases, custom functions, and environment exports by adding `source-bash` to `~/.mpshrc`:

```xonsh
# ~/.mpshrc
source-bash ~/.bashrc
```

- **Simple aliases** (`alias ll='ls -la'`) run directly via `execve` with zero Bash overhead.
- **Complex aliases & Bash functions** (using `[[ ... ]]`, `${1:-default}`, `local`, pipes, or private helper functions/variables) are wrapped as callables that sync post-call `$PWD` (so `mkcd` works) and `export` changes back into `mpsh`. Includes automatic `zoxide` directory-change hook integration when `zoxide` is detected.
- **Transitive `mtime` Cache (`~/.cache/mpsh/`):** Tracks `mtime` and size of `~/.bashrc` and every file it sources (such as `~/.bash_aliases`). Warm startups load from cache in **< 0.1 ms** without spawning `bash`, and editing any watched file invalidates the cache automatically (`source-bash --reload` forces a refresh).

## Building & Testing

Ensure a checkout of [MicroPython](https://github.com/micropython/micropython) is present at `./micropython` (plus system `gcc` and `libffi-dev`), then build and run the test suite:

```bash
git clone --depth 1 https://github.com/micropython/micropython.git micropython   # if not already present
make -j4
make test
```

### Cross-Platform Release Archives

To cross-compile standalone release binaries for **Linux** (static `musl`), **macOS**, and **Windows** across both **`x86_64`** and **`arm64`** and bundle each into `dist/mpsh-<version>-<os>-<arch>.tar.gz` (requires [Zig](https://ziglang.org/download/) `>= 0.12` on `PATH`):

```bash
make release
# or directly:
./scripts/build_releases.sh               # builds all 6 targets + dist/SHA256SUMS
./scripts/build_releases.sh --version 0.2.0 linux-x86_64 macos-arm64
```

## Usage

```bash
# Start interactive hybrid shell
./mpsh

# Execute a hybrid one-liner
./mpsh -c 'for f in g`src/*.c`: wc -l @(f)'

# Run a .xsh script with startup env defines and positional $ARGS ($ARG1, $ARG2, ...)
./mpsh -DENV=dev script.xsh arg1 arg2

# Inspect how a line is classified ([PURE_SHELL] vs transpiled MicroPython)
./mpsh --dump-transpile 'git status -s | head -n 5'
./mpsh --dump-transpile 'files = $(@lines ls src); echo @(files[:2])'
```
