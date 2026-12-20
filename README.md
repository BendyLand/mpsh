# mpsh

`mpsh` is a fast, Xonsh-inspired hybrid shell that lets you mix POSIX shell commands and Python 3 in the same prompt or script. Built in C on top of MicroPython, it compiles to a ~700 KB standalone binary and starts in under 2 ms.

```python
# Run regular shell pipelines
git status -s | head -n 5

# Mix Python control flow, globs, and shell commands naturally
for f in g`src/*.c`.sorted():
    lines = int($(wc -l < @(f)))
    if lines > 500:
        echo @(f) has @(lines) lines
```

## Tour by Example

### Shell & Python in One Prompt

Type shell commands or Python expressions directly—no mode switching required. Identifiers default to shell commands unless they're defined as Python variables in scope:

```python
ls -la | grep '\.c$'
mkdir -p tmp && cd tmp

# Python math, loops, and functions work directly
total = sum(x * x for x in range(10))
print(f"total = {total}")

# Live scope disambiguates automatically:
ls -d /tmp        # runs /bin/ls
ls = 10
ls - 3            # -> 7 (Python subtraction)
```

Redirections support both POSIX and Xonsh shorthand:

```python
my_cmd > out.txt 2> err.txt
my_cmd &> all.log          # or: my_cmd a> all.log
my_cmd e>o | grep WARN     # merge stderr into stdout pipe (same as 2>&1 |)
sleep 10 &                 # background jobs: jobs, fg, bg
```

### Capturing Commands (`$()`, `!()`, `![]`)

Capture output as strings, parsed lines, JSON, or rich result objects:

```python
# $(cmd) captures stdout as a string
branch = $(git branch --show-current)
print(f"On branch {branch} as {$USER}")

# Built-in @lines and @json capture decorators
files  = $(@lines git ls-files src/)
config = $(@json cat package.json)

# !(cmd) captures status, stdout, and stderr without raising on failure
if !(grep -q "TODO" README.md):
    print("Found TODOs!")

res = !(sh -c "echo ok; echo oops >&2; exit 3")
print(res.rtn, res.out, res.err)   # 3 'ok' 'oops\n'

# Stream lines from a command directly into a Python loop
for line in !(ps aux):
    if "mpsh" in line:
        print(line.strip())

# ![cmd] streams live to the terminal while still returning a CommandPipeline
if !(make -j4):
    ![./mpsh --version]
```

### Splicing Python into Shell Commands (`@()`)

Use `@(expr)` anywhere in a shell command to splice strings, numbers, lists, or computed arguments:

```python
flags = ["-l", "-h"]
target = "src"
ls @(flags) @(target)              # runs: ls -l -h src

# Adjacent @() lists expand as an outer product
echo file_@([1, 2])_@(['a', 'b'])  # -> file_1_a file_1_b file_2_a file_2_b

# @$(cmd) splits command output into arguments
rm -f @$(find . -name '*.tmp')
```

### Environment Variables (`$VAR` & `@.env`)

Environment variables use `$NAME` syntax everywhere (both in shell commands and Python expressions). `*PATH` variables behave as Python lists:

```python
$EDITOR = "hx"
$PATH.insert(0, str(p"~/.local/bin".expanduser()))

# Dynamic lookup, existence checks, and deletion
$TEMP_VAR = "hello"
key = "EDITOR"
print(${key}, "EDITOR" in @.env)
del $TEMP_VAR

# Per-command or scoped environment overrides
$LANG=C sort data.txt

with @.env.swap(DEBUG="1", SECRET=@.env.DELETE_VAR):
    ./run_app.sh
```

### Globs & Path Literals

Backtick globs return chainable `XonshList` results, and `p'...'` / `pf'...'` create path objects:

```python
# Standard/recursive globs (g``), regex globs (r``), and capture-group globs (m``)
c_files   = g`src/**/*.c`.files().visible().sorted()
numbered  = r`test_\d+\.py`
stems     = m`src/(.*)\.c`         # returns captured stem names, e.g. ['main', 'jobs', ...]

# Path literals with '/' joining and filesystem helpers
root = p"~/code/mpsh".expanduser()
cfg  = root / "src" / "mpsh.h"
if cfg.is_file():
    print(cfg.name, cfg.stem, cfg.suffix)
```

