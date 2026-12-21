#!/usr/bin/env bash
# Cross-platform release builder for mpsh
# Builds standalone binaries for Linux, macOS, and Windows across x86_64 and arm64
# using `zig cc`, then packages each target into a .tar.gz archive under dist/.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

# Prevent host CPATH / LIBRARY_PATH environment variables from leaking into cross-compilation
unset CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH OBJC_INCLUDE_PATH LIBRARY_PATH

# Locate zig binary (check PATH and ~/.local/bin/zig)
ZIG_BIN="${ZIG:-}"
if [[ -z "$ZIG_BIN" ]]; then
    if command -v zig >/dev/null 2>&1; then
        ZIG_BIN="$(command -v zig)"
    elif [[ -x "$HOME/.local/bin/zig" ]]; then
        ZIG_BIN="$HOME/.local/bin/zig"
    else
        echo "error: 'zig' toolchain not found on PATH or ~/.local/bin/zig." >&2
        echo "Install Zig (>= 0.12) from https://ziglang.org/download/ or pass ZIG=/path/to/zig." >&2
        exit 1
    fi
fi

# Extract default version from src/mpconfigvariant.h if VERSION is not overridden
DEFAULT_VERSION="$(sed -n 's/^#define MICROPY_BANNER_NAME_AND_VERSION "mpsh \([^ ]*\).*/\1/p' src/mpconfigvariant.h | head -n 1)"
VERSION="${VERSION:-${DEFAULT_VERSION:-0.2.0}}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/dist}"
BUILD_ROOT="${BUILD_ROOT:-$ROOT_DIR/build}"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
CLEAN_FIRST=0
SELECTED_TARGETS=()

usage() {
    cat <<EOF
Usage: $(basename "$0") [options] [target...]

Builds cross-platform mpsh release binaries and bundles each into a .tar.gz archive.

Options:
  --version <ver>    Override release version string (default: $VERSION)
  --out-dir <dir>    Output directory for .tar.gz archives (default: dist)
  -j, --jobs <N>     Parallel make jobs (default: $JOBS)
  --clean            Clean release build directories and output directory first
  -h, --help         Show this help message

Targets (default: all 6):
  linux-x86_64       Static musl Linux binary (x86_64)
  linux-arm64        Static musl Linux binary (aarch64 / arm64)
  macos-x86_64       macOS Mach-O binary (Intel x86_64)
  macos-arm64        macOS Mach-O binary (Apple Silicon arm64)
  windows-x86_64     Windows PE32+ executable (x86_64)
  windows-arm64      Windows PE32+ executable (aarch64 / arm64)
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --version)
            VERSION="$2"
            shift 2
            ;;
        --out-dir)
            OUT_DIR="$2"
            shift 2
            ;;
        -j|--jobs)
            JOBS="$2"
            shift 2
            ;;
        --clean)
            CLEAN_FIRST=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "error: unknown option '$1'" >&2
            usage >&2
            exit 2
            ;;
        *)
            SELECTED_TARGETS+=("$1")
            shift
            ;;
    esac
done

ALL_TARGETS=(
    "linux-x86_64"
    "linux-arm64"
    "macos-x86_64"
    "macos-arm64"
    "windows-x86_64"
    "windows-arm64"
)

