#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "mpsh.h"

#include "py/compile.h"
#include "py/runtime.h"
#include "py/builtin.h"
#include "py/repl.h"
#include "py/gc.h"
#include "py/objstr.h"
#include "py/cstack.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "py/mpthread.h"
#include "extmod/misc.h"
#include "extmod/modplatform.h"
#include "extmod/vfs.h"
#include "extmod/vfs_posix.h"
#include "genhdr/mpversion.h"
#include "stack_size.h"
#include "shared/readline/readline.h"

bool mp_compile_only = false;
#if MICROPY_EMIT_NATIVE
static unsigned int emit_opt = MP_EMIT_OPT_NONE;
#endif
static long heap_size = 8 * 1024 * 1024;

static void stderr_print_strn(void *env, const char *str, size_t len) {
    (void)env;
    ssize_t ret;
    MP_HAL_RETRY_SYSCALL(ret, write(STDERR_FILENO, str, len), {});
    mp_os_dupterm_tx_strn(str, len);
}

const mp_print_t mp_stderr_print = {NULL, stderr_print_strn};

#define MPSH_FORCED_EXIT (0x100)

static int handle_uncaught_exception(mp_obj_base_t *exc, int *out_forced_exit) {
    if (mp_obj_is_subclass_fast(MP_OBJ_FROM_PTR(exc->type), MP_OBJ_FROM_PTR(&mp_type_SystemExit))) {
        mp_obj_t exit_val = mp_obj_exception_get_value(MP_OBJ_FROM_PTR(exc));
        mp_int_t val = 0;
        if (exit_val != mp_const_none && !mp_obj_get_int_maybe(exit_val, &val)) {
            val = 1;
        }
        if (out_forced_exit) {
            *out_forced_exit = MPSH_FORCED_EXIT | ((int)val & 0xff);
        }
        return (int)val & 0xff;
    }
    mp_obj_print_exception(&mp_stderr_print, MP_OBJ_FROM_PTR(exc));
    return 1;
}

/* Check if transpiled source has more than one top-level Python statement across lines */
static bool has_multiple_toplevel_stmts(const char *py_src) {
    int stmts = 0;
    int d_p = 0, d_b = 0, d_c = 0;
    bool at_line_start = true;
    size_t len = strlen(py_src);

    for (size_t i = 0; i < len; i++) {
        if (at_line_start) {
            if (py_src[i] == ' ' || py_src[i] == '\t') {
                /* Indented line (continuation of preceding block) */
                at_line_start = false;
                continue;
            }
            if (py_src[i] == '\n' || py_src[i] == '\r') {
                continue;
            }
            if (py_src[i] == '#') {
                while (i < len && py_src[i] != '\n') i++;
                continue;
            }
            /* Check if continuation clause (`elif`, `else`, `except`, `finally`) */
            static const char *const clauses[] = { "elif", "else", "except", "finally", NULL };
            bool is_clause = false;
            for (size_t k = 0; clauses[k]; k++) {
                size_t kl = strlen(clauses[k]);
                if (i + kl <= len && memcmp(py_src + i, clauses[k], kl) == 0 &&
                    (i + kl == len || (!isalnum((unsigned char)py_src[i + kl]) && py_src[i + kl] != '_'))) {
                    is_clause = true;
                    break;
                }
            }
            if (!is_clause && py_src[i] != '@') {
                stmts++;
                if (stmts > 1) {
                    return true;
                }
            }
            at_line_start = false;
        }

        if (py_src[i] == '\'' || py_src[i] == '"') {
            char q = py_src[i];
            bool triple = (i + 2 < len && py_src[i + 1] == q && py_src[i + 2] == q);
            i += triple ? 3 : 1;
            while (i < len) {
                if (py_src[i] == '\\' && i + 1 < len) {
                    i += 2;
                    continue;
                }
                if (triple && i + 2 < len && py_src[i] == q && py_src[i + 1] == q && py_src[i + 2] == q) {
                    i += 2;
                    break;
                }
                if (!triple && py_src[i] == q) {
                    break;
                }
                i++;
            }
            continue;
        }
        if (py_src[i] == '#') {
            while (i < len && py_src[i] != '\n') i++;
            if (i < len && py_src[i] == '\n' && d_p == 0 && d_b == 0 && d_c == 0) {
                at_line_start = true;
            }
            continue;
        }
        if (py_src[i] == '(') d_p++;
        else if (py_src[i] == ')' && d_p > 0) d_p--;
        else if (py_src[i] == '[') d_b++;
        else if (py_src[i] == ']' && d_b > 0) d_b--;
        else if (py_src[i] == '{') d_c++;
        else if (py_src[i] == '}' && d_c > 0) d_c--;
        else if (py_src[i] == '\n' && d_p == 0 && d_b == 0 && d_c == 0) {
            at_line_start = true;
        }
    }
    return false;
}

