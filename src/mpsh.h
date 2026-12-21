#ifndef MPSH_H
#define MPSH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "platform.h"

#include "py/compile.h"
#include "py/runtime.h"
#include "py/builtin.h"
#include "py/obj.h"
#include "py/objstr.h"
#include "py/objlist.h"
#include "py/gc.h"
#include "py/mphal.h"

/* Dynamic growable byte/string buffer for native C lexer, transpiler, and capture */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} mpsh_buf_t;

void mpsh_buf_init(mpsh_buf_t *b);
void mpsh_buf_free(mpsh_buf_t *b);
void mpsh_buf_clear(mpsh_buf_t *b);
void mpsh_buf_reserve(mpsh_buf_t *b, size_t extra);
void mpsh_buf_push(mpsh_buf_t *b, char c);
void mpsh_buf_append(mpsh_buf_t *b, const char *s, size_t n);
void mpsh_buf_puts(mpsh_buf_t *b, const char *s);
void mpsh_buf_printf(mpsh_buf_t *b, const char *fmt, ...);

/* Subprocess capture / execution modes (matching Xonsh operators) */
typedef enum {
    MPSH_SUBPROC_STATEMENT = 0, /* Top-level or statement command (like ![cmd] / direct) */
    MPSH_SUBPROC_CAPTURE_STR,   /* $(cmd)  -> str (or list/dict with @lines/@json) */
    MPSH_SUBPROC_CAPTURE_OBJ,   /* !(cmd)  -> CommandPipeline (captured stdout & stderr, non-raising) */
    MPSH_SUBPROC_HIDDEN_OBJ,    /* ![cmd]  -> CommandPipeline (streamed to terminal) */
    MPSH_SUBPROC_UNCAPTURED,    /* $[cmd]  -> None (always streamed directly to terminal) */
    MPSH_SUBPROC_INJECT,        /* @$(cmd) -> list[str] (shell-split captured stdout) */
} mpsh_subproc_mode_t;

/* Redirection descriptor */
typedef enum {
    MPSH_REDIR_IN = 0,          /* < file */
    MPSH_REDIR_OUT_TRUNC,       /* > / o> / out> / 1> file */
    MPSH_REDIR_OUT_APPEND,      /* >> / o>> / out>> / 1>> file */
    MPSH_REDIR_ERR_TRUNC,       /* 2> / e> / err> file */
    MPSH_REDIR_ERR_APPEND,      /* 2>> / e>> / err>> file */
    MPSH_REDIR_ALL_TRUNC,       /* &> / a> / all> file */
    MPSH_REDIR_ALL_APPEND,      /* &>> / a>> / all>> file */
    MPSH_REDIR_ERR_TO_OUT,      /* 2>&1 / e>o / err>out / 2>1 / e>&1 */
    MPSH_REDIR_OUT_TO_ERR,      /* 1>&2 / o>e / out>err / 1>2 / o>&2 */
} mpsh_redir_kind_t;

typedef struct {
    mpsh_redir_kind_t kind;
    char *target;               /* Expanded target filename (NULL for fd dup kinds) */
} mpsh_redir_t;

/* Inline per-command environment override ($KEY=VAL cmd) */
typedef struct {
    char *key;
    char *val;                  /* NULL means unset / @.env.DELETE_VAR */
} mpsh_env_kv_t;

/* Single stage in a pipeline */
typedef struct {
    char **argv;
    size_t argc;
    size_t argv_cap;

    mpsh_redir_t *redirs;
    size_t n_redirs;
    size_t redir_cap;

    mpsh_env_kv_t *env_overrides;
    size_t n_env;
    size_t env_cap;

    bool pipe_stderr;           /* e>p / err>p / 2>p */
    bool pipe_all;              /* a>p / all>p / &>p */
    char *subshell_code;        /* Non-NULL if stage is a (subshell ...) */
    mp_obj_t callable_alias;    /* Non-MP_OBJ_NULL if stage target is a Python callable */
} mpsh_stage_t;

/* Logical connector after a pipeline */
typedef enum {
    MPSH_CONN_NONE = 0,
    MPSH_CONN_SEMI,             /* ; */
    MPSH_CONN_AND,              /* && */
    MPSH_CONN_OR,               /* || */
} mpsh_conn_t;

typedef struct {
    mpsh_stage_t *stages;
    size_t n_stages;
    size_t stage_cap;
    bool background;            /* & */
    mpsh_conn_t next_conn;
} mpsh_pipeline_t;

typedef struct {
    mpsh_pipeline_t *pipes;
    size_t n_pipes;
    size_t pipe_cap;
} mpsh_chain_t;

/* CommandPipeline MicroPython object */
typedef struct _mpsh_cmd_pipeline_obj_t {
    mp_obj_base_t base;
    pid_t pgid;
    pid_t last_pid;
    int out_fd;                 /* -1 if closed/already drained */
    int err_fd;                 /* -1 if closed/already drained */
    bool ended;
    int returncode;
    mpsh_buf_t raw_out_buf;
    mpsh_buf_t raw_err_buf;
    mp_obj_t args_list;
    bool captured;
} mpsh_cmd_pipeline_obj_t;

extern const mp_obj_type_t mpsh_cmd_pipeline_type;
extern const mp_obj_type_t mpsh_xonsh_list_type;
extern const mp_obj_type_t mpsh_posix_path_type;

