#!/usr/bin/env mpsh

orig_pwd = $(pwd).strip()
work_dir = "/tmp/mpsh_ctx_test"
rm -rf @(work_dir)
mkdir -p @(f"{work_dir}/sub")

# 1. Custom class context manager mixing OOP dunder methods with shell cd/mkdir
class PushDir:
    def __init__(self, target):
        self.target = target
        self.prev = None

    def __enter__(self):
        self.prev = $(pwd).strip()
        cd @(self.target)
        return $(pwd).strip()

    def __exit__(self, exc_type, exc_val, tb):
        cd @(self.prev)
        return False

# Normal exit restores directory
with PushDir(f"{work_dir}/sub") as active:
    assert active.endswith("/mpsh_ctx_test/sub"), f"Did not cd: {active}"
    touch marker.txt

assert $(pwd).strip() == orig_pwd, "PushDir failed to restore PWD on normal exit"
assert bool(!(test -f @(f"{work_dir}/sub/marker.txt")))

# 2. Exception raised mid-block still unwinds __exit__ AND @.env.swap cleanly
@.env["MPSH_OUTER"] = "stable"
caught = False

try:
    with @.env.swap(MPSH_OUTER="temporary", MPSH_INNER="scoped"):
        with PushDir(f"{work_dir}/sub"):
            assert $(printenv MPSH_OUTER).strip() == "temporary"
            assert $(printenv MPSH_INNER).strip() == "scoped"
            raise RuntimeError("boom after chdir and env swap")
except RuntimeError as err:
    caught = ("boom" in str(err))
finally:
    rm -rf @(work_dir)

assert caught, "RuntimeError was not caught"
assert $(pwd).strip() == orig_pwd, "PWD leaked after exception!"
assert @.env["MPSH_OUTER"] == "stable", "Env swap leaked after exception!"
assert "MPSH_INNER" not in @.env, "Scoped env var survived swap unwind!"

print("[PASS] test_classes_contexts_exceptions.xsh")