/* Check if transpiled source's last executable line is a __sh_exec(...) shell statement */
static bool chunk_ends_with_sh_exec(const char *py_src) {
    if (!py_src) return false;
    size_t len = strlen(py_src);
    size_t pos = len;
    while (pos > 0) {
        size_t le = pos;
        if (py_src[le - 1] == '\n') le--;
        size_t ls = le;
        while (ls > 0 && py_src[ls - 1] != '\n') ls--;
        pos = ls;

        size_t s = ls;
        while (s < le && (py_src[s] == ' ' || py_src[s] == '\t' || py_src[s] == '\r')) s++;
        if (s >= le || py_src[s] == '#') {
            continue;
        }
        return (le - s >= 10 && memcmp(py_src + s, "__sh_exec(", 10) == 0);
    }
    return false;
}

static int run_python_source(const char *py_src, const char *source_label,
                             bool is_single_repl, int *out_forced_exit) {
    mp_parse_input_kind_t input_kind =
        (is_single_repl && !has_multiple_toplevel_stmts(py_src))
        ? MP_PARSE_SINGLE_INPUT
        : MP_PARSE_FILE_INPUT;

    bool use_shell_rc = chunk_ends_with_sh_exec(py_src);
    mpsh_reset_sh_exec_rc();

    mp_hal_set_interrupt_char(CHAR_CTRL_C);
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        qstr src_qstr = source_label ? qstr_from_str(source_label) : MP_QSTR__lt_stdin_gt_;
        mp_lexer_t *lex = mp_lexer_new_from_str_len(src_qstr, py_src, strlen(py_src), false);
        if (input_kind == MP_PARSE_FILE_INPUT && source_label) {
            mp_store_global(MP_QSTR___file__, MP_OBJ_NEW_QSTR(src_qstr));
        }
        mp_parse_tree_t parse_tree = mp_parse(lex, input_kind);
        mp_obj_t module_fun = mp_compile(&parse_tree, src_qstr, input_kind == MP_PARSE_SINGLE_INPUT);
        if (!mp_compile_only) {
            mp_call_function_0(module_fun);
        }
        mp_hal_set_interrupt_char(-1);
        mpsh_restore_shell_signals();
        mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
        nlr_pop();
        return use_shell_rc ? mpsh_get_sh_exec_rc() : 0;
    } else {
        mp_hal_set_interrupt_char(-1);
        mpsh_restore_shell_signals();
        mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_CLEAR_EXCEPTIONS);
        return handle_uncaught_exception(nlr.ret_val, out_forced_exit);
    }
}

