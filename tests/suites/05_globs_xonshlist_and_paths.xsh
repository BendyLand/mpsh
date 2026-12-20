#!/usr/bin/env mpsh
# Suite 05: Globbing (g, r, m, f, p, @custom), XonshList Chaining & PosixPath
from testlib import ok, eq, finish

arena = f"{$TMP_WORK}/glob_arena"
rm -rf @(arena)
mkdir -p @(f"{arena}/sub1") @(f"{arena}/sub2")
touch @(f"{arena}/a") @(f"{arena}/aa") @(f"{arena}/aaa") @(f"{arena}/aba") @(f"{arena}/abba") @(f"{arena}/abcba")
touch @(f"{arena}/.secret_cfg") @(f"{arena}/sub1/one.py") @(f"{arena}/sub2/two.py") @(f"{arena}/sub2/readme.md")

orig_dir = $PWD
cd @(arena)

# 1. Regex globs (`...` and r`...`)
eq("bare backtick regex glob `a(a+|b+)a`", `a(a+|b+)a`, ["aaa", "aba", "abba"])
eq("explicit r`...` regex glob with \\d", r`sub\d`, ["sub1", "sub2"])

# 2. Normal & recursive g`...` globs + $DOTGLOB
ok(".secret_cfg excluded when $DOTGLOB is False", ".secret_cfg" not in g`*`)
$DOTGLOB = True
ok(".secret_cfg included when $DOTGLOB is True", ".secret_cfg" in g`*`)
eq("XonshList.hidden() filters hidden files", g`*`.hidden(), [".secret_cfg"])
ok(".secret_cfg excluded by XonshList.visible()", ".secret_cfg" not in g`*`.visible())
$DOTGLOB = False

eq("recursive g`**/*.py` + .files().sorted()", g`**/*.py`.files().sorted(), ["sub1/one.py", "sub2/two.py"])
eq("XonshList.dirs().sorted()", g`*`.dirs().sorted(), ["sub1", "sub2"])

# 3. Match globs m`...` (1 group & multi-group) + .select().unique().filter()
single_grp = m`sub[0-9]/(.*)\.py`.sorted()
eq("m`` single capture group returns strings", single_grp, ["one", "two"])

multi_grp = m`(sub[0-9])/(.*\.py)`
eq("m`` multi-group returns tuples", multi_grp, [("sub1", "one.py"), ("sub2", "two.py")])
eq("XonshList.select(0).unique().sorted()", multi_grp.select(0).unique().sorted(), ["sub1", "sub2"])
eq("XonshList.select(1).filter(fn)", multi_grp.select(1).filter(lambda s: s.startswith("t")), ["two.py"])

# 4. Formatted globs gf`...`, path globs pg`...` / .paths(), and custom @func`pat`
prefix = "ab"
eq("formatted glob gf`{prefix}*`", gf`{prefix}*`, ["aba", "abba", "abcba"])

p_items = pg`sub1/*.py`
ok("pg`` returns PosixPath elements", len(p_items) == 1 and p_items[0].name == "one.py")
ok("XonshList.paths() wraps elements as PosixPath", g`sub2/*.md`.paths()[0].stem == "readme")

def shout_glob(pat):
    return [f"CUSTOM:{pat.upper()}"]

eq("custom @func`pattern` backtick search", @shout_glob`hello`, ["CUSTOM:HELLO"])

# 5. PosixPath p'...' and pf'...' operators & properties
base = p"sub1"
sub_name = "one.py"
fp = pf"{base}/{sub_name}"
eq("PosixPath '/' join equals pf'...' path", base / "one.py", fp)
ok("PosixPath.exists() and .is_file() and not .is_dir()", fp.exists() and fp.is_file() and not fp.is_dir())
ok("PosixPath directory .is_dir()", base.is_dir() and not base.is_file())
eq("PosixPath .name, .stem, .suffix, str(.parent)",
   (fp.name, fp.stem, fp.suffix, str(fp.parent)),
   ("one.py", "one", ".py", "sub1"))
ok("PosixPath.expanduser() expands ~", not str(p"~/test_x".expanduser()).startswith("~"))
ok("PosixPath.resolve() returns absolute path", str(fp.resolve()).endswith("/sub1/one.py"))
ok("PosixPath usable as dict/set key via __hash__", {fp: 42}[base / "one.py"] == 42)

cd @(orig_dir)
finish()