if [[ ${#SELECTED_TARGETS[@]} -eq 0 ]]; then
    SELECTED_TARGETS=("${ALL_TARGETS[@]}")
fi

# Ensure Zig cache directories are writable (fall back to /tmp in restricted/CI sandboxes)
if [[ -z "${ZIG_GLOBAL_CACHE_DIR:-}" ]]; then
    DEFAULT_ZCACHE="${XDG_CACHE_HOME:-$HOME/.cache}/zig"
    if mkdir -p "$DEFAULT_ZCACHE" 2>/dev/null && [[ -w "$DEFAULT_ZCACHE" ]]; then
        export ZIG_GLOBAL_CACHE_DIR="$DEFAULT_ZCACHE"
    else
        export ZIG_GLOBAL_CACHE_DIR="/tmp/zig-cache"
        mkdir -p "$ZIG_GLOBAL_CACHE_DIR"
    fi
fi
if [[ -z "${ZIG_LOCAL_CACHE_DIR:-}" ]]; then
    export ZIG_LOCAL_CACHE_DIR="/tmp/zig-local"
    mkdir -p "$ZIG_LOCAL_CACHE_DIR"
fi

if [[ "$CLEAN_FIRST" -eq 1 ]]; then
    echo "==> Cleaning previous release build artifacts..."
    rm -rf "$BUILD_ROOT"/release-* "$OUT_DIR"
fi

mkdir -p "$OUT_DIR"

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/mpsh-release.XXXXXX")"
cleanup() {
    rm -rf "$TMP_WORK"
}
trap cleanup EXIT

WRAP_AR="$TMP_WORK/zig-ar"
cat >"$WRAP_AR" <<EOF
#!/usr/bin/env bash
exec "$ZIG_BIN" ar "\$@"
EOF
chmod +x "$WRAP_AR"

echo "==> mpsh $VERSION cross-platform release build"
echo "    Toolchain : $ZIG_BIN ($("$ZIG_BIN" version))"
echo "    Jobs      : $JOBS"
echo "    Output    : $OUT_DIR"
echo

BUILT_ARCHIVES=()

build_one_target() {
    local target="$1"
    local target_os=""
    local zig_triple=""
    local bin_name="mpsh"
    local ldflags_extra=""
    local cflags_extra="-Wno-deprecated-non-prototype"

    case "$target" in
        linux-x86_64)
            target_os="linux"
            zig_triple="x86_64-linux-musl"
            ldflags_extra="-static -s"
            ;;
        linux-arm64)
            target_os="linux"
            zig_triple="aarch64-linux-musl"
            ldflags_extra="-static -s"
            ;;
        macos-x86_64)
            target_os="macos"
            zig_triple="x86_64-macos"
            ;;
        macos-arm64)
            target_os="macos"
            zig_triple="aarch64-macos"
            ;;
        windows-x86_64)
            target_os="windows"
            zig_triple="x86_64-windows-gnu"
            bin_name="mpsh.exe"
            ldflags_extra="-s"
            ;;
        windows-arm64)
            target_os="windows"
            zig_triple="aarch64-windows-gnu"
            bin_name="mpsh.exe"
            ldflags_extra="-s"
            ;;
        *)
            echo "error: unsupported target '$target' (expected one of: ${ALL_TARGETS[*]})" >&2
            exit 2
            ;;
    esac

    local wrap_cc="$TMP_WORK/zig-cc-$target"
    cat >"$wrap_cc" <<EOF
#!/usr/bin/env bash
# Zig's cc driver only injects target libc/resource headers on single-.c-file -E invocations,
# whereas MicroPython's makeqstrdefs.py batches multiple .c files into one \$(CC) -E call
# and py.mk pipes stdin via '-' to \$(CPP).
has_e=0
has_stdin=0
c_files=()
other_args=()
for arg in "\$@"; do
    if [[ "\$arg" == "-E" ]]; then
        has_e=1
        other_args+=("\$arg")
    elif [[ "\$arg" == "-" ]]; then
        has_stdin=1
    elif [[ "\$arg" == *.c && "\$arg" != -* ]]; then
        c_files+=("\$arg")
    else
        other_args+=("\$arg")
    fi