int mpsh_eval_chunk(const char *src, bool is_interactive, int *out_forced_exit) {
    if (out_forced_exit) {
        *out_forced_exit = 0;
    }
    mpsh_buf_t py_buf;
    mpsh_buf_init(&py_buf);
    mpsh_line_kind_t kind = mpsh_classify_and_transpile(src, &py_buf, is_interactive);

    int rc = 0;
    if (kind == MPSH_LINE_EMPTY) {
        mpsh_buf_free(&py_buf);
        return 0;
    } else if (kind == MPSH_LINE_PURE_SHELL) {
        /* Pure shell fast-path: bypass MicroPython compiler completely! */
        nlr_buf_t nlr;
        if (nlr_push(&nlr) == 0) {
            rc = mpsh_exec_pure_shell_line(src);
            nlr_pop();
        } else {
            rc = handle_uncaught_exception(nlr.ret_val, out_forced_exit);
        }
        mpsh_restore_shell_signals();
    } else {
        rc = run_python_source(py_buf.data ? py_buf.data : "", "<mpsh>", is_interactive, out_forced_exit);
    }

    mpsh_buf_free(&py_buf);
    return rc;
}

/* ==========================================================================
 * History & Dynamic Xonsh-Style Prompt Formatting
 * ========================================================================== */

static void mpsh_read_history(void) {
    readline_init0();
    const char *home = mpsh_os_home();
    if (!home) {
        return;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.mpsh_history", home);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return;
    }
    vstr_t vstr;
    vstr_init(&vstr, 64);
    for (;;) {
        char c;
        ssize_t sz = read(fd, &c, 1);
        if (sz < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (sz == 0 || c == '\n') {
            if (vstr.len > 0) {
                readline_push_history(vstr_null_terminated_str(&vstr));
            }
            if (sz == 0) break;
            vstr_reset(&vstr);
        } else {
            vstr_add_byte(&vstr, c);
        }
    }
    vstr_clear(&vstr);
    close(fd);
}

static void mpsh_write_history(void) {
    const char *home = mpsh_os_home();
    if (!home || MP_STATE_THREAD(gc_lock_depth) != 0) {
        return;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.mpsh_history", home);
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) {
        return;
    }
    for (int i = MP_ARRAY_SIZE(MP_STATE_PORT(readline_hist)) - 1; i >= 0; i--) {
        const char *line = MP_STATE_PORT(readline_hist)[i];
        if (line != NULL) {
            while (write(fd, line, strlen(line)) == -1 && errno == EINTR) {}
            while (write(fd, "\n", 1) == -1 && errno == EINTR) {}
        }
    }
    close(fd);
}

char *mpsh_format_prompt(void) {
    /* Check if user configured $PROMPT in @.env (supports callable or string!) */
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t env_obj = mpsh_get_env_obj();
        mp_obj_t get_m[4];
        mp_load_method(env_obj, MP_QSTR_get, get_m);
        get_m[2] = MP_OBJ_NEW_QSTR(MP_QSTR_PROMPT);
        get_m[3] = mp_const_none;
        mp_obj_t pval = mp_call_method_n_kw(2, 0, get_m);
        if (pval != mp_const_none) {
            if (mp_obj_is_callable(pval)) {
                pval = mp_call_function_0(pval);
            }
            if (mp_obj_is_str(pval)) {
                const char *ps = mp_obj_str_get_str(pval);
                nlr_pop();
                return strdup(ps);
            }
        }
        nlr_pop();
    } else {
        /* Ignore prompt error and fall back to default prompt */
    }

    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd))) {
        strcpy(cwd, "?");
    }
    char home_buf[PATH_MAX];
    const char *home = mpsh_env_get_cstr("HOME", home_buf, sizeof(home_buf));
    char disp_cwd[PATH_MAX];
    if (home && home[0] && strncmp(cwd, home, strlen(home)) == 0 &&
        (cwd[strlen(home)] == '/' || cwd[strlen(home)] == '\0')) {
        snprintf(disp_cwd, sizeof(disp_cwd), "~%s", cwd + strlen(home));
    } else {
        snprintf(disp_cwd, sizeof(disp_cwd), "%s", cwd);
    }

    char user_buf[128];
    const char *user = mpsh_env_get_cstr("USER", user_buf, sizeof(user_buf));
    if (!user) {
        mpsh_os_username(user_buf, sizeof(user_buf));
        user = user_buf;
    }
    char host[128];
    mpsh_os_hostname(host, sizeof(host));

    mpsh_buf_t pb;
    mpsh_buf_init(&pb);
    mpsh_buf_printf(&pb, "\033[1;32m%s@%s\033[0m \033[1;34m%s\033[0m \033[1;36m@\033[0m ",
                    user, host, disp_cwd);
    return pb.data;
}

