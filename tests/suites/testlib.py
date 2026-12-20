# Shared MicroPython-compatible assertion helpers for mpsh .xsh test suites
import sys

PASSED = 0
FAILED = 0


def ok(name, cond, detail=""):
    global PASSED, FAILED
    if cond:
        print(f"  [PASS] {name}")
        PASSED += 1
    else:
        msg = f" ({detail})" if detail else ""
        print(f"  [FAIL] {name}{msg}")
        FAILED += 1


def eq(name, actual, expected):
    if actual == expected:
        ok(name, True)
    else:
        ok(name, False, f"expected {expected!r}, got {actual!r}")


def contains(name, actual, needle):
    s = str(actual)
    if needle in s:
        ok(name, True)
    else:
        ok(name, False, f"expected {needle!r} in {actual!r}")


def raises(name, exc_type, fn):
    try:
        fn()
    except exc_type:
        ok(name, True)
        return
    except Exception as e:
        ok(name, False, f"expected {exc_type}, got {type(e)}: {e}")
        return
    ok(name, False, f"expected {exc_type}, but no exception was raised")


def finish():
    print(f"__SUITE_SUMMARY__ {PASSED} {FAILED}")
    if FAILED > 0:
        sys.exit(1)