done
if [[ "\$has_e" -eq 1 ]]; then
    tmp_out="\$(mktemp "${TMPDIR:-/tmp}/mpsh-pp-out-XXXXXX.i")"
    if [[ "\$has_stdin" -eq 1 ]]; then
        tmp_in="\$(mktemp "${TMPDIR:-/tmp}/mpsh-pp-in-XXXXXX.c")"
        cat >"\$tmp_in"
        "$ZIG_BIN" cc -target "$zig_triple" "\${other_args[@]}" -o "\$tmp_out" "\$tmp_in"
        rc=\$?
        if [[ \$rc -eq 0 ]]; then cat "\$tmp_out"; fi
        rm -f "\$tmp_in" "\$tmp_out"
        exit \$rc
    fi
    for cf in "\${c_files[@]}"; do
        "$ZIG_BIN" cc -target "$zig_triple" "\${other_args[@]}" -o "\$tmp_out" "\$cf"
        rc=\$?
        if [[ \$rc -ne 0 ]]; then
            rm -f "\$tmp_out"
            exit \$rc
        fi
        cat "\$tmp_out"
    done
    rm -f "\$tmp_out"
    exit 0
fi
exec "$ZIG_BIN" cc -target "$zig_triple" "\$@"
EOF
    chmod +x "$wrap_cc"

    local bdir="$BUILD_ROOT/release-$target"
    local built_bin="$bdir/$bin_name"

    echo "----------------------------------------------------------------------"
    echo "==> Building $target ($zig_triple) -> $bin_name"
    echo "----------------------------------------------------------------------"

    make -j"$JOBS" \
        TARGET_OS="$target_os" \
        BUILD="$bdir" \
        PROG="$bin_name" \
        OUT_BIN="$built_bin" \
        CC="$wrap_cc" \
        CPP="$wrap_cc -E" \
        AR="$wrap_ar_path" \
        STRIP="true" \
        SIZE="true" \
        MICROPY_PY_FFI=0 \
        NO_DEBUG_INFO=1 \
        CFLAGS_EXTRA="$cflags_extra" \
        LDFLAGS_EXTRA="$ldflags_extra" \
        "$built_bin"

    local pkg_stem="mpsh-${VERSION}-${target}"
    local stage_dir="$TMP_WORK/stage/$pkg_stem"
    local archive_name="${pkg_stem}.tar.gz"
    local archive_path="$OUT_DIR/$archive_name"

    rm -rf "$stage_dir"
    mkdir -p "$stage_dir"
    chmod 0755 "$stage_dir"
    cp "$built_bin" "$stage_dir/$bin_name"
    chmod 0755 "$stage_dir/$bin_name"
    if [[ -f "$ROOT_DIR/README.md" ]]; then
        cp "$ROOT_DIR/README.md" "$stage_dir/README.md"
        chmod 0644 "$stage_dir/README.md"
    fi
    if [[ -f "$ROOT_DIR/LICENSE" ]]; then
        cp "$ROOT_DIR/LICENSE" "$stage_dir/LICENSE"
        chmod 0644 "$stage_dir/LICENSE"
    fi

    rm -f "$archive_path"
    tar -C "$TMP_WORK/stage" -czf "$archive_path" "$pkg_stem"
    BUILT_ARCHIVES+=("$archive_name")
    echo "==> Packaged $archive_path"
    echo
}

wrap_ar_path="$WRAP_AR"
for t in "${SELECTED_TARGETS[@]}"; do
    build_one_target "$t"
done

# Generate SHA256SUMS in OUT_DIR
if [[ ${#BUILT_ARCHIVES[@]} -gt 0 ]]; then
    (
        cd "$OUT_DIR"
        if command -v sha256sum >/dev/null 2>&1; then
            sha256sum "${BUILT_ARCHIVES[@]}" > SHA256SUMS
        elif command -v shasum >/dev/null 2>&1; then
            shasum -a 256 "${BUILT_ARCHIVES[@]}" > SHA256SUMS
        fi
    )
fi

echo "======================================================================"
echo "Release archives ready in $OUT_DIR:"
echo "======================================================================"
for a in "${BUILT_ARCHIVES[@]}"; do
    sz="$(du -h "$OUT_DIR/$a" | awk '{print $1}')"
    printf "  %-42s %8s\n" "$a" "$sz"
done
if [[ -f "$OUT_DIR/SHA256SUMS" ]]; then
    echo
    echo "Checksums ($OUT_DIR/SHA256SUMS):"
    sed 's/^/  /' "$OUT_DIR/SHA256SUMS"
fi