/* ==========================================================================
 * Interactive Hybrid REPL & Script File Execution
 * ========================================================================== */

/* Measure visible terminal column width of the last line of `ps1` (stripping ANSI escapes & counting wcwidth) */
static size_t visible_prompt_last_line_cols(const char *ps1) {
    if (!ps1) return 0;
    const char *last_nl = strrchr(ps1, '\n');
    const char *s = last_nl ? (last_nl + 1) : ps1;
    size_t slen = strlen(s);
    size_t cols = 0;
    for (size_t i = 0; i < slen;) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0x01 || c == 0x02 || c == '\r') {
            i++;
            continue;
        }
        if (c == 0x1b) {
            i++;
            if (s[i] == '[') { /* CSI: ESC [ ... <0x40..0x7E> */
                i++;
                while (s[i] && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7e)) {
                    i++;
                }
                if (s[i]) i++;
            } else if (s[i] == ']') { /* OSC: ESC ] ... (BEL or ST) */
                i++;
                while (s[i]) {
                    if ((unsigned char)s[i] == 0x07) { i++; break; }
                    if ((unsigned char)s[i] == 0x1b && s[i + 1] == '\\') { i += 2; break; }
                    i++;
                }
            } else if (s[i]) {
                i++;
            }
            continue;
        }
        size_t n = 1;
        uint32_t cp = mpsh_utf8_decode(s + i, slen - i, &n);
        cols += mpsh_codepoint_width(cp);
        i += (n > 0) ? n : 1;
    }
    return cols;
}

/* Build a continuation prompt right-aligned to the exact column where `ps1` ends */
static char *format_aligned_continuation_prompt(const char *ps1) {
    size_t cols = visible_prompt_last_line_cols(ps1);
    size_t term_cols = mpsh_get_term_cols();
    if (cols > term_cols / 2) {
        cols = term_cols / 2;
    }

    mpsh_buf_t pb;
    mpsh_buf_init(&pb);
    if (cols >= 4) {
        for (size_t i = 0; i < cols - 4; i++) {
            mpsh_buf_push(&pb, ' ');
        }
        mpsh_buf_puts(&pb, "\033[2m...\033[0m ");
    } else if (cols >= 2) {
        for (size_t i = 0; i < cols - 2; i++) {
            mpsh_buf_push(&pb, ' ');
        }
        mpsh_buf_puts(&pb, "\033[2m.\033[0m ");
    } else {
        mpsh_buf_puts(&pb, "\033[2m...\033[0m ");
    }
    return pb.data;
}

static int read_repl_line_ex(vstr_t *line, const char *prompt_str, size_t initial_indent,
                             const char *block_so_far, bool is_continuation) {
    mp_hal_stdio_mode_raw();
    int ret = mpsh_readline_ex(line, prompt_str, initial_indent, block_so_far, is_continuation);
    mp_hal_stdio_mode_orig();
    return ret;
}

