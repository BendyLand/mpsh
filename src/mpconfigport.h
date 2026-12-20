// MicroPython port configuration for mpsh (supports Linux, macOS, and Windows)
#ifndef MPSH_MPCONFIGPORT_H
#define MPSH_MPCONFIGPORT_H

#include <time.h>
#include <unistd.h>

#include "mpconfigvariant.h"

#ifndef MICROPY_PY_SYS_PLATFORM
#if defined(_WIN32)
    #define MICROPY_PY_SYS_PLATFORM  "win32"
#elif defined(__APPLE__) && defined(__MACH__)
    #define MICROPY_PY_SYS_PLATFORM  "darwin"
#elif defined(__FreeBSD__)
    #define MICROPY_PY_SYS_PLATFORM  "freebsd"
#else
    #define MICROPY_PY_SYS_PLATFORM  "linux"
#endif
#endif

#ifndef MICROPY_PY_SYS_PATH_DEFAULT
#ifdef _WIN32
#define MICROPY_PY_SYS_PATH_DEFAULT "~/.mpsh/lib;~/.micropython/lib"
#else
#define MICROPY_PY_SYS_PATH_DEFAULT "~/.mpsh/lib:~/.micropython/lib:/usr/lib/micropython"
#endif
#endif

#define MP_STATE_PORT MP_STATE_VM

#ifdef _WIN32
    #define MICROPY_EMIT_X64        (0)
    #define MICROPY_EMIT_X86        (0)
    #define MICROPY_GCREGS_SETJMP   (1)
    #define MICROPY_NLR_SETJMP      (1)
    #define MICROPY_MPHALPORT_H     "windows_mphal.h"
    #define MICROPY_PORT_INIT_FUNC  init()
    #define MICROPY_PORT_DEINIT_FUNC deinit()
    #define MP_ENDIANNESS_LITTLE    (1)
    #if defined(__MINGW32__) && defined(_WIN64)
    #define MP_SSIZE_MAX            __INT64_MAX__
    #endif
    typedef long suseconds_t;
    #include <malloc.h>
    #include "realpath.h"
    #include "init.h"
#else
    #if !defined(MICROPY_EMIT_X64) && defined(__x86_64__)
        #define MICROPY_EMIT_X64    (1)
    #endif
    #if !defined(MICROPY_EMIT_X86) && defined(__i386__)
        #define MICROPY_EMIT_X86    (1)
    #endif
    #include <alloca.h>
    #if (defined(__APPLE__) && defined(__MACH__)) || \
        (!(defined(MICROPY_GCREGS_SETJMP) || defined(__x86_64__) || defined(__i386__) || defined(__thumb2__) || defined(__thumb__) || defined(__arm__) || (defined(__riscv) && __riscv_xlen <= 64)))
    #define MICROPY_GCREGS_SETJMP   (1)
    #endif
    #include <sched.h>
    #define MICROPY_UNIX_MACHINE_IDLE sched_yield();
#endif

#if _FILE_OFFSET_BITS == 64 && !defined(__LP64__)
typedef long long mp_off_t;
#else
typedef long mp_off_t;
#endif

#define MICROPY_ENABLE_GC           (1)
#define MICROPY_ENABLE_FINALISER    (1)
#define MICROPY_VFS                 (1)
#define MICROPY_READER_VFS          (1)
#define MICROPY_HELPER_LEXER_UNIX   (1)
#define MICROPY_VFS_POSIX           (1)
#define MICROPY_READER_POSIX        (1)
#if MICROPY_PY_FFI
#define MICROPY_TRACKED_ALLOC       (1)
#endif

#define MICROPY_EPOCH_IS_1970       (1)
#define MICROPY_TIMESTAMP_IMPL      (MICROPY_TIMESTAMP_IMPL_TIME_T)
#ifndef _WIN32
#define MICROPY_SELECT_REMAINING_TIME (1)
#endif

#ifndef MICROPY_STACKLESS
#define MICROPY_STACKLESS           (0)
#define MICROPY_STACKLESS_STRICT    (0)
#endif

#define MICROPY_PY_THREAD_RECURSIVE_MUTEX (MICROPY_PY_THREAD)

#ifdef _WIN32
#define MICROPY_ALLOC_PATH_MAX      (260)
#else
#define MICROPY_ALLOC_PATH_MAX      (4096)
#endif

#define MICROPY_MODULE_OVERRIDE_MAIN_IMPORT (1)
#define MICROPY_PY_SYS_PATH_ARGV_DEFAULTS (0)
#define MICROPY_PY_SYS_EXECUTABLE   (1)
#define MICROPY_PYEXEC_COMPILE_ONLY (1)
#define MICROPY_PYEXEC_ENABLE_EXIT_CODE_HANDLING (1)
#define MICROPY_PY_SOCKET_LISTEN_BACKLOG_DEFAULT (128)

extern const struct _mp_print_t mp_stderr_print;
#define MICROPY_DEBUG_PRINTER (&mp_stderr_print)
#define MICROPY_ERROR_PRINTER (&mp_stderr_print)

#ifndef _WIN32
void mp_unix_alloc_exec(size_t min_size, void **ptr, size_t *size);
void mp_unix_free_exec(void *ptr, size_t size);
#define MP_PLAT_ALLOC_EXEC(min_size, ptr, size) mp_unix_alloc_exec(min_size, ptr, size)
#define MP_PLAT_FREE_EXEC(ptr, size) mp_unix_free_exec(ptr, size)
#endif

#if defined(MICROPY_PY_RANDOM_SEED_INIT_FUNC) && !defined(_WIN32)
#include <stddef.h>
void mp_hal_get_random(size_t n, uint8_t *buf);
static inline unsigned long mp_random_seed_init(void) {
    unsigned long r;
    mp_hal_get_random(sizeof(r), (uint8_t *)&r);
    return r;
}
#elif defined(_WIN32)
#undef MICROPY_PY_RANDOM_SEED_INIT_FUNC
#include <time.h>
#define MICROPY_PY_RANDOM_SEED_INIT_FUNC ((unsigned long)time(NULL))
#endif

#ifndef _WIN32
#ifndef _DIRENT_HAVE_D_TYPE
#define _DIRENT_HAVE_D_TYPE (1)
#endif
#ifndef _DIRENT_HAVE_D_INO
#define _DIRENT_HAVE_D_INO (1)
#endif
#endif

#if !defined(__APPLE__) && !defined(_WIN32)
#include <stdio.h>
#endif

#endif // MPSH_MPCONFIGPORT_H