### Aliases & `~/.mpshrc`

Configure `mpsh` in `~/.mpshrc` (or `~/.mpshrc.xsh`). Aliases can be shell strings, argument lists, or Python functions—and Python function aliases can participate directly in shell pipelines:

```python
# ~/.mpshrc
aliases["ll"] = "ls -la --color=auto"
aliases["gs"] = ["git", "status", "-sb"]

@aliases.register
def upper(args, stdin=None):
    text = stdin if stdin is not None else " ".join(args)
    print(text.upper(), end="")

# Custom prompt (string template or Python function)
$PROMPT = lambda: f"{$USER} {p'.'.resolve().name} @ "

# Inline module imports without cluttering globals
now = @.imp.time.time()
```

Then at the prompt:

```python
echo "hello world" | upper         # -> HELLO WORLD
```

### Reusing Your `.bashrc` (`source-bash`)

Already have aliases, functions, or tools like `zoxide` configured in `~/.bashrc`? Import them straight into `mpsh`:

```python
# ~/.mpshrc
source-bash ~/.bashrc
```

```python
ll                                 # simple aliases run directly with zero bash overhead
mkcd my_project                    # bash functions sync directory & exported env changes back
z mpsh                             # zoxide jumps and directory hooks work out of the box
source-bash --reload               # force refresh (normally auto-cached by file mtime in <0.1 ms)
```

## Interactive Features

- **Context-Aware Tab Completion:** Completes commands, aliases, `$PATH` binaries, file paths (preserving `~/` and `$VAR/` and quoting spaces), `cd` directories, `$ENV` variables, `import` modules, and Python attributes (`@.` / `obj.`).
- **Smart Multi-Line Blocks:** Continuation prompts (`... `) align with your prompt column, blocks auto-indent after `:` and open brackets, `else:`/`elif`/`except`/`finally:` and closing brackets auto-dedent as you type, `Tab` / `Shift-Tab` / `Backspace` snap to 4-space stops, and pressing `Enter` on an empty auto-indented line runs the block immediately.
- **Builtins & Directory Stack:** `cd` (with `cd -`, `$CDPATH`, `$AUTO_PUSHD`), `pushd`, `popd`, `dirs`, `jobs`, `fg`, `bg`, `export`, `unset`, `which`, `showcmd`, `history`, `source-bash`, `exit`, plus `?` introspection (`$PATH?`, `range?`).

## Building & Releases

Ensure a checkout of [MicroPython](https://github.com/micropython/micropython) is at `./micropython` (along with `gcc` and `libffi-dev`), then build:

```bash
git clone --depth 1 https://github.com/micropython/micropython.git micropython
make -j4
make test                                  # run all 12 test suites (194 checks)
./tests/run_tests.sh --list                # list individual suites
./tests/run_tests.sh scope pty             # run matching suites only
```

To cross-compile standalone release archives (`dist/mpsh-<version>-<os>-<arch>.tar.gz`) for **Linux**, **macOS**, and **Windows** on **`x86_64`** and **`arm64`** (requires [Zig](https://ziglang.org/download/) `>= 0.12`):

```bash
make release
# or build specific targets:
./scripts/build_releases.sh linux-x86_64 macos-arm64
```

## CLI Usage

```bash
./mpsh                                         # start interactive shell
./mpsh -c 'for f in g`src/*.c`: wc -l @(f)'    # run a one-liner
./mpsh -DENV=prod deploy.xsh arg1 arg2         # run a script ($ARGS, $ARG1, ...)
./mpsh --no-rc                                 # skip loading ~/.mpshrc
./mpsh --dump-transpile 'echo @(1 + 2)'        # inspect transpiled MicroPython code
```

## How It Stays Fast

- **Direct C Fast-Path for Shell Commands:** Plain shell lines (`git status | head`, `cd ..`, redirections) bypass Python parsing completely and run straight through `mpsh`'s C job controller.
- **Zero-Overhead Pure Python:** Standard Python code goes straight to MicroPython's C bytecode compiler with no AST middleman.
- **Lightweight Hybrid Transpiler:** Only lines that mix shell and Python (`$()`, `!()`, `@()`, `$VAR`, backtick globs) are rewritten in C into compact MicroPython runtime calls.