static int run_interactive_repl(void) {
    printf("%s on %s — Xonsh-compatible hybrid shell\n",
           MICROPY_BANNER_NAME_AND_VERSION, MICROPY_PY_SYS_PLATFORM);
    printf("Type Python 3, POSIX shell pipelines, or hybrid expressions; Ctrl-D to exit.\n");

    vstr_t line;
    vstr_init(&line, 128);
    mpsh_buf_t chunk;
    mpsh_buf_init(&chunk);
    int last_rc = 0;

    for (;;) {
        mpsh_jobs_reap_background(true);
        mpsh_buf_clear(&chunk);

        char *ps1 = mpsh_format_prompt();
        char *ps2 = format_aligned_continuation_prompt(ps1);
        vstr_reset(&line);
        int r = read_repl_line_ex(&line, ps1, 0, NULL, false);
        free(ps1);

        if (r == CHAR_CTRL_D) {
            if (line.len == 0) {
                free(ps2);
                printf("\n");
                break;
            }
        }
        if (r == CHAR_CTRL_C) {
            free(ps2);
            printf("\n");
            continue;
        }

        mpsh_buf_append(&chunk, line.buf ? line.buf : "", line.len);

        while (mpsh_needs_more_input(chunk.data ? chunk.data : "")) {
            bool in_mstr = false;
            size_t next_indent = mpsh_compute_next_indent(chunk.data ? chunk.data : "", &in_mstr);
            vstr_reset(&line);
            int r2 = read_repl_line_ex(&line, ps2, next_indent, chunk.data ? chunk.data : "", true);
            if (r2 == CHAR_CTRL_C) {
                printf("\n");
                mpsh_buf_clear(&chunk);
                break;
            }
            if (r2 == CHAR_CTRL_D && line.len == 0) {
                mpsh_buf_push(&chunk, '\n');
                break;
            }
            if (!in_mstr && line.len == 0) {
                /* Blank (or cleared auto-indent) line terminates multi-line block! */
                mpsh_buf_push(&chunk, '\n');
                break;
            }
            mpsh_buf_push(&chunk, '\n');
            mpsh_buf_append(&chunk, line.buf ? line.buf : "", line.len);
        }
        free(ps2);

        if (chunk.len == 0) {
            continue;
        }

        int forced_exit = 0;
        last_rc = mpsh_eval_chunk(chunk.data, true, &forced_exit);
        if (forced_exit & MPSH_FORCED_EXIT) {
            last_rc = forced_exit & 0xff;
            break;
        }
    }

    mpsh_buf_free(&chunk);
    vstr_clear(&line);
    return last_rc;
}

static char *slurp_fd(int fd, size_t *out_len) {
    mpsh_buf_t b;
    mpsh_buf_init(&b);
    char tmp[4096];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            mpsh_buf_append(&b, tmp, (size_t)n);
        } else if (n == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            mpsh_buf_free(&b);
            return NULL;
        }
    }
    if (out_len) *out_len = b.len;
    if (!b.data) {
        return strdup("");
    }
    return b.data;
}

static int run_script_file(const char *filepath) {
    int fd = open(filepath, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "mpsh: can't open file '%s': %s\n", filepath, strerror(errno));
        return 2;
    }
    size_t len = 0;
    char *content = slurp_fd(fd, &len);
    close(fd);
    if (!content) {
        fprintf(stderr, "mpsh: error reading '%s'\n", filepath);
        return 2;
    }

    const char *src = content;
    /* Skip leading #! shebang line while keeping line count aligned */
    if (src[0] == '#' && src[1] == '!') {
        const char *nl = strchr(src, '\n');
        src = nl ? nl : (src + len);
    }

    mpsh_buf_t py_buf;
    mpsh_buf_init(&py_buf);
    mpsh_line_kind_t kind = mpsh_classify_and_transpile(src, &py_buf, false);
    int forced = 0;
    int rc = 0;
    if (kind == MPSH_LINE_PYTHON) {
        rc = run_python_source(py_buf.data ? py_buf.data : "", filepath, false, &forced);
    }
    mpsh_buf_free(&py_buf);
    free(content);
    if (forced & MPSH_FORCED_EXIT) {
        return forced & 0xff;
    }
    return rc;
}

static void maybe_load_rc_file(const char *custom_rc) {
    if (custom_rc != NULL) {
        run_script_file(custom_rc);
        return;
    }
    const char *home = mpsh_os_home();
    if (!home) return;
    const char *candidates[] = { ".mpshrc", ".mpshrc.xsh", NULL };
    char path[PATH_MAX];
    for (size_t i = 0; candidates[i]; i++) {
        snprintf(path, sizeof(path), "%s/%s", home, candidates[i]);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            run_script_file(path);
            break;
        }
    }
}

/* ==========================================================================
 * Main & VM Setup
 * ========================================================================== */

