// MicroPython variant config for mpsh (Xonsh-inspired native shell on MicroPython)
#ifndef MPSH_MPCONFIGVARIANT_H
#define MPSH_MPCONFIGVARIANT_H

#define MICROPY_CONFIG_ROM_LEVEL (MICROPY_CONFIG_ROM_LEVEL_EXTRA_FEATURES)

// Send KeyboardInterrupt directly from signal handler when executing Python
#ifdef _WIN32
#define MICROPY_ASYNC_KBD_INTR         (0)
#define MICROPY_ENABLE_SCHEDULER       (1)
#define MICROPY_PY_OS_STATVFS          (0)
#else
#define MICROPY_ASYNC_KBD_INTR         (1)
#endif

#ifndef MICROPY_DEBUG_PRINTERS
#define MICROPY_DEBUG_PRINTERS         (1)
#endif

#define MICROPY_FLOAT_IMPL             (MICROPY_FLOAT_IMPL_DOUBLE)
#define MICROPY_FLOAT_USE_NATIVE_FLT16 (0)
#define MICROPY_LONGINT_IMPL           (MICROPY_LONGINT_IMPL_MPZ)
#define MICROPY_STREAMS_POSIX_API      (1)

// REPL & Readline conveniences
#define MICROPY_REPL_EMACS_WORDS_MOVE       (1)
#define MICROPY_REPL_EMACS_EXTRA_WORDS_MOVE (1)
#define MICROPY_USE_READLINE_HISTORY        (1)
#define MICROPY_READLINE_HISTORY_SIZE       (500)

#define MICROPY_PY_RANDOM_SEED_INIT_FUNC (mp_random_seed_init())
#define MICROPY_ENABLE_EMERGENCY_EXCEPTION_BUF (1)
#define MICROPY_EMERGENCY_EXCEPTION_BUF_SIZE   (256)
#define MICROPY_PERSISTENT_CODE_LOAD   (1)
#define MICROPY_MALLOC_USES_ALLOCATED_SIZE (1)
#define MICROPY_MEM_STATS              (1)
#define MICROPY_OPT_COMPUTED_GOTO      (1)
#define MICROPY_PY_GC_COLLECT_RETVAL   (1)

#define MICROPY_ERROR_REPORTING        (MICROPY_ERROR_REPORTING_DETAILED)
#define MICROPY_WARNINGS               (1)
#define MICROPY_PY_STR_BYTES_CMP_WARN  (1)

#define MICROPY_PY_SYS_ATEXIT          (1)
#define MICROPY_PY_SYS_EXC_INFO        (1)
#define MICROPY_PY_SYS_PS1_PS2         (1)

// Unix os & time features
#define MICROPY_PY_OS_INCLUDEFILE      "ports/unix/modos.c"
#define MICROPY_PY_OS_ERRNO            (1)
#define MICROPY_PY_OS_GETENV_PUTENV_UNSETENV (1)
#define MICROPY_PY_OS_SYSTEM           (1)
#define MICROPY_PY_OS_URANDOM          (1)

#define MICROPY_PY_TIME                (1)
#define MICROPY_PY_TIME_TIME_TIME_NS   (1)
#define MICROPY_PY_TIME_CUSTOM_SLEEP   (1)
#define MICROPY_PY_TIME_INCLUDEFILE    "ports/unix/modtime.c"

#ifdef _WIN32
#define MICROPY_PY_SELECT                      (0)
#else
#define MICROPY_PY_SELECT_POSIX_OPTIMISATIONS (1)
#define MICROPY_PY_SELECT_SELECT       (0)
#endif

#define MICROPY_PY_MACHINE             (0)
#define MICROPY_VFS_ROM                (0)

#define MICROPY_BANNER_NAME_AND_VERSION "mpsh 0.1.0 (MicroPython " MICROPY_GIT_TAG ")"

#endif // MPSH_MPCONFIGVARIANT_H