/* Runtime & Environment Bridge (xonsh_rt.c) */
void mpsh_rt_init(int argc, char **argv, int arg_start);
mp_obj_t mpsh_get_xonsh_obj(void);
mp_obj_t mpsh_get_env_obj(void);
mp_obj_t mpsh_get_aliases_obj(void);
mp_obj_t mpsh_get_delete_var_sentinel(void);

bool mpsh_env_get_bool(qstr key, bool def_val);
const char *mpsh_env_get_cstr(const char *key, char *scratch, size_t scratch_sz);
bool mpsh_env_lookup_cstr(const char *key, size_t key_len, mpsh_buf_t *out);
void mpsh_env_set_cstr(const char *key, const char *val);
void mpsh_env_unset_cstr(const char *key);
char **mpsh_env_build_envp(const mpsh_env_kv_t *overrides, size_t n_overrides);
void mpsh_env_free_envp(char **envp);
void mpsh_rt_set_lastcmd(mp_obj_t pipeline_obj);
void mpsh_reset_sh_exec_rc(void);
int mpsh_get_sh_exec_rc(void);

/* Scope & Command Resolution */
bool mpsh_is_in_python_scope(const char *name, size_t len, bool *is_builtin_only);
bool mpsh_is_alias(const char *name, size_t len);
bool mpsh_is_shell_builtin(const char *name, size_t len);
bool mpsh_resolve_executable(const char *name, char *out_path, size_t out_sz);

/* Globbing & Path expansion */
mp_obj_t mpsh_glob_eval(const char *kind, const char *pattern);
void mpsh_expand_tilde(const char *in, mpsh_buf_t *out);
bool mpsh_glob_expand_word(const char *pattern, char ***out_items, size_t *out_count);

/* Command Pipeline object helpers */
mp_obj_t mpsh_cmd_pipeline_new(pid_t pgid, pid_t last_pid, int out_fd, int err_fd,
                               bool ended, int returncode,
                               const char *out_data, size_t out_len,
                               const char *err_data, size_t err_len,
                               mp_obj_t args_list, bool captured);
void mpsh_cmd_pipeline_wait(mpsh_cmd_pipeline_obj_t *self);
mp_obj_t mpsh_format_captured_stdout(const char *raw, size_t len, const char *decorator);
bool mpsh_unwrap_at_box(mp_obj_t obj, mp_obj_t *out_val);

/* Job Controller & Shell Engine (jobs.c) */
void mpsh_jobs_init(bool interactive);
void mpsh_jobs_reap_async(void);
void mpsh_jobs_reap_background(bool notify);
bool mpsh_jobs_has_active(void);
void mpsh_restore_shell_signals(void);
int mpsh_exec_pure_shell_line(const char *line);
mp_obj_t mpsh_exec_subproc_spec(mp_obj_t spec, mpsh_subproc_mode_t mode);
void mpsh_shell_split(const char *s, size_t len, char ***out_tokens, size_t *out_count);

/* Dirstack & Shell Builtins */
int mpsh_builtin_run(char **argv, size_t argc, int in_fd, int out_fd, int err_fd, bool in_child);
int mpsh_source_bash_cmd(char **argv, size_t argc, int out_fd, int err_fd);
void mpsh_notify_chdir(const char *new_pwd);
void mpsh_set_zoxide_enabled(bool enabled);

/* Hybrid Pre-Lexer & Transpiler (transpile.c) */
typedef enum {
    MPSH_LINE_EMPTY = 0,
    MPSH_LINE_PURE_SHELL,       /* Fast-path: execute directly via POSIX job controller */
    MPSH_LINE_PYTHON,           /* Pure or transpiled Python: pass to MicroPython compiler */
} mpsh_line_kind_t;

mpsh_line_kind_t mpsh_classify_and_transpile(const char *src, mpsh_buf_t *out_py, bool is_single_repl);
bool mpsh_needs_more_input(const char *src);
size_t mpsh_compute_next_indent(const char *src, bool *out_in_multiline_str);
bool mpsh_compute_auto_dedent(const char *block_so_far, const char *cur_line, size_t cur_len, size_t *out_new_indent);

/* Enhanced Interactive Line Editor (readline_mpsh.c) */
struct _vstr_t;
int mpsh_readline_ex(struct _vstr_t *line, const char *prompt, size_t initial_indent,
                     const char *block_so_far, bool is_continuation);

/* Top-level execution (main.c) */
int mpsh_eval_chunk(const char *src, bool is_interactive, int *out_forced_exit);
char *mpsh_format_prompt(void);

/* Hybrid Tab Completion Engine (complete.c) */
typedef struct {
    char *replacement;          /* Text to replace line[replace_start .. cursor_pos) */
    char *display;              /* Short label to show in multi-column completion grid */
    bool is_dir;                /* Highlight as directory in grid */
    char append_char;           /* Trailing char on unique match (' ' or '\0') */
} mpsh_comp_item_t;

typedef struct {
    size_t replace_start;       /* Offset into current line where replacement begins */
    mpsh_comp_item_t *items;
    size_t count;
    size_t cap;
} mpsh_completions_t;

void mpsh_complete_line(const char *line, size_t cursor_pos, bool is_continuation, mpsh_completions_t *out);
void mpsh_completions_free(mpsh_completions_t *c);

#endif /* MPSH_H */