static void print_usage(const char *prog) {
    printf(
        "usage: %s [options] [-c <command> | <file.xsh>] [args ...]\n"
        "\n"
        "Options:\n"
        "  -c <cmd>              Execute hybrid Python/shell command string and exit\n"
        "  -i                    Enter interactive shell after executing -c or script\n"
        "  -D<NAME>=<VAL>        Set environment variable $NAME in @.env at startup\n"
        "  --rc <file>           Load custom RC file on startup instead of ~/.mpshrc\n"
        "  --no-rc               Do not load ~/.mpshrc on interactive startup\n"
        "  --dump-transpile <s>  Print transpiled MicroPython code (or [PURE_SHELL]) and exit\n"
        "  -X heapsize=<n>[K|M]  Configure MicroPython GC heap size (default %ldM)\n"
        "  --version             Show version information\n"
        "  -h, --help            Show this help message\n",
        prog, heap_size / (1024 * 1024));
}

#if MICROPY_PY_SYS_EXECUTABLE
extern mp_obj_str_t mp_sys_executable_obj;
static char *executable_path = NULL;
#endif

MP_NOINLINE int main_(int argc, char **argv);

int main(int argc, char **argv) {
    #if MICROPY_PY_THREAD
    mp_thread_init();
    #endif
    mp_uint_t stack_size = 64000 * UNIX_STACK_MULTIPLIER;
    mp_cstack_init_with_sp_here(stack_size);
    return main_(argc, argv);
}

MP_NOINLINE int main_(int argc, char **argv) {
    /* Pre-scan -h/--help/--version/-X heapsize before allocating heap */
    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "-c") == 0 || argv[a][0] != '-') {
            break;
        }
        if (strcmp(argv[a], "-h") == 0 || strcmp(argv[a], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[a], "--version") == 0) {
            printf("%s; %s\n", MICROPY_BANNER_NAME_AND_VERSION, MICROPY_BANNER_MACHINE);
            return 0;
        }
        if (strcmp(argv[a], "-X") == 0 && a + 1 < argc) {
            a++;
            if (strncmp(argv[a], "heapsize=", 9) == 0) {
                char *end = NULL;
                long sz = strtol(argv[a] + 9, &end, 0);
                if (end && (*end == 'k' || *end == 'K')) sz *= 1024;
                else if (end && (*end == 'm' || *end == 'M')) sz *= 1024 * 1024;
                if (sz >= 65536) heap_size = sz;
            }
        }
    }

    char *heap = malloc((size_t)heap_size);
    if (!heap) {
        fprintf(stderr, "mpsh: failed to allocate %ld bytes for MicroPython heap\n", heap_size);
        return 1;
    }
    gc_init(heap, heap + heap_size);
    mp_init();

    #if MICROPY_EMIT_NATIVE
    MP_STATE_VM(default_emit_opt) = emit_opt;
    #endif

    /* Mount POSIX host filesystem at '/' in MicroPython VFS */
    {
        mp_obj_t vfs_args[2] = {
            MP_OBJ_TYPE_GET_SLOT(&mp_type_vfs_posix, make_new)(&mp_type_vfs_posix, 0, 0, NULL),
            MP_OBJ_NEW_QSTR(MP_QSTR__slash_),
        };
        mp_vfs_mount(2, vfs_args, (mp_map_t *)&mp_const_empty_map);
        MP_STATE_VM(vfs_cur) = MP_STATE_VM(vfs_mount_table);
        while (MP_STATE_VM(vfs_cur)->next != NULL) {
            MP_STATE_VM(vfs_cur) = MP_STATE_VM(vfs_cur)->next;
        }
    }

    /* Configure sys.path */
    {
        mp_sys_path = mp_obj_new_list(0, NULL);
        mp_obj_list_append(mp_sys_path, MP_OBJ_NEW_QSTR(MP_QSTR_));
        const char *home = mpsh_os_home();
        const char *path = getenv("MICROPYPATH");
        if (!path) path = MICROPY_PY_SYS_PATH_DEFAULT;
        while (*path) {
            const char *end = strchr(path, MPSH_PATH_SEP);
            size_t plen = end ? (size_t)(end - path) : strlen(path);
            if (plen >= 2 && path[0] == '~' && path[1] == '/' && home) {
                vstr_t v;
                vstr_init(&v, strlen(home) + plen);
                vstr_add_str(&v, home);
                vstr_add_strn(&v, path + 1, plen - 1);
                mp_obj_list_append(mp_sys_path, mp_obj_new_str_from_vstr(&v));
            } else if (plen > 0) {
                mp_obj_list_append(mp_sys_path, mp_obj_new_str(path, plen));
            }
            if (!end) break;
            path = end + 1;
        }
    }
    mp_obj_list_init(MP_OBJ_TO_PTR(mp_sys_argv), 0);

    #if MICROPY_PY_SYS_EXECUTABLE
    executable_path = realpath(argv[0], NULL);
    if (executable_path) {
        mp_obj_str_set_data(&mp_sys_executable_obj, (const byte *)executable_path, strlen(executable_path));
    }
    #endif

    /* Parse CLI arguments */
    bool inspect = false;
    bool no_rc = false;
    const char *custom_rc_file = NULL;
    const char *cmd_str = NULL;
    const char *dump_str = NULL;
    const char *script_file = NULL;
    int arg_start = argc;

    typedef struct { char *k; char *v; } d_def_t;
    d_def_t *d_defs = NULL;
    size_t n_d_defs = 0;

    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "-i") == 0) {
            inspect = true;
        } else if (strcmp(argv[a], "--no-rc") == 0) {
            no_rc = true;
        } else if (strcmp(argv[a], "--rc") == 0) {
            if (a + 1 >= argc) {
                fprintf(stderr, "mpsh: --rc requires a file path\n");
                return 2;
            }
            custom_rc_file = argv[++a];
        } else if (strncmp(argv[a], "--rc=", 5) == 0) {
            custom_rc_file = argv[a] + 5;
        } else if (strcmp(argv[a], "-X") == 0 && a + 1 < argc) {
            a++;
        } else if (strncmp(argv[a], "-D", 2) == 0) {
            const char *kv = (argv[a][2] != '\0') ? (argv[a] + 2) : ((a + 1 < argc) ? argv[++a] : NULL);
            if (kv) {
                const char *eq = strchr(kv, '=');
                d_defs = realloc(d_defs, (n_d_defs + 1) * sizeof(d_def_t));
                if (eq) {
                    d_defs[n_d_defs].k = strndup(kv, (size_t)(eq - kv));
                    d_defs[n_d_defs].v = strdup(eq + 1);
                } else {
                    d_defs[n_d_defs].k = strdup(kv);
                    d_defs[n_d_defs].v = strdup("True");
                }
                n_d_defs++;
            }
        } else if (strcmp(argv[a], "--dump-transpile") == 0) {
            if (a + 1 >= argc) {
                fprintf(stderr, "mpsh: --dump-transpile requires an argument\n");
                return 2;
            }
            dump_str = argv[++a];
            break;
        } else if (strcmp(argv[a], "-c") == 0) {
            if (a + 1 >= argc) {
                fprintf(stderr, "mpsh: -c requires a command string\n");
                return 2;
            }
            cmd_str = argv[a + 1];
            arg_start = a + 2;
            mp_obj_list_append(mp_sys_argv, MP_OBJ_NEW_QSTR(qstr_from_str("-c")));
            for (int k = arg_start; k < argc; k++) {
                mp_obj_list_append(mp_sys_argv, MP_OBJ_NEW_QSTR(qstr_from_str(argv[k])));
            }
            break;
        } else if (argv[a][0] == '-') {
            fprintf(stderr, "mpsh: unrecognized option '%s'\n", argv[a]);
            return 2;
        } else {
            script_file = argv[a];
            arg_start = a;
            for (int k = a; k < argc; k++) {
                mp_obj_list_append(mp_sys_argv, MP_OBJ_NEW_QSTR(qstr_from_str(argv[k])));
            }
            break;
        }
    }

    mpsh_rt_init(argc, argv, arg_start < argc ? arg_start : 0);
    for (size_t i = 0; i < n_d_defs; i++) {
        mpsh_env_set_cstr(d_defs[i].k, d_defs[i].v);
        free(d_defs[i].k);
        free(d_defs[i].v);
    }
    free(d_defs);

    if (dump_str) {
        mpsh_buf_t out;
        mpsh_buf_init(&out);
        mpsh_line_kind_t k = mpsh_classify_and_transpile(dump_str, &out, true);
        if (k == MPSH_LINE_EMPTY) {
            printf("[EMPTY]\n");
        } else if (k == MPSH_LINE_PURE_SHELL) {
            printf("[PURE_SHELL] %s\n", dump_str);
        } else {
            printf("%s\n", out.data ? out.data : "");
        }
        mpsh_buf_free(&out);
        mp_deinit();
        free(heap);
        return 0;
    }

    bool will_repl = (cmd_str == NULL && script_file == NULL && isatty(STDIN_FILENO)) || inspect;
    mpsh_jobs_init(will_repl);

    bool rc_loaded = false;
    if (!no_rc && custom_rc_file != NULL) {
        maybe_load_rc_file(custom_rc_file);
        rc_loaded = true;
    }

    int ret = 0;
    if (cmd_str != NULL) {
        int forced = 0;
        ret = mpsh_eval_chunk(cmd_str, true, &forced);
        if (forced & MPSH_FORCED_EXIT) {
            ret = forced & 0xff;
            inspect = false;
        }
    } else if (script_file != NULL) {
        /* Prepend script base directory to sys.path */
        char *rp = realpath(script_file, NULL);
        if (rp) {
            char *sl = strrchr(rp, '/');
            if (sl) {
                mp_obj_list_store(mp_sys_path, MP_OBJ_NEW_SMALL_INT(0),
                                  mp_obj_new_str(rp, (size_t)(sl - rp)));
            }
            free(rp);
        }
        ret = run_script_file(script_file);
    } else if (!isatty(STDIN_FILENO)) {
        size_t slen = 0;
        char *stdin_src = slurp_fd(STDIN_FILENO, &slen);
        if (stdin_src) {
            mpsh_buf_t py_buf;
            mpsh_buf_init(&py_buf);
            mpsh_line_kind_t kind = mpsh_classify_and_transpile(stdin_src, &py_buf, false);
            int forced = 0;
            if (kind == MPSH_LINE_PYTHON) {
                ret = run_python_source(py_buf.data ? py_buf.data : "", "<stdin>", false, &forced);
            }
            if (forced & MPSH_FORCED_EXIT) {
                ret = forced & 0xff;
            }
            mpsh_buf_free(&py_buf);
            free(stdin_src);
        }
    }

    if ((cmd_str == NULL && script_file == NULL && isatty(STDIN_FILENO)) || inspect) {
        if (!no_rc && !rc_loaded) {
            maybe_load_rc_file(custom_rc_file);
        }
        mpsh_read_history();
        ret = run_interactive_repl();
        mpsh_write_history();
    }

    #if MICROPY_PY_SYS_ATEXIT
    if (mp_obj_is_callable(MP_STATE_VM(sys_exitfunc))) {
        nlr_buf_t nlr;
        if (nlr_push(&nlr) == 0) {
            mp_call_function_0(MP_STATE_VM(sys_exitfunc));
            nlr_pop();
        }
    }
    #endif

    #if MICROPY_PY_THREAD
    mp_thread_deinit();
    #endif

    mp_deinit();
    free(heap);
    #if MICROPY_PY_SYS_EXECUTABLE
    free(executable_path);
    #endif
    return ret & 0xff;
}

void nlr_jump_fail(void *val) {
    mp_hal_stdio_mode_orig();
    fprintf(stderr, "mpsh: FATAL uncaught NLR %p\n", val);
    exit(1);
}
