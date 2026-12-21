#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#include <termios.h>
#endif

#include "py/bc.h"
#include "py/objfun.h"
#include "mpsh.h"

static inline int mpsh_pipe(int fds[2]) {
#ifdef _WIN32
    return _pipe(fds, 65536, _O_BINARY);
#else
    return pipe(fds);
#endif
}

/* ==========================================================================
 * Interactive Job Control State & Job Table
 * ========================================================================== */

typedef enum {
    JOB_UNUSED = 0,
    JOB_RUNNING,
    JOB_STOPPED,
    JOB_DONE,
} job_state_t;

typedef struct {
    int id;
    pid_t pgid;
    pid_t last_pid;
    job_state_t state;
    int exit_code;
    char *cmd;
#ifndef _WIN32
    struct termios saved_tmodes;
#endif
    bool has_tmodes;
} mpsh_job_t;

#define MAX_JOBS 64

static bool g_interactive_tty = false;
static bool g_zoxide_enabled = false;
static int g_tty_fd = STDIN_FILENO;
#ifndef _WIN32
static pid_t g_shell_pgid = 0;
static struct termios g_shell_tmodes;
#endif
static mpsh_job_t g_jobs[MAX_JOBS];
static int g_next_job_id = 1;

/* Native C directory stack for pushd / popd / dirs / $AUTO_PUSHD */
static char **g_dirstack = NULL;
static size_t g_dirstack_len = 0;
static size_t g_dirstack_cap = 0;

static void dirstack_push(const char *dir) {
    if (g_dirstack_len + 1 > g_dirstack_cap) {
        g_dirstack_cap = g_dirstack_cap ? g_dirstack_cap * 2 : 16;
        g_dirstack = realloc(g_dirstack, g_dirstack_cap * sizeof(char *));
    }
    /* Insert at top (index 0) */
    memmove(g_dirstack + 1, g_dirstack, g_dirstack_len * sizeof(char *));
    g_dirstack[0] = strdup(dir);
    g_dirstack_len++;
}

static char *dirstack_pop(void) {
    if (g_dirstack_len == 0) {
        return NULL;
    }
    char *top = g_dirstack[0];
    g_dirstack_len--;
    memmove(g_dirstack, g_dirstack + 1, g_dirstack_len * sizeof(char *));
    return top;
}

void mpsh_restore_shell_signals(void) {
#ifdef _WIN32
    if (g_interactive_tty) {
        signal(SIGINT, SIG_IGN);
    }
#else
    signal(SIGPIPE, SIG_IGN);
    if (g_interactive_tty) {
        signal(SIGINT, SIG_IGN);
        signal(SIGQUIT, SIG_IGN);
        signal(SIGTSTP, SIG_IGN);
        signal(SIGTTIN, SIG_IGN);
        signal(SIGTTOU, SIG_IGN);
    }
#endif
}

#ifndef _WIN32
static void mpsh_sigchld_nop(int sig) {
    (void)sig;
}

static void reset_child_signals(void) {
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
}
#endif

void mpsh_jobs_init(bool interactive) {
    g_tty_fd = STDIN_FILENO;
#ifdef _WIN32
    g_interactive_tty = interactive && _isatty(g_tty_fd);
    if (g_interactive_tty) {
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut != INVALID_HANDLE_VALUE) {
            DWORD cmode = 0;
            if (GetConsoleMode(hOut, &cmode)) {
                SetConsoleMode(hOut, cmode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
            }
        }
        HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
        if (hErr != INVALID_HANDLE_VALUE) {
            DWORD cmode = 0;
            if (GetConsoleMode(hErr, &cmode)) {
                SetConsoleMode(hErr, cmode | 0x0004);
            }
        }
        mpsh_restore_shell_signals();
    }
#else
    /* Install no-op SIGCHLD handler with SA_RESTART so poll() in readline wakes immediately */
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = mpsh_sigchld_nop;
        sa.sa_flags = SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGCHLD, &sa, NULL);
    }
    g_interactive_tty = interactive && isatty(g_tty_fd);
    if (g_interactive_tty) {
        /* Loop until we are in the foreground if launched as job-controlled shell */
        pid_t tpgrp;
        while ((tpgrp = tcgetpgrp(g_tty_fd)) >= 0 && tpgrp != (g_shell_pgid = getpgrp())) {
            kill(-g_shell_pgid, SIGTTIN);
        }
        mpsh_restore_shell_signals();
        g_shell_pgid = getpid();
        if (setpgid(g_shell_pgid, g_shell_pgid) < 0 && errno != EPERM) {
            /* If session leader, setpgid may return EPERM; getpgrp() is already our pid */
            g_shell_pgid = getpgrp();
        }
        tcsetpgrp(g_tty_fd, g_shell_pgid);
        tcgetattr(g_tty_fd, &g_shell_tmodes);
    } else {
        signal(SIGPIPE, SIG_IGN);
    }
#endif
}

static mpsh_job_t *job_add(pid_t pgid, pid_t last_pid, job_state_t state, const char *cmd) {
    int slot = -1;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].state == JOB_UNUSED) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = 0;
        free(g_jobs[0].cmd);
    }
    g_jobs[slot].id = g_next_job_id++;
    g_jobs[slot].pgid = pgid;
    g_jobs[slot].last_pid = last_pid;
    g_jobs[slot].state = state;
    g_jobs[slot].exit_code = 0;
    g_jobs[slot].cmd = strdup(cmd ? cmd : "");
    g_jobs[slot].has_tmodes = false;
    return &g_jobs[slot];
}

static mpsh_job_t *job_find_by_id(int id) {
    if (id <= 0) {
        /* Most recent active job */
        mpsh_job_t *best = NULL;
        for (int i = 0; i < MAX_JOBS; i++) {
            if (g_jobs[i].state == JOB_STOPPED || g_jobs[i].state == JOB_RUNNING) {
                if (!best || g_jobs[i].id > best->id) {
                    best = &g_jobs[i];
                }
            }
        }
        return best;
    }
    for (int i = 0; i < MAX_JOBS; i++) {
        if ((g_jobs[i].state == JOB_STOPPED || g_jobs[i].state == JOB_RUNNING) && g_jobs[i].id == id) {
            return &g_jobs[i];
        }
    }
    return NULL;
}

bool mpsh_jobs_has_active(void) {
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].state == JOB_RUNNING || g_jobs[i].state == JOB_STOPPED) {
            return true;
        }
    }
    return false;
}

static void job_remove(mpsh_job_t *j) {
    free(j->cmd);
    j->cmd = NULL;
    j->state = JOB_UNUSED;
    /* Reset next_job_id if table empty */
    bool any = false;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].state != JOB_UNUSED) {
            any = true;
            break;
        }
    }
    if (!any) {
        g_next_job_id = 1;
    }
}

/* Reap exited background children from OS process table without emitting output */
void mpsh_jobs_reap_async(void) {
#ifdef _WIN32
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].state != JOB_RUNNING) {
            continue;
        }
        if (g_jobs[i].last_pid > 0) {
            HANDLE hProc = (HANDLE)(intptr_t)g_jobs[i].last_pid;
            if (WaitForSingleObject(hProc, 0) == WAIT_OBJECT_0) {
                DWORD code = 0;
                GetExitCodeProcess(hProc, &code);
                CloseHandle(hProc);
                g_jobs[i].last_pid = 0;
                g_jobs[i].exit_code = (int)code;
                g_jobs[i].state = JOB_DONE;
            }
        } else {
            g_jobs[i].state = JOB_DONE;
        }
    }
#else
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].state != JOB_RUNNING && g_jobs[i].state != JOB_STOPPED) {
            continue;
        }
        int status = 0;
        pid_t w = waitpid(-g_jobs[i].pgid, &status, WNOHANG | WUNTRACED);
        if (w > 0) {
            if (WIFSTOPPED(status)) {
                g_jobs[i].state = JOB_STOPPED;
            } else if (WIFEXITED(status) || WIFSIGNALED(status)) {
                while (waitpid(-g_jobs[i].pgid, &status, WNOHANG) > 0) {
                }
                if (kill(-g_jobs[i].pgid, 0) < 0 && errno == ESRCH) {
                    g_jobs[i].state = JOB_DONE;
                    g_jobs[i].exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : (128 + WTERMSIG(status));
                }
            }
        } else if (w < 0 && errno == ECHILD) {
            g_jobs[i].state = JOB_DONE;
        }
    }
#endif
}

void mpsh_jobs_reap_background(bool notify) {
    mpsh_jobs_reap_async();
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].state == JOB_DONE) {
            if (notify) {
                fprintf(stderr, "[%d]+  Done                    %s\n", g_jobs[i].id, g_jobs[i].cmd);
            }
            job_remove(&g_jobs[i]);
        }
    }
}

/* ==========================================================================
 * Shell-aware Word Splitter (for @$(cmd) and string aliases)
 * ========================================================================== */

void mpsh_shell_split(const char *s, size_t len, char ***out_tokens, size_t *out_count) {
    char **toks = NULL;
    size_t n = 0, cap = 0;
    size_t i = 0;
    mpsh_buf_t cur;
    mpsh_buf_init(&cur);

    while (i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) {
            i++;
        }
        /* Handle \r\n as whitespace separator, while lone \r inside token stays (per xonsh Lexer.split doc!) */
        if (i + 1 < len && s[i] == '\r' && s[i + 1] == '\n') {
            i += 2;
            continue;
        }
        if (i >= len) {
            break;
        }
        mpsh_buf_clear(&cur);
        bool has_tok = false;
        while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != '\n') {
            if (s[i] == '\r' && i + 1 < len && s[i + 1] == '\n') {
                break;
            }
            has_tok = true;
            if (s[i] == '\'' || s[i] == '"') {
                char q = s[i++];
                while (i < len && s[i] != q) {
                    if (q == '"' && s[i] == '\\' && i + 1 < len &&
                        (s[i + 1] == '"' || s[i + 1] == '\\')) {
                        i++;
                    }
                    mpsh_buf_push(&cur, s[i++]);
                }
                if (i < len && s[i] == q) {
                    i++;
                }
            } else {
                mpsh_buf_push(&cur, s[i++]);
            }
        }
        if (has_tok) {
            if (n + 1 > cap) {
                cap = cap ? cap * 2 : 8;
                toks = realloc(toks, cap * sizeof(char *));
            }
            toks[n++] = strdup(cur.data ? cur.data : "");
        }
    }
    mpsh_buf_free(&cur);
    *out_tokens = toks;
    *out_count = n;
}

/* ==========================================================================
 * Shell Builtins (cd, pushd, popd, dirs, jobs, fg, bg, export, unset, exit, showcmd, which)
 * ========================================================================== */

static void fd_printf(int fd, const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t wn = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
        ssize_t r = write(fd, buf, wn);
        (void)r;
    }
}

void mpsh_set_zoxide_enabled(bool enabled) {
    g_zoxide_enabled = enabled;
}

#ifdef _WIN32
static void jobs_win32_quote_arg(mpsh_buf_t *cmd, const char *arg) {
    bool need_quotes = (arg[0] == '\0');
    for (const char *p = arg; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\v' || *p == '"') {
            need_quotes = true;
            break;
        }
    }
    if (!need_quotes) {
        mpsh_buf_puts(cmd, arg);
        return;
    }
    mpsh_buf_push(cmd, '"');
    for (const char *p = arg; ; p++) {
        size_t n_bs = 0;
        while (*p == '\\') {
            n_bs++;
            p++;
        }
        if (*p == '\0') {
            for (size_t k = 0; k < n_bs * 2; k++) mpsh_buf_push(cmd, '\\');
            break;
        } else if (*p == '"') {
            for (size_t k = 0; k < n_bs * 2 + 1; k++) mpsh_buf_push(cmd, '\\');
            mpsh_buf_push(cmd, '"');
        } else {
            for (size_t k = 0; k < n_bs; k++) mpsh_buf_push(cmd, '\\');
            mpsh_buf_push(cmd, *p);
        }
    }
    mpsh_buf_push(cmd, '"');
}

static char *jobs_win32_env_block(char **envp) {
    mpsh_buf_t b;
    mpsh_buf_init(&b);
    if (envp) {
        for (size_t i = 0; envp[i]; i++) {
            mpsh_buf_append(&b, envp[i], strlen(envp[i]) + 1);
        }
    }
    mpsh_buf_push(&b, '\0');
    return b.data;
}
#endif

void mpsh_notify_chdir(const char *new_pwd) {
    if (!g_zoxide_enabled || !new_pwd || !new_pwd[0]) {
        return;
    }
    char zoxide_bin[PATH_MAX];
    if (!mpsh_resolve_executable("zoxide", zoxide_bin, sizeof(zoxide_bin))) {
        return;
    }
    char **child_envp = mpsh_env_build_envp(NULL, 0);
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE hNull = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    mpsh_buf_t cmdline;
    mpsh_buf_init(&cmdline);
    jobs_win32_quote_arg(&cmdline, zoxide_bin);
    mpsh_buf_puts(&cmdline, " add -- ");
    jobs_win32_quote_arg(&cmdline, new_pwd);
    char *env_block = jobs_win32_env_block(child_envp);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    if (hNull != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hNull;
        si.hStdOutput = hNull;
        si.hStdError = hNull;
    }
    if (CreateProcessA(zoxide_bin, cmdline.data, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                       env_block, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (hNull != INVALID_HANDLE_VALUE) CloseHandle(hNull);
    free(env_block);
    mpsh_buf_free(&cmdline);
    mpsh_env_free_envp(child_envp);
#else
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        char *zargv[5] = { zoxide_bin, "add", "--", (char *)new_pwd, NULL };
        execve(zoxide_bin, zargv, child_envp);
        _exit(0);
    }
    mpsh_env_free_envp(child_envp);
    if (pid > 0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
#endif
}

/* Expand $VAR / ${VAR} and ~ in a string (used e.g. for $CDPATH entries and shell words) */
static void expand_vars_and_tilde(const char *src, mpsh_buf_t *out) {
    mpsh_buf_t tmp;
    mpsh_buf_init(&tmp);
    mpsh_expand_tilde(src, &tmp);
    const char *s = tmp.data ? tmp.data : "";
    for (size_t i = 0; s[i];) {
        if (s[i] == '$' && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            size_t start = i + 1;
            size_t end = start;
            while (isalnum((unsigned char)s[end]) || s[end] == '_') {
                end++;
            }
            mpsh_env_lookup_cstr(s + start, end - start, out);
            i = end;
        } else if (s[i] == '$' && s[i + 1] == '{') {
            const char *close = strchr(s + i + 2, '}');
            if (close) {
                mpsh_env_lookup_cstr(s + i + 2, (size_t)(close - (s + i + 2)), out);
                i = (size_t)(close - s) + 1;
            } else {
                mpsh_buf_push(out, s[i++]);
            }
        } else {
            mpsh_buf_push(out, s[i++]);
        }
    }
    mpsh_buf_free(&tmp);
}

static int do_cd_target(const char *raw_target, bool push_old, bool print_new, int out_fd, int err_fd) {
    char old_cwd[PATH_MAX];
    if (!getcwd(old_cwd, sizeof(old_cwd))) {
        old_cwd[0] = '\0';
    }

    char scratch[PATH_MAX];
    mpsh_buf_t target_buf;
    mpsh_buf_init(&target_buf);
    bool print_after = print_new;

    if (!raw_target || raw_target[0] == '\0') {
        const char *home = mpsh_env_get_cstr("HOME", scratch, sizeof(scratch));
        if (!home) {
            home = mpsh_os_home();
        }
        if (!home) {
            fd_printf(err_fd, "cd: HOME not set\n");
            mpsh_buf_free(&target_buf);
            return 1;
        }
        mpsh_buf_puts(&target_buf, home);
    } else if (strcmp(raw_target, "-") == 0) {
        const char *oldpwd = mpsh_env_get_cstr("OLDPWD", scratch, sizeof(scratch));
        if (!oldpwd) {
            fd_printf(err_fd, "cd: OLDPWD not set\n");
            mpsh_buf_free(&target_buf);
            return 1;
        }
        mpsh_buf_puts(&target_buf, oldpwd);
        print_after = true;
    } else {
        mpsh_expand_tilde(raw_target, &target_buf);
    }

    const char *t = target_buf.data ? target_buf.data : "";
    bool ok = (chdir(t) == 0);

    /* Try $CDPATH if relative and doesn't start with ./ or ../ */
    bool is_abs = (t[0] == '/')
#ifdef _WIN32
                  || (t[0] == '\\') || (isalpha((unsigned char)t[0]) && t[1] == ':')
#endif
                  ;
    if (!ok && !is_abs && strncmp(t, "./", 2) != 0 && strncmp(t, "../", 3) != 0 &&
        strcmp(t, ".") != 0 && strcmp(t, "..") != 0) {
        mpsh_buf_t cdpath_val;
        mpsh_buf_init(&cdpath_val);
        if (mpsh_env_lookup_cstr("CDPATH", 6, &cdpath_val) && cdpath_val.len > 0) {
            const char *p = cdpath_val.data;
            while (*p) {
                const char *sep = strchr(p, MPSH_PATH_SEP);
                size_t elen = sep ? (size_t)(sep - p) : strlen(p);
                char *entry = strndup(p, elen);
                mpsh_buf_t exp_entry;
                mpsh_buf_init(&exp_entry);
                expand_vars_and_tilde(entry, &exp_entry);
                free(entry);

                char cand[PATH_MAX];
                snprintf(cand, sizeof(cand), "%s/%s",
                         (exp_entry.data && exp_entry.len > 0) ? exp_entry.data : ".", t);
                mpsh_buf_free(&exp_entry);
                if (chdir(cand) == 0) {
                    ok = true;
                    break;
                }
                if (!sep) {
                    break;
                }
                p = sep + 1;
            }
        }
        mpsh_buf_free(&cdpath_val);
    }

    if (!ok) {
        fd_printf(err_fd, "cd: %s: %s\n", t, strerror(errno));
        mpsh_buf_free(&target_buf);
        return 1;
    }
    mpsh_buf_free(&target_buf);

    if (old_cwd[0]) {
        mpsh_env_set_cstr("OLDPWD", old_cwd);
        if (push_old || mpsh_env_get_bool(MP_QSTR_AUTO_PUSHD, false)) {
            dirstack_push(old_cwd);
        }
    }
    char new_cwd[PATH_MAX];
    if (getcwd(new_cwd, sizeof(new_cwd))) {
        mpsh_env_set_cstr("PWD", new_cwd);
        mpsh_notify_chdir(new_cwd);
        if (print_after) {
            fd_printf(out_fd, "%s\n", new_cwd);
        }
    }
    return 0;
}

#ifndef _WIN32
static int wait_foreground_job(pid_t pgid, pid_t last_pid, const char *cmd_label, mpsh_job_t *existing_job) {
    int status = 0;
    int rc = 0;
    bool stopped = false;

    if (g_interactive_tty) {
        tcsetpgrp(g_tty_fd, pgid);
    }

    for (;;) {
        pid_t w = waitpid(-pgid, &status, WUNTRACED);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            /* ECHILD: all children in pgid finished */
            break;
        }
        if (w == last_pid) {
            if (WIFEXITED(status)) {
                rc = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                rc = 128 + WTERMSIG(status);
                if (WTERMSIG(status) == SIGINT) {
                    ssize_t r = write(STDERR_FILENO, "\n", 1);
                    (void)r;
                }
            }
        }
        if (WIFSTOPPED(status)) {
            stopped = true;
            rc = 128 + WSTOPSIG(status);
            mpsh_job_t *j = existing_job ? existing_job : job_add(pgid, last_pid, JOB_STOPPED, cmd_label);
            j->state = JOB_STOPPED;
            if (g_interactive_tty) {
                tcgetattr(g_tty_fd, &j->saved_tmodes);
                j->has_tmodes = true;
            }
            fprintf(stderr, "\n[%d]+  Stopped                 %s\n", j->id, j->cmd);
            break;
        }
    }

    if (g_interactive_tty) {
        tcsetpgrp(g_tty_fd, g_shell_pgid);
        tcsetattr(g_tty_fd, TCSADRAIN, &g_shell_tmodes);
    }

    if (!stopped && existing_job) {
        job_remove(existing_job);
    }
    return rc;
}
#endif

int mpsh_builtin_run(char **argv, size_t argc, int in_fd, int out_fd, int err_fd, bool in_child) {
    (void)in_fd;
    if (argc == 0 || !argv[0]) {
        return 0;
    }
    const char *cmd = argv[0];

    if (strcmp(cmd, "cd") == 0) {
        if (argc > 2) {
            fd_printf(err_fd, "cd: too many arguments\n");
            return 1;
        }
        return do_cd_target(argc == 2 ? argv[1] : NULL, false, false, out_fd, err_fd);
    }

    if (strcmp(cmd, "pushd") == 0) {
        if (argc == 1) {
            if (g_dirstack_len == 0) {
                fd_printf(err_fd, "pushd: no other directory\n");
                return 1;
            }
            char *top = dirstack_pop();
            int rc = do_cd_target(top, true, false, out_fd, err_fd);
            free(top);
            return rc;
        }
        return do_cd_target(argv[1], true, false, out_fd, err_fd);
    }

    if (strcmp(cmd, "popd") == 0) {
        char *top = dirstack_pop();
        if (!top) {
            fd_printf(err_fd, "popd: directory stack empty\n");
            return 1;
        }
        char old_cwd[PATH_MAX];
        if (getcwd(old_cwd, sizeof(old_cwd))) {
            /* Do not re-push during popd even if AUTO_PUSHD is set */
        }
        if (chdir(top) != 0) {
            fd_printf(err_fd, "popd: %s: %s\n", top, strerror(errno));
            free(top);
            return 1;
        }
        if (old_cwd[0]) {
            mpsh_env_set_cstr("OLDPWD", old_cwd);
        }
        char new_cwd[PATH_MAX];
        if (getcwd(new_cwd, sizeof(new_cwd))) {
            mpsh_env_set_cstr("PWD", new_cwd);
            mpsh_notify_chdir(new_cwd);
            fd_printf(out_fd, "%s\n", new_cwd);
        }
        free(top);
        return 0;
    }

    if (strcmp(cmd, "dirs") == 0) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd))) {
            fd_printf(out_fd, "%s", cwd);
        }
        for (size_t i = 0; i < g_dirstack_len; i++) {
            fd_printf(out_fd, " %s", g_dirstack[i]);
        }
        fd_printf(out_fd, "\n");
        return 0;
    }

    if (strcmp(cmd, "jobs") == 0) {
        mpsh_jobs_reap_background(false);
        for (int i = 0; i < MAX_JOBS; i++) {
            if (g_jobs[i].state == JOB_RUNNING || g_jobs[i].state == JOB_STOPPED) {
                const char *st = (g_jobs[i].state == JOB_RUNNING) ? "Running" : "Stopped";
                fd_printf(out_fd, "[%d]  %-12s %s\n", g_jobs[i].id, st, g_jobs[i].cmd);
            }
        }
        return 0;
    }

    if (strcmp(cmd, "fg") == 0) {
        int id = 0;
        if (argc > 1) {
            const char *s = (argv[1][0] == '%') ? argv[1] + 1 : argv[1];
            id = atoi(s);
        }
        mpsh_job_t *j = job_find_by_id(id);
        if (!j) {
            fd_printf(err_fd, "fg: no such job\n");
            return 1;
        }
        fd_printf(out_fd, "%s\n", j->cmd);
#ifdef _WIN32
        int rc = 0;
        if (j->last_pid > 0) {
            HANDLE hProc = (HANDLE)(intptr_t)j->last_pid;
            WaitForSingleObject(hProc, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(hProc, &code);
            CloseHandle(hProc);
            rc = (int)code;
        }
        job_remove(j);
        return rc;
#else
        if (g_interactive_tty && j->has_tmodes) {
            tcsetattr(g_tty_fd, TCSADRAIN, &j->saved_tmodes);
        }
        j->state = JOB_RUNNING;
        if (kill(-j->pgid, SIGCONT) < 0) {
            fd_printf(err_fd, "fg: SIGCONT: %s\n", strerror(errno));
            return 1;
        }
        return wait_foreground_job(j->pgid, j->last_pid, j->cmd, j);
#endif
    }

    if (strcmp(cmd, "bg") == 0) {
        int id = 0;
        if (argc > 1) {
            const char *s = (argv[1][0] == '%') ? argv[1] + 1 : argv[1];
            id = atoi(s);
        }
        mpsh_job_t *j = job_find_by_id(id);
        if (!j) {
            fd_printf(err_fd, "bg: no such job\n");
            return 1;
        }
        j->state = JOB_RUNNING;
#ifndef _WIN32
        if (kill(-j->pgid, SIGCONT) < 0) {
            fd_printf(err_fd, "bg: SIGCONT: %s\n", strerror(errno));
            return 1;
        }
#endif
        fd_printf(out_fd, "[%d]+ %s &\n", j->id, j->cmd);
        return 0;
    }

    if (strcmp(cmd, "kill") == 0) {
        if (argc < 2) {
            fd_printf(err_fd, "kill: usage: kill [-s sigspec | -signum | -sigspec] pid | %%jobspec ...\n");
            return 2;
        }
#ifndef _WIN32
        int sig = SIGTERM;
        size_t idx = 1;
        if (idx < argc && argv[idx][0] == '-' && argv[idx][1] != '\0') {
            const char *s = argv[idx] + 1;
            if (strcmp(s, "l") == 0) {
                fd_printf(out_fd, "HUP INT QUIT KILL TERM STOP TSTP CONT USR1 USR2\n");
                return 0;
            }
            if (strcmp(s, "s") == 0) {
                if (idx + 1 >= argc) {
                    fd_printf(err_fd, "kill: -s: option requires an argument\n");
                    return 2;
                }
                s = argv[++idx];
                idx++;
            } else if (strcmp(s, "-") == 0) {
                idx++;
                s = NULL;
            } else if (isdigit((unsigned char)s[0]) || isalpha((unsigned char)s[0])) {
                idx++;
            } else {
                s = NULL;
            }
            if (s != NULL) {
                if (strncasecmp(s, "SIG", 3) == 0) {
                    s += 3;
                }
                char *endp = NULL;
                long num = strtol(s, &endp, 10);
                if (endp && *endp == '\0' && num >= 0 && num < 65) {
                    sig = (int)num;
                } else if (strcasecmp(s, "TERM") == 0) sig = SIGTERM;
                else if (strcasecmp(s, "KILL") == 0) sig = SIGKILL;
                else if (strcasecmp(s, "INT") == 0)  sig = SIGINT;
                else if (strcasecmp(s, "HUP") == 0)  sig = SIGHUP;
                else if (strcasecmp(s, "QUIT") == 0) sig = SIGQUIT;
                else if (strcasecmp(s, "STOP") == 0) sig = SIGSTOP;
                else if (strcasecmp(s, "TSTP") == 0) sig = SIGTSTP;
                else if (strcasecmp(s, "CONT") == 0) sig = SIGCONT;
                else if (strcasecmp(s, "PIPE") == 0) sig = SIGPIPE;
                else if (strcasecmp(s, "ALRM") == 0) sig = SIGALRM;
#ifdef SIGUSR1
                else if (strcasecmp(s, "USR1") == 0) sig = SIGUSR1;
#endif
#ifdef SIGUSR2
                else if (strcasecmp(s, "USR2") == 0) sig = SIGUSR2;
#endif
                else {
                    fd_printf(err_fd, "kill: %s: invalid signal specification\n", s);
                    return 2;
                }
            }
        }
        if (idx >= argc) {
            fd_printf(err_fd, "kill: usage: kill [-s sigspec | -signum | -sigspec] pid | %%jobspec ...\n");
            return 2;
        }
        mpsh_jobs_reap_async();
        int rc = 0;
        for (; idx < argc; idx++) {
            const char *t = argv[idx];
            if (t[0] == '%') {
                int jid = 0;
                if (t[1] != '\0' && t[1] != '+' && t[1] != '%') {
                    char *endp = NULL;
                    long v = strtol(t + 1, &endp, 10);
                    if (!endp || *endp != '\0' || v <= 0) {
                        fd_printf(err_fd, "kill: %s: no such job\n", t);
                        rc = 1;
                        continue;
                    }
                    jid = (int)v;
                }
                mpsh_job_t *j = job_find_by_id(jid);
                if (!j) {
                    fd_printf(err_fd, "kill: %s: no such job\n", t);
                    rc = 1;
                    continue;
                }
                bool was_stopped = (j->state == JOB_STOPPED);
                if (kill(-j->pgid, sig) < 0) {
                    fd_printf(err_fd, "kill: %s: %s\n", t, strerror(errno));
                    rc = 1;
                } else if (was_stopped && (sig == SIGTERM || sig == SIGHUP || sig == SIGINT)) {
                    kill(-j->pgid, SIGCONT);
                }
            } else {
                char *endp = NULL;
                long pid_val = strtol(t, &endp, 10);
                if (!endp || *endp != '\0') {
                    fd_printf(err_fd, "kill: %s: arguments must be process or job IDs\n", t);
                    rc = 1;
                    continue;
                }
                if (kill((pid_t)pid_val, sig) < 0) {
                    fd_printf(err_fd, "kill: (%ld) - %s\n", pid_val, strerror(errno));
                    rc = 1;
                }
            }
        }
        return rc;
#else
        int rc = 0;
        for (size_t idx = 1; idx < argc; idx++) {
            const char *t = argv[idx];
            if (t[0] == '-' && t[1] != '\0') {
                continue;
            }
            if (t[0] == '%') {
                int jid = (t[1] && t[1] != '+' && t[1] != '%') ? atoi(t + 1) : 0;
                mpsh_job_t *j = job_find_by_id(jid);
                if (!j || j->last_pid <= 0) {
                    fd_printf(err_fd, "kill: %s: no such job\n", t);
                    rc = 1;
                } else if (!TerminateProcess((HANDLE)(intptr_t)j->last_pid, 1)) {
                    fd_printf(err_fd, "kill: %s: failed to terminate\n", t);
                    rc = 1;
                }
            }
        }
        return rc;
#endif
    }

    if (strcmp(cmd, "export") == 0) {
        for (size_t i = 1; i < argc; i++) {
            const char *eq = strchr(argv[i], '=');
            if (eq) {
                char *k = strndup(argv[i], (size_t)(eq - argv[i]));
                mpsh_env_set_cstr(k, eq + 1);
                mpsh_setenv(k, eq + 1);
                free(k);
            } else {
                char val[PATH_MAX];
                const char *v = mpsh_env_get_cstr(argv[i], val, sizeof(val));
                if (v) {
                    mpsh_setenv(argv[i], v);
                }
            }
        }
        return 0;
    }

    if (strcmp(cmd, "unset") == 0) {
        for (size_t i = 1; i < argc; i++) {
            mpsh_env_unset_cstr(argv[i]);
            mpsh_unsetenv(argv[i]);
        }
        return 0;
    }

    if (strcmp(cmd, "showcmd") == 0) {
        fd_printf(out_fd, "[");
        for (size_t i = 1; i < argc; i++) {
            if (i > 1) {
                fd_printf(out_fd, ", ");
            }
            fd_printf(out_fd, "'%s'", argv[i]);
        }
        fd_printf(out_fd, "]\n");
        return 0;
    }

    if (strcmp(cmd, "which") == 0) {
        int rc = 0;
        for (size_t i = 1; i < argc; i++) {
            char resolved[PATH_MAX];
            if (mpsh_is_alias(argv[i], strlen(argv[i]))) {
                fd_printf(out_fd, "%s: aliased\n", argv[i]);
            } else if (mpsh_is_shell_builtin(argv[i], strlen(argv[i]))) {
                fd_printf(out_fd, "%s: shell built-in command\n", argv[i]);
            } else if (mpsh_resolve_executable(argv[i], resolved, sizeof(resolved))) {
                fd_printf(out_fd, "%s\n", resolved);
            } else {
                fd_printf(err_fd, "%s not found\n", argv[i]);
                rc = 1;
            }
        }
        return rc;
    }

    if (strcmp(cmd, "history") == 0) {
        #if MICROPY_USE_READLINE == 1 && MICROPY_USE_READLINE_HISTORY
        int num = 1;
        for (int i = MP_ARRAY_SIZE(MP_STATE_PORT(readline_hist)) - 1; i >= 0; i--) {
            const char *h = MP_STATE_PORT(readline_hist)[i];
            if (h != NULL) {
                fd_printf(out_fd, "%5d  %s\n", num++, h);
            }
        }
        #endif
        return 0;
    }

    if (strcmp(cmd, "source-bash") == 0 || strcmp(cmd, "source_bash") == 0) {
        return mpsh_source_bash_cmd(argv, argc, out_fd, err_fd);
    }

    if (strcmp(cmd, "source") == 0) {
        /* `source ~/.bashrc` (used by aliases like `s` / `src`): force reload if bash script */
        char **sb_argv = calloc(argc + 2, sizeof(char *));
        sb_argv[0] = "source-bash";
        sb_argv[1] = "--reload";
        for (size_t i = 1; i < argc; i++) {
            sb_argv[i + 1] = argv[i];
        }
        int rc = mpsh_source_bash_cmd(sb_argv, argc + 1, out_fd, err_fd);
        free(sb_argv);
        return rc;
    }

    if (strcmp(cmd, "exit") == 0) {
        int code = (argc > 1) ? atoi(argv[1]) : 0;
        if (in_child) {
            _exit(code & 0xff);
        }
        /* Raise SystemExit so MicroPython / REPL unwinds cleanly */
        nlr_raise(mp_obj_new_exception_arg1(&mp_type_SystemExit, MP_OBJ_NEW_SMALL_INT(code)));
    }

    return 127;
}

/* ==========================================================================
 * Pipeline & Stage Memory Management + Alias Resolution
 * ========================================================================== */

static void stage_init(mpsh_stage_t *st) {
    memset(st, 0, sizeof(*st));
    st->callable_alias = MP_OBJ_NULL;
}

static void stage_push_arg(mpsh_stage_t *st, const char *arg) {
    if (st->argc + 2 > st->argv_cap) {
        st->argv_cap = st->argv_cap ? st->argv_cap * 2 : 8;
        st->argv = realloc(st->argv, st->argv_cap * sizeof(char *));
    }
    st->argv[st->argc++] = strdup(arg ? arg : "");
    st->argv[st->argc] = NULL;
}

static void stage_push_redir(mpsh_stage_t *st, mpsh_redir_kind_t kind, const char *target) {
    if (st->n_redirs + 1 > st->redir_cap) {
        st->redir_cap = st->redir_cap ? st->redir_cap * 2 : 4;
        st->redirs = realloc(st->redirs, st->redir_cap * sizeof(mpsh_redir_t));
    }
    st->redirs[st->n_redirs].kind = kind;
    st->redirs[st->n_redirs].target = target ? strdup(target) : NULL;
    st->n_redirs++;
}

static void stage_push_env(mpsh_stage_t *st, const char *key, const char *val) {
    if (st->n_env + 1 > st->env_cap) {
        st->env_cap = st->env_cap ? st->env_cap * 2 : 4;
        st->env_overrides = realloc(st->env_overrides, st->env_cap * sizeof(mpsh_env_kv_t));
    }
    st->env_overrides[st->n_env].key = strdup(key);
    st->env_overrides[st->n_env].val = val ? strdup(val) : NULL;
    st->n_env++;
}

static void stage_free(mpsh_stage_t *st) {
    for (size_t i = 0; i < st->argc; i++) {
        free(st->argv[i]);
    }
    free(st->argv);
    for (size_t i = 0; i < st->n_redirs; i++) {
        free(st->redirs[i].target);
    }
    free(st->redirs);
    for (size_t i = 0; i < st->n_env; i++) {
        free(st->env_overrides[i].key);
        free(st->env_overrides[i].val);
    }
    free(st->env_overrides);
    free(st->subshell_code);
    memset(st, 0, sizeof(*st));
}

static mpsh_stage_t *pipeline_add_stage(mpsh_pipeline_t *pl) {
    if (pl->n_stages + 1 > pl->stage_cap) {
        pl->stage_cap = pl->stage_cap ? pl->stage_cap * 2 : 4;
        pl->stages = realloc(pl->stages, pl->stage_cap * sizeof(mpsh_stage_t));
    }
    mpsh_stage_t *st = &pl->stages[pl->n_stages++];
    stage_init(st);
    return st;
}

static mpsh_pipeline_t *chain_add_pipeline(mpsh_chain_t *ch) {
    if (ch->n_pipes + 1 > ch->pipe_cap) {
        ch->pipe_cap = ch->pipe_cap ? ch->pipe_cap * 2 : 4;
        ch->pipes = realloc(ch->pipes, ch->pipe_cap * sizeof(mpsh_pipeline_t));
    }
    mpsh_pipeline_t *pl = &ch->pipes[ch->n_pipes++];
    memset(pl, 0, sizeof(*pl));
    return pl;
}

static void chain_free(mpsh_chain_t *ch) {
    for (size_t i = 0; i < ch->n_pipes; i++) {
        for (size_t j = 0; j < ch->pipes[i].n_stages; j++) {
            stage_free(&ch->pipes[i].stages[j]);
        }
        free(ch->pipes[i].stages);
    }
    free(ch->pipes);
    memset(ch, 0, sizeof(*ch));
}

/* Recursive alias resolution (supports str, list/tuple, and callable aliases with cycle detection) */
static void stage_resolve_aliases(mpsh_stage_t *st) {
    if (st->callable_alias != MP_OBJ_NULL || st->subshell_code != NULL || st->argc == 0) {
        return;
    }
    mp_obj_t aliases_obj = mpsh_get_aliases_obj();
    /* Access dict inside Aliases (subscr with sentinel or lookup) */
    char *visited[16];
    size_t n_visited = 0;

    while (st->argc > 0 && st->callable_alias == MP_OBJ_NULL && n_visited < 16) {
        const char *cmd = st->argv[0];
        bool seen = false;
        for (size_t i = 0; i < n_visited; i++) {
            if (strcmp(visited[i], cmd) == 0) {
                seen = true;
                break;
            }
        }
        if (seen) {
            break;
        }
        if (!mpsh_is_alias(cmd, strlen(cmd))) {
            break;
        }
        visited[n_visited++] = strdup(cmd);
        mp_obj_t val = mp_obj_subscr(aliases_obj, mp_obj_new_str_from_cstr(cmd), MP_OBJ_SENTINEL);

        if (mp_obj_is_callable(val)) {
            st->callable_alias = val;
            /* Strip argv[0] so remaining argv[0..argc-1] are the alias arguments */
            free(st->argv[0]);
            memmove(st->argv, st->argv + 1, st->argc * sizeof(char *));
            st->argc--;
            break;
        } else if (mp_obj_is_str(val)) {
            size_t slen = 0;
            const char *s = mp_obj_str_get_data(val, &slen);
            char **toks = NULL;
            size_t n_toks = 0;
            mpsh_shell_split(s, slen, &toks, &n_toks);
            if (n_toks == 0) {
                free(toks);
                break;
            }
            size_t new_argc = n_toks + st->argc - 1;
            char **new_argv = calloc(new_argc + 1, sizeof(char *));
            for (size_t i = 0; i < n_toks; i++) {
                new_argv[i] = toks[i];
            }
            free(toks);
            free(st->argv[0]);
            for (size_t i = 1; i < st->argc; i++) {
                new_argv[n_toks + i - 1] = st->argv[i];
            }
            free(st->argv);
            st->argv = new_argv;
            st->argc = new_argc;
            st->argv_cap = new_argc + 1;
        } else if (mp_obj_is_type(val, &mp_type_list) || mp_obj_is_type(val, &mp_type_tuple)) {
            size_t alen = 0;
            mp_obj_t *aitems = NULL;
            mp_obj_get_array(val, &alen, &aitems);
            if (alen == 0) {
                break;
            }
            size_t start_idx = 0;
            if (mp_obj_is_callable(aitems[0])) {
                st->callable_alias = aitems[0];
                start_idx = 1;
            }
            size_t prefix_n = alen - start_idx;
            size_t new_argc = prefix_n + st->argc - 1;
            char **new_argv = calloc(new_argc + 1, sizeof(char *));
            for (size_t i = 0; i < prefix_n; i++) {
                vstr_t vs;
                mp_print_t pr;
                vstr_init_print(&vs, 16, &pr);
                mp_obj_print_helper(&pr, aitems[start_idx + i], PRINT_STR);
                new_argv[i] = strndup(vs.buf ? vs.buf : "", vs.len);
                vstr_clear(&vs);
            }
            free(st->argv[0]);
            for (size_t i = 1; i < st->argc; i++) {
                new_argv[prefix_n + i - 1] = st->argv[i];
            }
            free(st->argv);
            st->argv = new_argv;
            st->argc = new_argc;
            st->argv_cap = new_argc + 1;
            if (st->callable_alias != MP_OBJ_NULL) {
                break;
            }
        } else {
            break;
        }
    }

    for (size_t i = 0; i < n_visited; i++) {
        free(visited[i]);
    }
}

/* Execute a Python callable alias (`def fn(args, stdin=None): ...` or `def fn(args):` or `def fn():`) */
static int run_callable_alias(mpsh_stage_t *st, int in_fd, int out_fd, int err_fd, bool read_stdin_pipe) {
    mp_obj_t args_list = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < st->argc; i++) {
        mp_obj_list_append(args_list, mp_obj_new_str_from_cstr(st->argv[i]));
    }

    mp_obj_t stdin_obj = mp_const_none;
    if (read_stdin_pipe && in_fd >= 0) {
        mpsh_buf_t in_buf;
        mpsh_buf_init(&in_buf);
        char tmp[4096];
        ssize_t n;
        while ((n = read(in_fd, tmp, sizeof(tmp))) > 0) {
            mpsh_buf_append(&in_buf, tmp, (size_t)n);
        }
        stdin_obj = mp_obj_new_str(in_buf.data ? in_buf.data : "", in_buf.len);
        mpsh_buf_free(&in_buf);
    }

    /* Determine arity cleanly using bytecode prelude if Python function */
    size_t call_arity = 2;
    if (mp_obj_is_type(st->callable_alias, &mp_type_fun_bc)) {
        const mp_obj_fun_bc_t *fun_bc = MP_OBJ_TO_PTR(st->callable_alias);
        const byte *ip = fun_bc->bytecode;
        MP_BC_PRELUDE_SIG_DECODE(ip);
        if (scope_flags & MP_SCOPE_FLAG_VARARGS) {
            call_arity = 2;
        } else if (n_pos_args == 0) {
            call_arity = 0;
        } else if (n_pos_args == 1) {
            call_arity = 1;
        } else {
            call_arity = 2;
        }
    }

    /* Temporarily apply inline env overrides during callable alias execution */
    mp_obj_t swap_ctx = MP_OBJ_NULL;
    if (st->n_env > 0) {
        mp_obj_t env_obj = mpsh_get_env_obj();
        mp_obj_t d = mp_obj_new_dict(st->n_env);
        for (size_t i = 0; i < st->n_env; i++) {
            mp_obj_t v = st->env_overrides[i].val
                ? mp_obj_new_str_from_cstr(st->env_overrides[i].val)
                : mpsh_get_delete_var_sentinel();
            mp_obj_dict_store(d, mp_obj_new_str_from_cstr(st->env_overrides[i].key), v);
        }
        mp_obj_t m[3];
        mp_load_method(env_obj, MP_QSTR_swap, m);
        m[2] = d;
        swap_ctx = mp_call_method_n_kw(1, 0, m);
        mp_obj_t enter_m[2];
        mp_load_method(swap_ctx, MP_QSTR___enter__, enter_m);
        mp_call_method_n_kw(0, 0, enter_m);
    }

    /* Redirect STDOUT_FILENO / STDERR_FILENO if out_fd / err_fd differ so print() inside alias writes to pipe! */
    int saved_out = -1, saved_err = -1;
    if (out_fd != STDOUT_FILENO && out_fd >= 0) {
        fflush(stdout);
        saved_out = dup(STDOUT_FILENO);
        dup2(out_fd, STDOUT_FILENO);
    }
    if (err_fd != STDERR_FILENO && err_fd >= 0) {
        fflush(stderr);
        saved_err = dup(STDERR_FILENO);
        dup2(err_fd, STDERR_FILENO);
    }

    int rc = 0;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t call_args[2] = { args_list, stdin_obj };
        mp_obj_t ret = mp_call_function_n_kw(st->callable_alias, call_arity, 0, call_args);
        nlr_pop();

        /* Interpret return value per Xonsh callable alias conventions:
         * - None -> rc = 0
         * - int  -> rc = int
         * - str  -> write to stdout, rc = 0
         * - (out, err) or (out, err, rc) tuple -> write out/err and set rc
         */
        if (ret == mp_const_none) {
            rc = 0;
        } else if (mp_obj_is_int(ret)) {
            rc = (int)mp_obj_get_int(ret);
        } else if (mp_obj_is_str(ret)) {
            size_t slen = 0;
            const char *s = mp_obj_str_get_data(ret, &slen);
            if (slen > 0) {
                ssize_t w = write(STDOUT_FILENO, s, slen);
                (void)w;
            }
        } else if (mp_obj_is_type(ret, &mp_type_tuple) || mp_obj_is_type(ret, &mp_type_list)) {
            size_t tlen = 0;
            mp_obj_t *titems = NULL;
            mp_obj_get_array(ret, &tlen, &titems);
            if (tlen >= 1 && titems[0] != mp_const_none && mp_obj_is_str(titems[0])) {
                size_t slen = 0;
                const char *s = mp_obj_str_get_data(titems[0], &slen);
                ssize_t w = write(STDOUT_FILENO, s, slen);
                (void)w;
            }
            if (tlen >= 2 && titems[1] != mp_const_none && mp_obj_is_str(titems[1])) {
                size_t slen = 0;
                const char *s = mp_obj_str_get_data(titems[1], &slen);
                ssize_t w = write(STDERR_FILENO, s, slen);
                (void)w;
            }
            if (tlen >= 3 && mp_obj_is_int(titems[2])) {
                rc = (int)mp_obj_get_int(titems[2]);
            }
        }
    } else {
        mp_obj_print_exception(&mp_stderr_print, MP_OBJ_FROM_PTR(nlr.ret_val));
        rc = 1;
    }

    fflush(stdout);
    fflush(stderr);
    if (saved_out >= 0) {
        dup2(saved_out, STDOUT_FILENO);
        close(saved_out);
    }
    if (saved_err >= 0) {
        dup2(saved_err, STDERR_FILENO);
        close(saved_err);
    }
    if (swap_ctx != MP_OBJ_NULL) {
        mp_obj_t exit_m[5];
        mp_load_method(swap_ctx, MP_QSTR___exit__, exit_m);
        exit_m[2] = mp_const_none;
        exit_m[3] = mp_const_none;
        exit_m[4] = mp_const_none;
        mp_call_method_n_kw(3, 0, exit_m);
    }
    return rc;
}

/* ==========================================================================
 * Redirection Application & Pipeline Execution Engine
 * ========================================================================== */

static bool apply_redirs_to_fds(const mpsh_stage_t *st, int *in_fd, int *out_fd, int *err_fd,
                                int *opened_fds, size_t *n_opened) {
    for (size_t i = 0; i < st->n_redirs; i++) {
        const mpsh_redir_t *r = &st->redirs[i];
        int fd = -1;
        switch (r->kind) {
            case MPSH_REDIR_IN:
                fd = open(r->target, O_RDONLY);
                if (fd < 0) {
                    fd_printf(*err_fd, "mpsh: %s: %s\n", r->target, strerror(errno));
                    return false;
                }
                opened_fds[(*n_opened)++] = fd;
                *in_fd = fd;
                break;
            case MPSH_REDIR_OUT_TRUNC:
            case MPSH_REDIR_OUT_APPEND: {
                int flags = O_WRONLY | O_CREAT | (r->kind == MPSH_REDIR_OUT_APPEND ? O_APPEND : O_TRUNC);
                fd = open(r->target, flags, 0666);
                if (fd < 0) {
                    fd_printf(*err_fd, "mpsh: %s: %s\n", r->target, strerror(errno));
                    return false;
                }
                opened_fds[(*n_opened)++] = fd;
                *out_fd = fd;
                break;
            }
            case MPSH_REDIR_ERR_TRUNC:
            case MPSH_REDIR_ERR_APPEND: {
                int flags = O_WRONLY | O_CREAT | (r->kind == MPSH_REDIR_ERR_APPEND ? O_APPEND : O_TRUNC);
                fd = open(r->target, flags, 0666);
                if (fd < 0) {
                    fd_printf(*err_fd, "mpsh: %s: %s\n", r->target, strerror(errno));
                    return false;
                }
                opened_fds[(*n_opened)++] = fd;
                *err_fd = fd;
                break;
            }
            case MPSH_REDIR_ALL_TRUNC:
            case MPSH_REDIR_ALL_APPEND: {
                int flags = O_WRONLY | O_CREAT | (r->kind == MPSH_REDIR_ALL_APPEND ? O_APPEND : O_TRUNC);
                fd = open(r->target, flags, 0666);
                if (fd < 0) {
                    fd_printf(*err_fd, "mpsh: %s: %s\n", r->target, strerror(errno));
                    return false;
                }
                opened_fds[(*n_opened)++] = fd;
                *out_fd = fd;
                *err_fd = fd;
                break;
            }
            case MPSH_REDIR_ERR_TO_OUT:
                *err_fd = *out_fd;
                break;
            case MPSH_REDIR_OUT_TO_ERR:
                *out_fd = *err_fd;
                break;
        }
    }
    return true;
}

static void trace_pipeline_if_enabled(const mpsh_pipeline_t *pl) {
    if (!mpsh_env_get_bool(MP_QSTR_XONSH_SUBPROC_TRACE, false)) {
        return;
    }
    fprintf(stderr, "TRACE SUBPROC: (");
    for (size_t i = 0; i < pl->n_stages; i++) {
        if (i > 0) {
            fprintf(stderr, ", '|', ");
        }
        fprintf(stderr, "[");
        for (size_t j = 0; j < pl->stages[i].argc; j++) {
            if (j > 0) {
                fprintf(stderr, ", ");
            }
            fprintf(stderr, "'%s'", pl->stages[i].argv[j]);
        }
        fprintf(stderr, "]");
    }
    if (pl->n_stages == 1) {
        fprintf(stderr, ",");
    }
    fprintf(stderr, ")\n");
}

static void format_pipeline_label(const mpsh_pipeline_t *pl, mpsh_buf_t *out) {
    for (size_t i = 0; i < pl->n_stages; i++) {
        if (i > 0) {
            mpsh_buf_puts(out, " | ");
        }
        if (pl->stages[i].subshell_code) {
            mpsh_buf_printf(out, "(%s)", pl->stages[i].subshell_code);
        } else {
            for (size_t j = 0; j < pl->stages[i].argc; j++) {
                if (j > 0) {
                    mpsh_buf_push(out, ' ');
                }
                mpsh_buf_puts(out, pl->stages[i].argv[j]);
            }
        }
    }
}

static mp_obj_t build_pipeline_args_obj(const mpsh_pipeline_t *pl) {
    mp_obj_t list = mp_obj_new_list(0, NULL);
    if (pl->n_stages == 1) {
        for (size_t j = 0; j < pl->stages[0].argc; j++) {
            mp_obj_list_append(list, mp_obj_new_str_from_cstr(pl->stages[0].argv[j]));
        }
    } else {
        for (size_t i = 0; i < pl->n_stages; i++) {
            if (i > 0) {
                mp_obj_list_append(list, mp_obj_new_str_from_cstr("|"));
            }
            mp_obj_t sl = mp_obj_new_list(0, NULL);
            for (size_t j = 0; j < pl->stages[i].argc; j++) {
                mp_obj_list_append(sl, mp_obj_new_str_from_cstr(pl->stages[i].argv[j]));
            }
            mp_obj_list_append(list, sl);
        }
    }
    return list;
}

#ifdef _WIN32
static bool win32_has_cmd_script_ext(const char *path) {
    size_t len = strlen(path);
    if (len >= 4) {
        const char *ext = path + len - 4;
        if (_stricmp(ext, ".bat") == 0 || _stricmp(ext, ".cmd") == 0) {
            return true;
        }
    }
    return false;
}

static bool win32_apply_redirs_to_handles(const mpsh_stage_t *st,
                                          HANDLE *hIn, HANDLE *hOut, HANDLE *hErr,
                                          HANDLE *opened_handles, size_t *n_opened) {
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    for (size_t i = 0; i < st->n_redirs; i++) {
        const mpsh_redir_t *r = &st->redirs[i];
        HANDLE h = INVALID_HANDLE_VALUE;
        switch (r->kind) {
            case MPSH_REDIR_IN:
                h = CreateFileA(r->target, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                if (h == INVALID_HANDLE_VALUE) {
                    fprintf(stderr, "mpsh: %s: cannot open file\n", r->target);
                    return false;
                }
                opened_handles[(*n_opened)++] = h;
                *hIn = h;
                break;
            case MPSH_REDIR_OUT_TRUNC:
            case MPSH_REDIR_OUT_APPEND:
                h = CreateFileA(r->target,
                                r->kind == MPSH_REDIR_OUT_APPEND ? FILE_APPEND_DATA : GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa,
                                r->kind == MPSH_REDIR_OUT_APPEND ? OPEN_ALWAYS : CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL);
                if (h == INVALID_HANDLE_VALUE) {
                    fprintf(stderr, "mpsh: %s: cannot open file\n", r->target);
                    return false;
                }
                opened_handles[(*n_opened)++] = h;
                *hOut = h;
                break;
            case MPSH_REDIR_ERR_TRUNC:
            case MPSH_REDIR_ERR_APPEND:
                h = CreateFileA(r->target,
                                r->kind == MPSH_REDIR_ERR_APPEND ? FILE_APPEND_DATA : GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa,
                                r->kind == MPSH_REDIR_ERR_APPEND ? OPEN_ALWAYS : CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL);
                if (h == INVALID_HANDLE_VALUE) {
                    fprintf(stderr, "mpsh: %s: cannot open file\n", r->target);
                    return false;
                }
                opened_handles[(*n_opened)++] = h;
                *hErr = h;
                break;
            case MPSH_REDIR_ALL_TRUNC:
            case MPSH_REDIR_ALL_APPEND:
                h = CreateFileA(r->target,
                                r->kind == MPSH_REDIR_ALL_APPEND ? FILE_APPEND_DATA : GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa,
                                r->kind == MPSH_REDIR_ALL_APPEND ? OPEN_ALWAYS : CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, NULL);
                if (h == INVALID_HANDLE_VALUE) {
                    fprintf(stderr, "mpsh: %s: cannot open file\n", r->target);
                    return false;
                }
                opened_handles[(*n_opened)++] = h;
                *hOut = h;
                *hErr = h;
                break;
            case MPSH_REDIR_ERR_TO_OUT:
                *hErr = *hOut;
                break;
            case MPSH_REDIR_OUT_TO_ERR:
                *hOut = *hErr;
                break;
        }
    }
    return true;
}

static int win32_fd_from_dup_handle(HANDLE hSrc, int flags, int fallback_fd) {
    if (hSrc == INVALID_HANDLE_VALUE || hSrc == NULL) {
        return fallback_fd;
    }
    HANDLE hDup = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), hSrc, GetCurrentProcess(), &hDup,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return fallback_fd;
    }
    int fd = _open_osfhandle((intptr_t)hDup, flags | _O_BINARY);
    if (fd < 0) {
        CloseHandle(hDup);
        return fallback_fd;
    }
    return fd;
}

static int execute_pipeline_win32(mpsh_pipeline_t *pl, mpsh_subproc_mode_t mode,
                                  bool pure_fastpath, bool cap_stdout, bool cap_stderr,
                                  bool tee_to_term, bool nonblocking_obj,
                                  mp_obj_t *out_pipeline_obj) {
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE final_out_rd = INVALID_HANDLE_VALUE, final_out_wr = INVALID_HANDLE_VALUE;
    HANDLE final_err_rd = INVALID_HANDLE_VALUE, final_err_wr = INVALID_HANDLE_VALUE;

    if (cap_stdout) {
        if (!CreatePipe(&final_out_rd, &final_out_wr, &sa, 65536)) {
            return 1;
        }
        SetHandleInformation(final_out_rd, HANDLE_FLAG_INHERIT, 0);
    }
    if (cap_stderr) {
        if (!CreatePipe(&final_err_rd, &final_err_wr, &sa, 65536)) {
            if (final_out_rd != INVALID_HANDLE_VALUE) CloseHandle(final_out_rd);
            if (final_out_wr != INVALID_HANDLE_VALUE) CloseHandle(final_out_wr);
            return 1;
        }
        SetHandleInformation(final_err_rd, HANDLE_FLAG_INHERIT, 0);
    }

    HANDLE *proc_handles = calloc(pl->n_stages, sizeof(HANDLE));
    size_t n_procs = 0;
    HANDLE last_hProc = INVALID_HANDLE_VALUE;
    DWORD last_dwPid = 0;
    int last_inproc_rc = 0;
    bool last_was_proc = false;
    HANDLE prev_read_h = INVALID_HANDLE_VALUE;

    HANDLE std_in = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE std_out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE std_err = GetStdHandle(STD_ERROR_HANDLE);

    for (size_t i = 0; i < pl->n_stages; i++) {
        mpsh_stage_t *st = &pl->stages[i];
        bool has_next = (i + 1 < pl->n_stages);
        HANDLE stage_rd = INVALID_HANDLE_VALUE, stage_wr = INVALID_HANDLE_VALUE;
        if (has_next) {
            if (!CreatePipe(&stage_rd, &stage_wr, &sa, 65536)) {
                break;
            }
            SetHandleInformation(stage_rd, HANDLE_FLAG_INHERIT, 0);
        }

        HANDLE stage_opened[36];
        size_t n_opened = 0;

        HANDLE hIn = (prev_read_h != INVALID_HANDLE_VALUE) ? prev_read_h : std_in;
        if (mode == MPSH_SUBPROC_CAPTURE_OBJ && i == 0 && prev_read_h == INVALID_HANDLE_VALUE) {
            HANDLE hNull = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       &sa, OPEN_EXISTING, 0, NULL);
            if (hNull != INVALID_HANDLE_VALUE) {
                stage_opened[n_opened++] = hNull;
                hIn = hNull;
            }
        }
        HANDLE hOut = std_out;
        HANDLE hErr = std_err;

        if (has_next) {
            if (st->pipe_stderr) {
                hErr = stage_wr;
            } else if (st->pipe_all) {
                hOut = stage_wr;
                hErr = stage_wr;
            } else {
                hOut = stage_wr;
            }
        } else if (final_out_wr != INVALID_HANDLE_VALUE) {
            hOut = final_out_wr;
        }
        if (final_err_wr != INVALID_HANDLE_VALUE && hErr == std_err) {
            hErr = final_err_wr;
        }

        if (!win32_apply_redirs_to_handles(st, &hIn, &hOut, &hErr, stage_opened, &n_opened)) {
            last_inproc_rc = 1;
            last_was_proc = false;
        } else if (st->subshell_code != NULL || st->callable_alias != MP_OBJ_NULL ||
                   (st->argc > 0 && mpsh_is_shell_builtin(st->argv[0], strlen(st->argv[0])))) {
            /* Run in-process stage with temporary CRT descriptors backed by duplicated HANDLEs */
            int in_fd = (hIn != std_in) ? win32_fd_from_dup_handle(hIn, _O_RDONLY, STDIN_FILENO) : STDIN_FILENO;
            int out_fd = (hOut != std_out) ? win32_fd_from_dup_handle(hOut, _O_WRONLY, STDOUT_FILENO) : STDOUT_FILENO;
            int err_fd = (hErr != std_err) ? win32_fd_from_dup_handle(hErr, _O_WRONLY, STDERR_FILENO) : STDERR_FILENO;

            if (st->subshell_code != NULL) {
                int saved_o = -1, saved_e = -1;
                if (out_fd != STDOUT_FILENO) { fflush(stdout); saved_o = _dup(STDOUT_FILENO); _dup2(out_fd, STDOUT_FILENO); }
                if (err_fd != STDERR_FILENO) { fflush(stderr); saved_e = _dup(STDERR_FILENO); _dup2(err_fd, STDERR_FILENO); }
                int forced = 0;
                last_inproc_rc = mpsh_eval_chunk(st->subshell_code, false, &forced);
                fflush(stdout);
                fflush(stderr);
                if (saved_o >= 0) { _dup2(saved_o, STDOUT_FILENO); _close(saved_o); }
                if (saved_e >= 0) { _dup2(saved_e, STDERR_FILENO); _close(saved_e); }
            } else if (st->callable_alias != MP_OBJ_NULL) {
                last_inproc_rc = run_callable_alias(st, in_fd, out_fd, err_fd, (i > 0) || (in_fd != STDIN_FILENO));
            } else {
                last_inproc_rc = mpsh_builtin_run(st->argv, st->argc, in_fd, out_fd, err_fd, false);
            }
            if (in_fd != STDIN_FILENO) _close(in_fd);
            if (out_fd != STDOUT_FILENO) _close(out_fd);
            if (err_fd != STDERR_FILENO) _close(err_fd);
            last_was_proc = false;
        } else if (st->argc == 0) {
            last_inproc_rc = 0;
            last_was_proc = false;
        } else {
            char **child_envp = mpsh_env_build_envp(st->env_overrides, st->n_env);
            char *env_block = jobs_win32_env_block(child_envp);
            mpsh_env_free_envp(child_envp);

            char exec_path[PATH_MAX];
            bool resolved_ok = mpsh_resolve_executable(st->argv[0], exec_path, sizeof(exec_path));
            if (!resolved_ok) {
                char msg[512];
                int mn = snprintf(msg, sizeof(msg), "mpsh: %s: command not found\n", st->argv[0]);
                if (mn > 0) {
                    DWORD wr = 0;
                    WriteFile(hErr, msg, (DWORD)mn, &wr, NULL);
                }
                free(env_block);
                last_inproc_rc = 127;
                last_was_proc = false;
            } else {
                mpsh_buf_t cmdline;
                mpsh_buf_init(&cmdline);
                const char *app_name = exec_path;
                char comspec_buf[PATH_MAX];
                if (win32_has_cmd_script_ext(exec_path)) {
                    const char *cs = getenv("COMSPEC");
                    snprintf(comspec_buf, sizeof(comspec_buf), "%s",
                             (cs && cs[0]) ? cs : "C:\\Windows\\System32\\cmd.exe");
                    app_name = comspec_buf;
                    jobs_win32_quote_arg(&cmdline, app_name);
                    mpsh_buf_puts(&cmdline, " /d /s /c \"");
                    jobs_win32_quote_arg(&cmdline, exec_path);
                    for (size_t a = 1; a < st->argc; a++) {
                        mpsh_buf_push(&cmdline, ' ');
                        jobs_win32_quote_arg(&cmdline, st->argv[a]);
                    }
                    mpsh_buf_push(&cmdline, '"');
                } else {
                    jobs_win32_quote_arg(&cmdline, exec_path);
                    for (size_t a = 1; a < st->argc; a++) {
                        mpsh_buf_push(&cmdline, ' ');
                        jobs_win32_quote_arg(&cmdline, st->argv[a]);
                    }
                }

                fflush(stdout);
                fflush(stderr);
                STARTUPINFOA si;
                PROCESS_INFORMATION pi;
                ZeroMemory(&si, sizeof(si));
                ZeroMemory(&pi, sizeof(pi));
                si.cb = sizeof(si);
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdInput = hIn;
                si.hStdOutput = hOut;
                si.hStdError = hErr;

                if (CreateProcessA(app_name, cmdline.data, NULL, NULL, TRUE, 0,
                                   env_block, NULL, &si, &pi)) {
                    CloseHandle(pi.hThread);
                    proc_handles[n_procs++] = pi.hProcess;
                    last_hProc = pi.hProcess;
                    last_dwPid = pi.dwProcessId;
                    last_was_proc = true;
                } else {
                    char msg[512];
                    int mn = snprintf(msg, sizeof(msg), "mpsh: %s: failed to launch (err %lu)\n",
                                      st->argv[0], (unsigned long)GetLastError());
                    if (mn > 0) {
                        DWORD wr = 0;
                        WriteFile(hErr, msg, (DWORD)mn, &wr, NULL);
                    }
                    last_inproc_rc = 126;
                    last_was_proc = false;
                }
                mpsh_buf_free(&cmdline);
                free(env_block);
            }
        }

        for (size_t k = 0; k < n_opened; k++) {
            CloseHandle(stage_opened[k]);
        }
        if (prev_read_h != INVALID_HANDLE_VALUE) {
            CloseHandle(prev_read_h);
        }
        if (has_next) {
            CloseHandle(stage_wr);
            prev_read_h = stage_rd;
        } else {
            prev_read_h = INVALID_HANDLE_VALUE;
        }
    }

    if (prev_read_h != INVALID_HANDLE_VALUE) CloseHandle(prev_read_h);
    if (final_out_wr != INVALID_HANDLE_VALUE) CloseHandle(final_out_wr);
    if (final_err_wr != INVALID_HANDLE_VALUE) CloseHandle(final_err_wr);

    if (nonblocking_obj && last_was_proc && last_hProc != INVALID_HANDLE_VALUE) {
        for (size_t k = 0; k < n_procs; k++) {
            if (proc_handles[k] != last_hProc) {
                CloseHandle(proc_handles[k]);
            }
        }
        free(proc_handles);
        int out_fd = (final_out_rd != INVALID_HANDLE_VALUE)
            ? _open_osfhandle((intptr_t)final_out_rd, _O_RDONLY | _O_BINARY) : -1;
        int err_fd = (final_err_rd != INVALID_HANDLE_VALUE)
            ? _open_osfhandle((intptr_t)final_err_rd, _O_RDONLY | _O_BINARY) : -1;
        if (out_fd < 0 && final_out_rd != INVALID_HANDLE_VALUE) CloseHandle(final_out_rd);
        if (err_fd < 0 && final_err_rd != INVALID_HANDLE_VALUE) CloseHandle(final_err_rd);
        if (out_pipeline_obj) {
            *out_pipeline_obj = mpsh_cmd_pipeline_new(
                (pid_t)last_dwPid, (pid_t)(intptr_t)last_hProc, out_fd, err_fd,
                false, 0, NULL, 0, NULL, 0,
                build_pipeline_args_obj(pl), true);
        }
        return 0;
    }

    if (pl->background && last_was_proc && last_hProc != INVALID_HANDLE_VALUE) {
        if (final_out_rd != INVALID_HANDLE_VALUE) CloseHandle(final_out_rd);
        if (final_err_rd != INVALID_HANDLE_VALUE) CloseHandle(final_err_rd);
        for (size_t k = 0; k < n_procs; k++) {
            if (proc_handles[k] != last_hProc) {
                CloseHandle(proc_handles[k]);
            }
        }
        free(proc_handles);
        mpsh_buf_t lbl;
        mpsh_buf_init(&lbl);
        format_pipeline_label(pl, &lbl);
        mpsh_job_t *j = job_add((pid_t)last_dwPid, (pid_t)(intptr_t)last_hProc,
                                JOB_RUNNING, lbl.data ? lbl.data : "");
        if (g_interactive_tty) {
            fprintf(stderr, "[%d] %lu\n", j->id, (unsigned long)last_dwPid);
        }
        mpsh_buf_free(&lbl);
        if (!pure_fastpath && out_pipeline_obj) {
            *out_pipeline_obj = mpsh_cmd_pipeline_new(
                (pid_t)last_dwPid, 0, -1, -1, true, 0, NULL, 0, NULL, 0,
                build_pipeline_args_obj(pl), false);
        }
        return 0;
    }

    mpsh_buf_t obuf, ebuf;
    mpsh_buf_init(&obuf);
    mpsh_buf_init(&ebuf);
    bool open_o = (final_out_rd != INVALID_HANDLE_VALUE);
    bool open_e = (final_err_rd != INVALID_HANDLE_VALUE);
    char tmp[4096];
    while (open_o || open_e) {
        bool progressed = false;
        if (open_o) {
            DWORD avail = 0;
            if (!PeekNamedPipe(final_out_rd, NULL, 0, NULL, &avail, NULL)) {
                open_o = false;
            } else if (avail > 0) {
                DWORD nr = 0;
                if (ReadFile(final_out_rd, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &nr, NULL) && nr > 0) {
                    mpsh_buf_append(&obuf, tmp, nr);
                    if (tee_to_term) {
                        ssize_t w = write(STDOUT_FILENO, tmp, nr);
                        (void)w;
                    }
                    progressed = true;
                } else {
                    open_o = false;
                }
            }
        }
        if (open_e) {
            DWORD avail = 0;
            if (!PeekNamedPipe(final_err_rd, NULL, 0, NULL, &avail, NULL)) {
                open_e = false;
            } else if (avail > 0) {
                DWORD nr = 0;
                if (ReadFile(final_err_rd, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &nr, NULL) && nr > 0) {
                    mpsh_buf_append(&ebuf, tmp, nr);
                    if (tee_to_term) {
                        ssize_t w = write(STDERR_FILENO, tmp, nr);
                        (void)w;
                    }
                    progressed = true;
                } else {
                    open_e = false;
                }
            }
        }
        if (!progressed && (open_o || open_e)) {
            Sleep(5);
        }
    }
    if (final_out_rd != INVALID_HANDLE_VALUE) CloseHandle(final_out_rd);
    if (final_err_rd != INVALID_HANDLE_VALUE) CloseHandle(final_err_rd);

    int rc = last_inproc_rc;
    for (size_t k = 0; k < n_procs; k++) {
        WaitForSingleObject(proc_handles[k], INFINITE);
        if (last_was_proc && proc_handles[k] == last_hProc) {
            DWORD code = 0;
            if (GetExitCodeProcess(proc_handles[k], &code)) {
                rc = (int)code;
            }
        }
        CloseHandle(proc_handles[k]);
    }
    free(proc_handles);

    if (!pure_fastpath && out_pipeline_obj) {
        *out_pipeline_obj = mpsh_cmd_pipeline_new(
            (pid_t)last_dwPid, 0, -1, -1, true, rc,
            obuf.data, obuf.len, ebuf.data, ebuf.len,
            build_pipeline_args_obj(pl), cap_stdout);
    }
    mpsh_buf_free(&obuf);
    mpsh_buf_free(&ebuf);
    return rc;
}
#endif

/* Execute a single pipeline and return a CommandPipeline (or NULL when pure_fastpath=true) */
static int execute_pipeline(mpsh_pipeline_t *pl, mpsh_subproc_mode_t mode,
                            bool pure_fastpath, mp_obj_t *out_pipeline_obj) {
    if (out_pipeline_obj) {
        *out_pipeline_obj = mp_const_none;
    }
    if (pl->n_stages == 0) {
        return 0;
    }

    for (size_t i = 0; i < pl->n_stages; i++) {
        stage_resolve_aliases(&pl->stages[i]);
    }
    trace_pipeline_if_enabled(pl);

    bool capture_always = mpsh_env_get_bool(MP_QSTR_XONSH_CAPTURE_ALWAYS, false);
    bool cap_stdout = (mode == MPSH_SUBPROC_CAPTURE_STR ||
                       mode == MPSH_SUBPROC_CAPTURE_OBJ ||
                       mode == MPSH_SUBPROC_INJECT ||
                       (mode == MPSH_SUBPROC_HIDDEN_OBJ && capture_always));
    bool cap_stderr = (mode == MPSH_SUBPROC_CAPTURE_OBJ ||
                       (mode == MPSH_SUBPROC_HIDDEN_OBJ && capture_always));
    bool tee_to_term = (mode == MPSH_SUBPROC_HIDDEN_OBJ && capture_always);
    bool nonblocking_obj = (mode == MPSH_SUBPROC_CAPTURE_OBJ && !pl->background);

    /* Fast path for single-stage shell builtin or Python callable alias in parent process! */
    if (pl->n_stages == 1 && !pl->background && pl->stages[0].subshell_code == NULL) {
        mpsh_stage_t *st = &pl->stages[0];
        if (st->argc == 0 && st->callable_alias == MP_OBJ_NULL && st->n_redirs == 0) {
            /* Standalone env assignment without command? Handled in transpiler, or no-op */
            return 0;
        }
        bool is_b = (st->callable_alias == MP_OBJ_NULL && st->argc > 0 &&
                     mpsh_is_shell_builtin(st->argv[0], strlen(st->argv[0])));
        bool is_c = (st->callable_alias != MP_OBJ_NULL);

        if (is_b || is_c) {
            int in_fd = STDIN_FILENO;
            int out_fd = STDOUT_FILENO;
            int err_fd = STDERR_FILENO;
            int cap_out_pipe[2] = {-1, -1};
            int cap_err_pipe[2] = {-1, -1};
            if (cap_stdout) {
                if (mpsh_pipe(cap_out_pipe) == 0) {
                    out_fd = cap_out_pipe[1];
                }
            }
            if (cap_stderr) {
                if (mpsh_pipe(cap_err_pipe) == 0) {
                    err_fd = cap_err_pipe[1];
                }
            }
            int opened[32];
            size_t n_opened = 0;
            int rc = 1;
            if (apply_redirs_to_fds(st, &in_fd, &out_fd, &err_fd, opened, &n_opened)) {
                if (is_c) {
                    rc = run_callable_alias(st, in_fd, out_fd, err_fd, in_fd != STDIN_FILENO);
                } else {
                    rc = mpsh_builtin_run(st->argv, st->argc, in_fd, out_fd, err_fd, false);
                }
            }
            for (size_t k = 0; k < n_opened; k++) {
                close(opened[k]);
            }
            mpsh_buf_t obuf, ebuf;
            mpsh_buf_init(&obuf);
            mpsh_buf_init(&ebuf);
            if (cap_out_pipe[1] >= 0) {
                close(cap_out_pipe[1]);
                char tmp[4096];
                ssize_t n;
                while ((n = read(cap_out_pipe[0], tmp, sizeof(tmp))) > 0) {
                    mpsh_buf_append(&obuf, tmp, (size_t)n);
                    if (tee_to_term) {
                        ssize_t w = write(STDOUT_FILENO, tmp, (size_t)n);
                        (void)w;
                    }
                }
                close(cap_out_pipe[0]);
            }
            if (cap_err_pipe[1] >= 0) {
                close(cap_err_pipe[1]);
                char tmp[4096];
                ssize_t n;
                while ((n = read(cap_err_pipe[0], tmp, sizeof(tmp))) > 0) {
                    mpsh_buf_append(&ebuf, tmp, (size_t)n);
                    if (tee_to_term) {
                        ssize_t w = write(STDERR_FILENO, tmp, (size_t)n);
                        (void)w;
                    }
                }
                close(cap_err_pipe[0]);
            }
            if (!pure_fastpath && out_pipeline_obj) {
                *out_pipeline_obj = mpsh_cmd_pipeline_new(
                    0, 0, -1, -1, true, rc,
                    obuf.data, obuf.len, ebuf.data, ebuf.len,
                    build_pipeline_args_obj(pl), cap_stdout);
            }
            mpsh_buf_free(&obuf);
            mpsh_buf_free(&ebuf);
            return rc;
        }
    }

#ifdef _WIN32
    return execute_pipeline_win32(pl, mode, pure_fastpath, cap_stdout, cap_stderr,
                                  tee_to_term, nonblocking_obj, out_pipeline_obj);
#else
    /* Multi-stage pipeline or external POSIX process spawning */
    int final_out_pipe[2] = {-1, -1};
    int final_err_pipe[2] = {-1, -1};
    if (cap_stdout && pipe(final_out_pipe) < 0) {
        perror("mpsh: pipe");
        return 1;
    }
    if (cap_stderr && pipe(final_err_pipe) < 0) {
        if (final_out_pipe[0] >= 0) {
            close(final_out_pipe[0]);
            close(final_out_pipe[1]);
        }
        perror("mpsh: pipe");
        return 1;
    }

    pid_t pgid = 0;
    pid_t last_pid = 0;
    int prev_read_fd = -1;

    for (size_t i = 0; i < pl->n_stages; i++) {
        mpsh_stage_t *st = &pl->stages[i];
        int stage_pipe[2] = {-1, -1};
        bool has_next = (i + 1 < pl->n_stages);
        if (has_next && pipe(stage_pipe) < 0) {
            perror("mpsh: pipe");
            break;
        }

        char **child_envp = mpsh_env_build_envp(st->env_overrides, st->n_env);
        char exec_path[PATH_MAX];
        bool resolved_ok = false;
        if (st->subshell_code == NULL && st->callable_alias == MP_OBJ_NULL && st->argc > 0 &&
            !mpsh_is_shell_builtin(st->argv[0], strlen(st->argv[0]))) {
            resolved_ok = mpsh_resolve_executable(st->argv[0], exec_path, sizeof(exec_path));
        }

        fflush(stdout);
        fflush(stderr);
        pid_t pid = fork();
        if (pid < 0) {
            perror("mpsh: fork");
            mpsh_env_free_envp(child_envp);
            if (has_next) {
                close(stage_pipe[0]);
                close(stage_pipe[1]);
            }
            break;
        }

        if (pid == 0) {
            /* ---- CHILD PROCESS ---- */
            /* IMPORTANT: setpgid() + tcsetpgrp() MUST run while SIGTTOU is still SIG_IGN!
             * Resetting SIGTTOU to SIG_DFL before tcsetpgrp() causes the kernel tty driver
             * to send SIGTTOU and immediately stop the child whenever the child wins the
             * fork() scheduling race against the parent. */
            if (mode != MPSH_SUBPROC_CAPTURE_OBJ) {
                pid_t my_pid = getpid();
                pid_t target_pgid = (pgid == 0) ? my_pid : pgid;
                setpgid(my_pid, target_pgid);
                if (g_interactive_tty && !pl->background && !cap_stdout && i == 0) {
                    tcsetpgrp(g_tty_fd, target_pgid);
                }
            } else {
                /* Detach stdin for non-interactive !(cmd) per Xonsh spec */
                if (i == 0 && prev_read_fd < 0) {
                    int devnull = open("/dev/null", O_RDONLY);
                    if (devnull >= 0) {
                        dup2(devnull, STDIN_FILENO);
                        if (devnull > 2) {
                            close(devnull);
                        }
                    }
                }
            }

            reset_child_signals();

            if (final_out_pipe[0] >= 0) {
                close(final_out_pipe[0]);
            }
            if (final_err_pipe[0] >= 0) {
                close(final_err_pipe[0]);
            }
            if (has_next) {
                close(stage_pipe[0]);
            }

            int in_fd = (prev_read_fd >= 0) ? prev_read_fd : STDIN_FILENO;
            int out_fd = STDOUT_FILENO;
            int err_fd = STDERR_FILENO;

            if (has_next) {
                if (st->pipe_stderr) {
                    /* e>p / err>p / 2>p: pipe stderr only unless stdout unaffected */
                    err_fd = stage_pipe[1];
                } else if (st->pipe_all) {
                    /* a>p / all>p: pipe both stdout and stderr */
                    out_fd = stage_pipe[1];
                    err_fd = stage_pipe[1];
                } else {
                    out_fd = stage_pipe[1];
                }
            } else {
                if (final_out_pipe[1] >= 0) {
                    out_fd = final_out_pipe[1];
                }
            }
            if (final_err_pipe[1] >= 0 && err_fd == STDERR_FILENO) {
                err_fd = final_err_pipe[1];
            }

            int opened[36];
            size_t n_opened = 0;
            if (!apply_redirs_to_fds(st, &in_fd, &out_fd, &err_fd, opened, &n_opened)) {
                _exit(1);
            }

            /* Preserve original STDOUT/STDERR if referenced by an earlier dup redir (e.g. `2>&1 > file`) */
            if (out_fd != STDOUT_FILENO && (in_fd == STDOUT_FILENO || err_fd == STDOUT_FILENO)) {
                int saved_out = dup(STDOUT_FILENO);
                if (saved_out >= 0) {
                    if (in_fd == STDOUT_FILENO) in_fd = saved_out;
                    if (err_fd == STDOUT_FILENO) err_fd = saved_out;
                    opened[n_opened++] = saved_out;
                }
            }
            if (err_fd != STDERR_FILENO && (in_fd == STDERR_FILENO || out_fd == STDERR_FILENO)) {
                int saved_err = dup(STDERR_FILENO);
                if (saved_err >= 0) {
                    if (in_fd == STDERR_FILENO) in_fd = saved_err;
                    if (out_fd == STDERR_FILENO) out_fd = saved_err;
                    opened[n_opened++] = saved_err;
                }
            }

            if (in_fd != STDIN_FILENO) {
                dup2(in_fd, STDIN_FILENO);
            }
            if (out_fd != STDOUT_FILENO) {
                dup2(out_fd, STDOUT_FILENO);
            }
            if (err_fd != STDERR_FILENO) {
                dup2(err_fd, STDERR_FILENO);
            }

            /* Close extra pipe/opened descriptors */
            if (prev_read_fd > 2) {
                close(prev_read_fd);
            }
            if (has_next && stage_pipe[1] > 2) {
                close(stage_pipe[1]);
            }
            if (final_out_pipe[1] > 2) {
                close(final_out_pipe[1]);
            }
            if (final_err_pipe[1] > 2) {
                close(final_err_pipe[1]);
            }
            for (size_t k = 0; k < n_opened; k++) {
                if (opened[k] > 2) {
                    close(opened[k]);
                }
            }

            if (st->subshell_code != NULL) {
                /* Subshell: evaluate code in this forked child process! */
                g_interactive_tty = false;
                int forced = 0;
                int sub_rc = mpsh_eval_chunk(st->subshell_code, false, &forced);
                fflush(stdout);
                fflush(stderr);
                _exit(sub_rc & 0xff);
            }

            if (st->callable_alias != MP_OBJ_NULL) {
                bool piped_in = (i > 0) || (in_fd != STDIN_FILENO);
                int crc = run_callable_alias(st, STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, piped_in);
                fflush(stdout);
                fflush(stderr);
                _exit(crc & 0xff);
            }

            if (st->argc == 0) {
                _exit(0);
            }

            if (mpsh_is_shell_builtin(st->argv[0], strlen(st->argv[0]))) {
                int brc = mpsh_builtin_run(st->argv, st->argc, STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, true);
                _exit(brc & 0xff);
            }

            if (resolved_ok) {
                execve(exec_path, st->argv, child_envp);
                /* If ENOEXEC (script without #!), fall back to /bin/sh */
                if (errno == ENOEXEC) {
                    char **sh_argv = calloc(st->argc + 2, sizeof(char *));
                    sh_argv[0] = "/bin/sh";
                    sh_argv[1] = exec_path;
                    for (size_t a = 1; a < st->argc; a++) {
                        sh_argv[a + 1] = st->argv[a];
                    }
                    execve("/bin/sh", sh_argv, child_envp);
                }
                fprintf(stderr, "mpsh: %s: %s\n", st->argv[0], strerror(errno));
                _exit(126);
            } else {
                if (strchr(st->argv[0], '/')) {
                    struct stat stbuf;
                    if (stat(st->argv[0], &stbuf) == 0 && S_ISDIR(stbuf.st_mode)) {
                        fprintf(stderr, "mpsh: %s: Is a directory\n", st->argv[0]);
                        _exit(126);
                    }
                    if (stat(st->argv[0], &stbuf) == 0) {
                        fprintf(stderr, "mpsh: %s: Permission denied\n", st->argv[0]);
                        _exit(126);
                    }
                    fprintf(stderr, "mpsh: %s: No such file or directory\n", st->argv[0]);
                } else {
                    fprintf(stderr, "mpsh: %s: command not found\n", st->argv[0]);
                }
                _exit(127);
            }
        }

        /* ---- PARENT PROCESS ---- */
        mpsh_env_free_envp(child_envp);
        if (pgid == 0) {
            pgid = pid;
        }
        if (mode != MPSH_SUBPROC_CAPTURE_OBJ) {
            setpgid(pid, pgid);
        }
        last_pid = pid;

        if (prev_read_fd >= 0) {
            close(prev_read_fd);
        }
        if (has_next) {
            close(stage_pipe[1]);
            prev_read_fd = stage_pipe[0];
        } else {
            prev_read_fd = -1;
        }
    }

    if (final_out_pipe[1] >= 0) {
        close(final_out_pipe[1]);
    }
    if (final_err_pipe[1] >= 0) {
        close(final_err_pipe[1]);
    }

    /* Non-blocking !(cmd): set pipe read ends O_NONBLOCK and return live CommandPipeline immediately! */
    if (nonblocking_obj) {
        if (final_out_pipe[0] >= 0) {
            int fl = fcntl(final_out_pipe[0], F_GETFL, 0);
            fcntl(final_out_pipe[0], F_SETFL, fl | O_NONBLOCK);
        }
        if (final_err_pipe[0] >= 0) {
            int fl = fcntl(final_err_pipe[0], F_GETFL, 0);
            fcntl(final_err_pipe[0], F_SETFL, fl | O_NONBLOCK);
        }
        if (out_pipeline_obj) {
            *out_pipeline_obj = mpsh_cmd_pipeline_new(
                pgid, last_pid, final_out_pipe[0], final_err_pipe[0],
                false, 0, NULL, 0, NULL, 0,
                build_pipeline_args_obj(pl), true);
        }
        return 0;
    }

    /* Background job (`cmd &`) */
    if (pl->background) {
        if (final_out_pipe[0] >= 0) {
            close(final_out_pipe[0]);
        }
        if (final_err_pipe[0] >= 0) {
            close(final_err_pipe[0]);
        }
        mpsh_buf_t lbl;
        mpsh_buf_init(&lbl);
        format_pipeline_label(pl, &lbl);
        mpsh_job_t *j = job_add(pgid, last_pid, JOB_RUNNING, lbl.data ? lbl.data : "");
        if (g_interactive_tty) {
            fprintf(stderr, "[%d] %d\n", j->id, (int)last_pid);
        }
        mpsh_buf_free(&lbl);
        if (!pure_fastpath && out_pipeline_obj) {
            *out_pipeline_obj = mpsh_cmd_pipeline_new(
                pgid, last_pid, -1, -1, true, 0, NULL, 0, NULL, 0,
                build_pipeline_args_obj(pl), false);
        }
        return 0;
    }

    /* Blocking capture ($(cmd), @$(cmd), or ![cmd] with $XONSH_CAPTURE_ALWAYS) */
    mpsh_buf_t obuf, ebuf;
    mpsh_buf_init(&obuf);
    mpsh_buf_init(&ebuf);
    if (final_out_pipe[0] >= 0 || final_err_pipe[0] >= 0) {
        if (final_out_pipe[0] >= 0) {
            int fl = fcntl(final_out_pipe[0], F_GETFL, 0);
            fcntl(final_out_pipe[0], F_SETFL, fl | O_NONBLOCK);
        }
        if (final_err_pipe[0] >= 0) {
            int fl = fcntl(final_err_pipe[0], F_GETFL, 0);
            fcntl(final_err_pipe[0], F_SETFL, fl | O_NONBLOCK);
        }
        while (final_out_pipe[0] >= 0 || final_err_pipe[0] >= 0) {
            struct pollfd pfds[2];
            nfds_t nfds = 0;
            if (final_out_pipe[0] >= 0) {
                pfds[nfds].fd = final_out_pipe[0];
                pfds[nfds].events = POLLIN | POLLHUP;
                nfds++;
            }
            if (final_err_pipe[0] >= 0) {
                pfds[nfds].fd = final_err_pipe[0];
                pfds[nfds].events = POLLIN | POLLHUP;
                nfds++;
            }
            int pr = poll(pfds, nfds, 50);
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            char tmp[4096];
            if (final_out_pipe[0] >= 0) {
                for (;;) {
                    ssize_t n = read(final_out_pipe[0], tmp, sizeof(tmp));
                    if (n > 0) {
                        mpsh_buf_append(&obuf, tmp, (size_t)n);
                        if (tee_to_term) {
                            ssize_t w = write(STDOUT_FILENO, tmp, (size_t)n);
                            (void)w;
                        }
                    } else if (n == 0) {
                        close(final_out_pipe[0]);
                        final_out_pipe[0] = -1;
                        break;
                    } else {
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno != EAGAIN && errno != EWOULDBLOCK) {
                            close(final_out_pipe[0]);
                            final_out_pipe[0] = -1;
                        }
                        break;
                    }
                }
            }
            if (final_err_pipe[0] >= 0) {
                for (;;) {
                    ssize_t n = read(final_err_pipe[0], tmp, sizeof(tmp));
                    if (n > 0) {
                        mpsh_buf_append(&ebuf, tmp, (size_t)n);
                        if (tee_to_term) {
                            ssize_t w = write(STDERR_FILENO, tmp, (size_t)n);
                            (void)w;
                        }
                    } else if (n == 0) {
                        close(final_err_pipe[0]);
                        final_err_pipe[0] = -1;
                        break;
                    } else {
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno != EAGAIN && errno != EWOULDBLOCK) {
                            close(final_err_pipe[0]);
                            final_err_pipe[0] = -1;
                        }
                        break;
                    }
                }
            }
        }
    }

    mpsh_buf_t lbl;
    mpsh_buf_init(&lbl);
    format_pipeline_label(pl, &lbl);
    int rc = wait_foreground_job(pgid, last_pid, lbl.data ? lbl.data : "", NULL);
    mpsh_buf_free(&lbl);

    if (!pure_fastpath && out_pipeline_obj) {
        *out_pipeline_obj = mpsh_cmd_pipeline_new(
            pgid, last_pid, -1, -1, true, rc,
            obuf.data, obuf.len, ebuf.data, ebuf.len,
            build_pipeline_args_obj(pl), cap_stdout);
    }
    mpsh_buf_free(&obuf);
    mpsh_buf_free(&ebuf);
    return rc;
#endif
}

static void maybe_raise_subproc_error(int rc, mpsh_subproc_mode_t mode) {
    if (rc == 0 || mode == MPSH_SUBPROC_CAPTURE_OBJ) {
        return;
    }
    if (mpsh_env_get_bool(MP_QSTR_RAISE_SUBPROC_ERROR, false) ||
        mpsh_env_get_bool(MP_QSTR_XONSH_SUBPROC_RAISE_ERROR, false)) {
        mp_raise_msg_varg(&mp_type_RuntimeError,
                          MP_ERROR_TEXT("CalledProcessError: Command returned non-zero exit status %d"), rc);
    }
}

static int execute_chain(mpsh_chain_t *ch, mpsh_subproc_mode_t mode,
                         bool pure_fastpath, mp_obj_t *out_last_obj) {
    int rc = 0;
    mp_obj_t last_obj = mp_const_none;
    mpsh_buf_t accum_out;
    mpsh_buf_init(&accum_out);
    bool multi_cap = (ch->n_pipes > 1 && (mode == MPSH_SUBPROC_CAPTURE_STR || mode == MPSH_SUBPROC_INJECT));

    for (size_t i = 0; i < ch->n_pipes; i++) {
        if (i > 0) {
            mpsh_conn_t prev_conn = ch->pipes[i - 1].next_conn;
            if (prev_conn == MPSH_CONN_AND && rc != 0) {
                continue;
            }
            if (prev_conn == MPSH_CONN_OR && rc == 0) {
                continue;
            }
        }
        mp_obj_t pobj = mp_const_none;
        rc = execute_pipeline(&ch->pipes[i], mode, pure_fastpath, &pobj);
        if (pobj != mp_const_none) {
            last_obj = pobj;
            if (multi_cap && mp_obj_is_type(pobj, &mpsh_cmd_pipeline_type)) {
                mpsh_cmd_pipeline_obj_t *cp = MP_OBJ_TO_PTR(pobj);
                mpsh_cmd_pipeline_wait(cp);
                if (cp->raw_out_buf.len > 0) {
                    mpsh_buf_append(&accum_out, cp->raw_out_buf.data, cp->raw_out_buf.len);
                }
            }
        }
    }

    if (multi_cap && last_obj != mp_const_none && mp_obj_is_type(last_obj, &mpsh_cmd_pipeline_type)) {
        mpsh_cmd_pipeline_obj_t *cp = MP_OBJ_TO_PTR(last_obj);
        mpsh_buf_clear(&cp->raw_out_buf);
        if (accum_out.len > 0) {
            mpsh_buf_append(&cp->raw_out_buf, accum_out.data, accum_out.len);
        }
    }
    mpsh_buf_free(&accum_out);

    if (out_last_obj) {
        *out_last_obj = last_obj;
    }
    return rc;
}

/* ==========================================================================
 * Redirection Token Classifier (supports POSIX & Xonsh redirection syntax!)
 * ========================================================================== */

static bool classify_redir_op(const char *op, mpsh_redir_kind_t *out_kind, bool *needs_target,
                              bool *is_pipe_err, bool *is_pipe_all) {
    *needs_target = true;
    *is_pipe_err = false;
    *is_pipe_all = false;

    /* Pipe redirection modifiers: e>p, err>p, 2>p, a>p, all>p */
    if (strcmp(op, "e>p") == 0 || strcmp(op, "err>p") == 0 || strcmp(op, "2>p") == 0) {
        *needs_target = false;
        *is_pipe_err = true;
        return true;
    }
    if (strcmp(op, "a>p") == 0 || strcmp(op, "all>p") == 0 || strcmp(op, "&>p") == 0) {
        *needs_target = false;
        *is_pipe_all = true;
        return true;
    }

    /* Stream-to-stream merges: 2>&1, e>o, err>out, 2>1, e>&1, err>o, 2>o, 2>out, e>1, err>1 */
    if (strcmp(op, "2>&1") == 0 || strcmp(op, "e>o") == 0 || strcmp(op, "err>out") == 0 ||
        strcmp(op, "2>1") == 0 || strcmp(op, "e>&1") == 0 || strcmp(op, "err>&1") == 0 ||
        strcmp(op, "err>o") == 0 || strcmp(op, "e>out") == 0 || strcmp(op, "2>o") == 0 ||
        strcmp(op, "2>out") == 0 || strcmp(op, "e>1") == 0 || strcmp(op, "err>1") == 0) {
        *out_kind = MPSH_REDIR_ERR_TO_OUT;
        *needs_target = false;
        return true;
    }
    /* Output-to-error merges: 1>&2, o>e, out>err, 1>2, o>&2, out>&2, out>e, o>err, 1>e, 1>err, o>2, out>2 */
    if (strcmp(op, "1>&2") == 0 || strcmp(op, "o>e") == 0 || strcmp(op, "out>err") == 0 ||
        strcmp(op, "1>2") == 0 || strcmp(op, "o>&2") == 0 || strcmp(op, "out>&2") == 0 ||
        strcmp(op, "out>e") == 0 || strcmp(op, "o>err") == 0 || strcmp(op, "1>e") == 0 ||
        strcmp(op, "1>err") == 0 || strcmp(op, "o>2") == 0 || strcmp(op, "out>2") == 0) {
        *out_kind = MPSH_REDIR_OUT_TO_ERR;
        *needs_target = false;
        return true;
    }

    if (strcmp(op, "<") == 0) {
        *out_kind = MPSH_REDIR_IN;
        return true;
    }
    if (strcmp(op, ">") == 0 || strcmp(op, "1>") == 0 || strcmp(op, "o>") == 0 || strcmp(op, "out>") == 0) {
        *out_kind = MPSH_REDIR_OUT_TRUNC;
        return true;
    }
    if (strcmp(op, ">>") == 0 || strcmp(op, "1>>") == 0 || strcmp(op, "o>>") == 0 || strcmp(op, "out>>") == 0) {
        *out_kind = MPSH_REDIR_OUT_APPEND;
        return true;
    }
    if (strcmp(op, "2>") == 0 || strcmp(op, "e>") == 0 || strcmp(op, "err>") == 0) {
        *out_kind = MPSH_REDIR_ERR_TRUNC;
        return true;
    }
    if (strcmp(op, "2>>") == 0 || strcmp(op, "e>>") == 0 || strcmp(op, "err>>") == 0) {
        *out_kind = MPSH_REDIR_ERR_APPEND;
        return true;
    }
    if (strcmp(op, "&>") == 0 || strcmp(op, "a>") == 0 || strcmp(op, "all>") == 0) {
        *out_kind = MPSH_REDIR_ALL_TRUNC;
        return true;
    }
    if (strcmp(op, "&>>") == 0 || strcmp(op, "a>>") == 0 || strcmp(op, "all>>") == 0) {
        *out_kind = MPSH_REDIR_ALL_APPEND;
        return true;
    }
    return false;
}

/* ==========================================================================
 * Pure Shell Direct C Parser & Fast-Path Executor (0 MicroPython compile!)
 * ========================================================================== */

static void push_expanded_shell_word(mpsh_stage_t *st, const char *word, bool allow_glob,
                                     bool has_pending_redir, mpsh_redir_kind_t pending_kind,
                                     bool *cleared_pending) {
    mpsh_buf_t tilde_w;
    mpsh_buf_init(&tilde_w);
    mpsh_expand_tilde(word, &tilde_w);
    const char *w = tilde_w.data ? tilde_w.data : "";

    if (has_pending_redir) {
        stage_push_redir(st, pending_kind, w);
        *cleared_pending = true;
        mpsh_buf_free(&tilde_w);
        return;
    }

    if (allow_glob) {
        char **gitems = NULL;
        size_t gcount = 0;
        if (mpsh_glob_expand_word(w, &gitems, &gcount)) {
            for (size_t k = 0; k < gcount; k++) {
                stage_push_arg(st, gitems[k]);
                free(gitems[k]);
            }
            free(gitems);
            mpsh_buf_free(&tilde_w);
            return;
        }
    }
    stage_push_arg(st, w);
    mpsh_buf_free(&tilde_w);
}

/* Check if s[i..] starts an operator/redirection token in pure shell mode */
static size_t match_shell_op(const char *s, size_t i, char *op_buf, size_t op_sz) {
    static const char *const multi_ops[] = {
        "err>&1", "out>&2", "err>out", "out>err",
        "err>>", "out>>", "all>>",
        "err>p", "all>p", "err>o", "err>1", "out>e", "out>2",
        "e>&1", "o>&2", "2>&1", "1>&2", "e>out", "o>err", "2>out", "1>err",
        "err>", "out>", "all>", "&>>", "o>>", "e>>", "a>>", "1>>", "2>>",
        "e>p", "2>p", "a>p", "&>p", "e>o", "e>1", "2>o", "2>1", "o>e", "o>2", "1>e", "1>2",
        "&&", "||", ">>", "&>", "o>", "e>", "a>", "1>", "2>",
        "|", ";", "&", "<", ">", NULL
    };
    for (size_t k = 0; multi_ops[k]; k++) {
        const char *m = multi_ops[k];
        size_t mlen = strlen(m);
        if (strncmp(s + i, m, mlen) == 0) {
            /* Word-prefix ops like o>, e>, a>, err>, out>, all>, 1>, 2> only match at token start! */
            snprintf(op_buf, op_sz, "%s", m);
            return mlen;
        }
    }
    return 0;
}

int mpsh_exec_pure_shell_line(const char *line) {
    mpsh_chain_t chain = {0};
    mpsh_pipeline_t *cur_pipe = chain_add_pipeline(&chain);
    mpsh_stage_t *cur_stage = pipeline_add_stage(cur_pipe);

    bool has_pending_redir = false;
    mpsh_redir_kind_t pending_redir_kind = MPSH_REDIR_OUT_TRUNC;
    const char *syntax_err = NULL;

    size_t i = 0;
    size_t len = strlen(line);
    mpsh_buf_t word;
    mpsh_buf_init(&word);

    while (i < len && !syntax_err) {
        while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) {
            i++;
        }
        if (i >= len || line[i] == '#') {
            break;
        }

        /* Subshell (...) at start of stage */
        if (line[i] == '(' && cur_stage->argc == 0 && cur_stage->subshell_code == NULL && !has_pending_redir) {
            size_t start = i + 1;
            int depth = 1;
            i++;
            while (i < len && depth > 0) {
                if (line[i] == '\'' || line[i] == '"') {
                    char q = line[i++];
                    bool qclosed = false;
                    while (i < len) {
                        if (line[i] == q) {
                            qclosed = true;
                            i++;
                            break;
                        }
                        if (q == '"' && line[i] == '\\' && i + 1 < len) {
                            i++;
                        }
                        i++;
                    }
                    if (!qclosed) {
                        syntax_err = "unterminated quoted string in subshell";
                        break;
                    }
                    continue;
                }
                if (line[i] == '(') {
                    depth++;
                } else if (line[i] == ')') {
                    depth--;
                    if (depth == 0) {
                        break;
                    }
                }
                i++;
            }
            if (syntax_err) {
                break;
            }
            if (depth != 0) {
                syntax_err = "unclosed subshell '('";
                break;
            }
            cur_stage->subshell_code = strndup(line + start, i - start);
            if (i < len && line[i] == ')') {
                i++;
            }
            continue;
        }

        /* Check operators & redirections at token start */
        char op_buf[16];
        size_t oplen = match_shell_op(line, i, op_buf, sizeof(op_buf));
        if (oplen > 0) {
            if (has_pending_redir) {
                syntax_err = "expected filename after redirection";
                break;
            }
            i += oplen;
            if (strcmp(op_buf, "|") == 0) {
                if (cur_stage->argc == 0 && cur_stage->subshell_code == NULL && cur_stage->n_redirs == 0) {
                    syntax_err = "unexpected token '|'";
                    break;
                }
                cur_stage = pipeline_add_stage(cur_pipe);
                continue;
            }
            if (strcmp(op_buf, "&&") == 0) {
                if (cur_stage->argc == 0 && cur_stage->subshell_code == NULL && cur_stage->n_redirs == 0) {
                    syntax_err = "unexpected token '&&'";
                    break;
                }
                cur_pipe->next_conn = MPSH_CONN_AND;
                cur_pipe = chain_add_pipeline(&chain);
                cur_stage = pipeline_add_stage(cur_pipe);
                continue;
            }
            if (strcmp(op_buf, "||") == 0) {
                if (cur_stage->argc == 0 && cur_stage->subshell_code == NULL && cur_stage->n_redirs == 0) {
                    syntax_err = "unexpected token '||'";
                    break;
                }
                cur_pipe->next_conn = MPSH_CONN_OR;
                cur_pipe = chain_add_pipeline(&chain);
                cur_stage = pipeline_add_stage(cur_pipe);
                continue;
            }
            if (strcmp(op_buf, ";") == 0) {
                /* Only add another pipeline if more non-comment tokens follow */
                size_t peek = i;
                while (peek < len && (line[peek] == ' ' || line[peek] == '\t')) {
                    peek++;
                }
                if (peek < len && line[peek] != '#' && line[peek] != '\n') {
                    cur_pipe->next_conn = MPSH_CONN_SEMI;
                    cur_pipe = chain_add_pipeline(&chain);
                    cur_stage = pipeline_add_stage(cur_pipe);
                }
                continue;
            }
            if (strcmp(op_buf, "&") == 0) {
                cur_pipe->background = true;
                size_t peek = i;
                while (peek < len && (line[peek] == ' ' || line[peek] == '\t')) {
                    peek++;
                }
                if (peek < len && line[peek] != '#' && line[peek] != '\n') {
                    cur_pipe->next_conn = MPSH_CONN_SEMI;
                    cur_pipe = chain_add_pipeline(&chain);
                    cur_stage = pipeline_add_stage(cur_pipe);
                }
                continue;
            }

            mpsh_redir_kind_t rkind = MPSH_REDIR_OUT_TRUNC;
            bool needs_target = false, pipe_err = false, pipe_all = false;
            if (classify_redir_op(op_buf, &rkind, &needs_target, &pipe_err, &pipe_all)) {
                if (pipe_err) {
                    cur_stage->pipe_stderr = true;
                } else if (pipe_all) {
                    cur_stage->pipe_all = true;
                } else if (!needs_target) {
                    stage_push_redir(cur_stage, rkind, NULL);
                } else {
                    has_pending_redir = true;
                    pending_redir_kind = rkind;
                }
                continue;
            }
        }

        /* Inline env prefix: $KEY=VAL or KEY=VAL before command */
        if (cur_stage->argc == 0 && !has_pending_redir) {
            size_t kstart = (line[i] == '$') ? (i + 1) : i;
            if (isalpha((unsigned char)line[kstart]) || line[kstart] == '_') {
                size_t kend = kstart;
                while (isalnum((unsigned char)line[kend]) || line[kend] == '_') {
                    kend++;
                }
                if (line[kend] == '=' && line[kend + 1] != '=') {
                    /* Ensure there is a command following this assignment */
                    char *key = strndup(line + kstart, kend - kstart);
                    i = kend + 1;
                    mpsh_buf_clear(&word);
                    while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\n') {
                        if (line[i] == '\'' || line[i] == '"') {
                            char q = line[i++];
                            bool qclosed = false;
                            while (i < len) {
                                if (line[i] == q) {
                                    qclosed = true;
                                    i++;
                                    break;
                                }
                                if (q == '"' && line[i] == '\\' && i + 1 < len) {
                                    i++;
                                }
                                mpsh_buf_push(&word, line[i++]);
                            }
                            if (!qclosed) {
                                syntax_err = "unterminated quoted string";
                                break;
                            }
                        } else if (line[i] == '$' && (isalpha((unsigned char)line[i + 1]) || line[i + 1] == '_')) {
                            size_t vs = i + 1, ve = vs;
                            while (isalnum((unsigned char)line[ve]) || line[ve] == '_') {
                                ve++;
                            }
                            mpsh_env_lookup_cstr(line + vs, ve - vs, &word);
                            i = ve;
                        } else {
                            mpsh_buf_push(&word, line[i++]);
                        }
                    }
                    if (syntax_err) {
                        free(key);
                        break;
                    }
                    /* If no command follows on line, treat KEY=VAL / $KEY=VAL as session env assignment */
                    size_t peek = i;
                    while (peek < len && (line[peek] == ' ' || line[peek] == '\t')) {
                        peek++;
                    }
                    if ((peek >= len || line[peek] == '#' || line[peek] == ';') && cur_stage->n_env == 0) {
                        mpsh_env_set_cstr(key, word.data ? word.data : "");
                        free(key);
                        continue;
                    }
                    stage_push_env(cur_stage, key, word.data ? word.data : "");
                    free(key);
                    continue;
                }
            }
        }

        /* Parse a word (handling quotes, raw strings r'...' / r"...", $VAR, escapes) */
        mpsh_buf_clear(&word);
        bool had_quotes = false;
        while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') {
            /* Stop at unquoted shell metacharacters ; | & < > */
            if (line[i] == ';' || line[i] == '|' || line[i] == '&' || line[i] == '<' || line[i] == '>') {
                break;
            }
            /* Subprocess ! bang raw-rest-of-command (Xonsh `echo!x + y` / `echo ! x + y`) */
            if (line[i] == '!' && cur_stage->argc >= 1 && word.len == 0) {
                i++;
                while (i < len && (line[i] == ' ' || line[i] == '\t')) {
                    i++;
                }
                size_t r_end = len;
                while (r_end > i && (line[r_end - 1] == ' ' || line[r_end - 1] == '\t' ||
                                     line[r_end - 1] == '\r' || line[r_end - 1] == '\n')) {
                    r_end--;
                }
                mpsh_buf_append(&word, line + i, r_end - i);
                had_quotes = true;
                i = len;
                break;
            }
            if ((line[i] == 'r' || line[i] == 'R') && (line[i + 1] == '\'' || line[i + 1] == '"') && word.len == 0) {
                had_quotes = true;
                char q = line[i + 1];
                i += 2;
                while (i < len && line[i] != q) {
                    mpsh_buf_push(&word, line[i++]);
                }
                if (i < len && line[i] == q) {
                    i++;
                } else {
                    syntax_err = "unterminated quoted string";
                    break;
                }
            } else if (line[i] == '\'' || line[i] == '"') {
                had_quotes = true;
                char q = line[i++];
                bool qclosed = false;
                while (i < len) {
                    if (line[i] == q) {
                        qclosed = true;
                        i++;
                        break;
                    }
                    if (line[i] == '\\' && i + 1 < len &&
                        (line[i + 1] == q || line[i + 1] == '\\' || (q == '"' && line[i + 1] == '$'))) {
                        i++;
                        mpsh_buf_push(&word, line[i++]);
                        continue;
                    }
                    /* Note: in Xonsh, "$HOME/hello" and '$foo' in subprocess mode expand $ENV unless r'$foo'!
                     * Look at test_subproc_raw_str_literal in test_parser.py line 3566! */
                    if (line[i] == '$' && (isalpha((unsigned char)line[i + 1]) || line[i + 1] == '_')) {
                        size_t vs = i + 1, ve = vs;
                        while (isalnum((unsigned char)line[ve]) || line[ve] == '_') {
                            ve++;
                        }
                        if (!mpsh_env_lookup_cstr(line + vs, ve - vs, &word)) {
                            mpsh_buf_append(&word, line + i, ve - i);
                        }
                        i = ve;
                        continue;
                    }
                    if (line[i] == '$' && line[i + 1] == '{' &&
                        (isalpha((unsigned char)line[i + 2]) || line[i + 2] == '_')) {
                        size_t vs = i + 2, ve = vs;
                        while (isalnum((unsigned char)line[ve]) || line[ve] == '_') {
                            ve++;
                        }
                        if (line[ve] == '}') {
                            if (!mpsh_env_lookup_cstr(line + vs, ve - vs, &word)) {
                                mpsh_buf_append(&word, line + i, (ve + 1) - i);
                            }
                            i = ve + 1;
                            continue;
                        }
                    }
                    mpsh_buf_push(&word, line[i++]);
                }
                if (!qclosed) {
                    syntax_err = "unterminated quoted string";
                    break;
                }
            } else if (line[i] == '\\' && i + 1 < len) {
                had_quotes = true;
                i++;
                mpsh_buf_push(&word, line[i++]);
            } else if (line[i] == '$' && (isalpha((unsigned char)line[i + 1]) || line[i + 1] == '_')) {
                size_t vs = i + 1, ve = vs;
                while (isalnum((unsigned char)line[ve]) || line[ve] == '_') {
                    ve++;
                }
                /* Per Xonsh env.rst: "In subprocess mode, referencing an undefined environment variable will produce an empty string." */
                mpsh_env_lookup_cstr(line + vs, ve - vs, &word);
                i = ve;
                had_quotes = true; /* Even if empty, produce '' arg if standalone */
            } else if (line[i] == '$' && line[i + 1] == '{') {
                const char *cl = strchr(line + i + 2, '}');
                if (cl) {
                    mpsh_env_lookup_cstr(line + i + 2, (size_t)(cl - (line + i + 2)), &word);
                    i = (size_t)(cl - line) + 1;
                    had_quotes = true;
                } else {
                    mpsh_buf_push(&word, line[i++]);
                }
            } else {
                mpsh_buf_push(&word, line[i++]);
                /* Handle inline !bang right after command token without space: `echo!x` */
                if (line[i] == '!' && (cur_stage->argc >= 1 || (cur_stage->argc == 0 && word.len > 0))) {
                    if (cur_stage->argc == 0) {
                        bool cl = false;
                        push_expanded_shell_word(cur_stage, word.data ? word.data : "", !had_quotes,
                                                 has_pending_redir, pending_redir_kind, &cl);
                        if (cl) {
                            has_pending_redir = false;
                        }
                        mpsh_buf_clear(&word);
                    }
                    i++;
                    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
                        i++;
                    }
                    size_t r_end = len;
                    while (r_end > i && (line[r_end - 1] == ' ' || line[r_end - 1] == '\t' ||
                                         line[r_end - 1] == '\r' || line[r_end - 1] == '\n')) {
                        r_end--;
                    }
                    mpsh_buf_append(&word, line + i, r_end - i);
                    had_quotes = true;
                    i = len;
                    break;
                }
            }
        }

        if (word.len > 0 || had_quotes) {
            bool cleared = false;
            push_expanded_shell_word(cur_stage, word.data ? word.data : "", !had_quotes,
                                     has_pending_redir, pending_redir_kind, &cleared);
            if (cleared) {
                has_pending_redir = false;
            }
        }
    }

    mpsh_buf_free(&word);

    if (!syntax_err && has_pending_redir) {
        syntax_err = "expected filename after redirection";
    }
    if (!syntax_err && chain.n_pipes > 0) {
        mpsh_pipeline_t *lp = &chain.pipes[chain.n_pipes - 1];
        if (lp->n_stages > 0) {
            mpsh_stage_t *ls = &lp->stages[lp->n_stages - 1];
            if ((lp->n_stages > 1 || (chain.n_pipes > 1 &&
                 (chain.pipes[chain.n_pipes - 2].next_conn == MPSH_CONN_AND ||
                  chain.pipes[chain.n_pipes - 2].next_conn == MPSH_CONN_OR))) &&
                ls->argc == 0 && ls->subshell_code == NULL && ls->n_redirs == 0) {
                syntax_err = "unexpected end of command";
            }
        }
    }
    if (syntax_err) {
        fprintf(stderr, "mpsh: syntax error: %s\n", syntax_err);
        chain_free(&chain);
        mp_obj_t err_pobj = mpsh_cmd_pipeline_new(
            0, 0, -1, -1, true, 2, NULL, 0, syntax_err, strlen(syntax_err),
            mp_obj_new_list(0, NULL), false);
        mpsh_rt_set_lastcmd(err_pobj);
        return 2;
    }

    mp_obj_t last_pobj = mp_const_none;
    bool raise_en = mpsh_env_get_bool(MP_QSTR_RAISE_SUBPROC_ERROR, false) ||
                    mpsh_env_get_bool(MP_QSTR_XONSH_SUBPROC_RAISE_ERROR, false);
    /* Still update @.lastcmd so @.lastcmd.rtn works after pure shell commands! */
    int rc = execute_chain(&chain, MPSH_SUBPROC_STATEMENT, false, &last_pobj);
    if (last_pobj != mp_const_none) {
        mpsh_rt_set_lastcmd(last_pobj);
    }
    chain_free(&chain);
    if (raise_en && rc != 0) {
        maybe_raise_subproc_error(rc, MPSH_SUBPROC_STATEMENT);
    }
    return rc;
}

/* ==========================================================================
 * Hybrid Python Spec Executor (__sh_cap, __sh_bang, __sh_hcap, __sh_uncap, __sh_inj, __sh_exec)
 * ========================================================================== */

static void convert_scalar_to_cstr(mp_obj_t val, mpsh_buf_t *out) {
    if (mp_obj_is_str(val) || mp_obj_is_type(val, &mp_type_bytes)) {
        size_t slen = 0;
        const char *s = mp_obj_str_get_data(val, &slen);
        mpsh_buf_append(out, s, slen);
        return;
    }
    vstr_t vstr;
    mp_print_t print;
    vstr_init_print(&vstr, 32, &print);
    mp_obj_print_helper(&print, val, PRINT_STR);
    mpsh_buf_append(out, vstr.buf, vstr.len);
    vstr_clear(&vstr);
}

static bool is_spliceable_iterable(mp_obj_t val) {
    if (mp_obj_is_str(val) || mp_obj_is_type(val, &mp_type_bytes) ||
        mp_obj_is_dict_or_ordereddict(val) || mp_obj_is_type(val, &mpsh_posix_path_type)) {
        return false;
    }
    if (mp_obj_is_type(val, &mp_type_list) || mp_obj_is_type(val, &mp_type_tuple) ||
        mp_obj_is_type(val, &mpsh_xonsh_list_type) || mp_obj_is_type(val, &mp_type_set)) {
        return true;
    }
    /* Check if generator or custom iterable via getiter slot */
    if (mp_obj_is_obj(val)) {
        const mp_obj_type_t *t = mp_obj_get_type(val);
        if (t->flags & MP_TYPE_FLAG_INSTANCE_TYPE) {
            mp_obj_t dest[2] = { MP_OBJ_NULL, MP_OBJ_NULL };
            mp_load_method_maybe(val, MP_QSTR___iter__, dest);
            return dest[0] != MP_OBJ_NULL;
        }
        if (MP_OBJ_TYPE_HAS_SLOT(t, iter)) {
            return true;
        }
    }
    return false;
}

/* Expand a single part into a list of 1 or more C strings (for outer-product concatenation) */
static void part_to_strings(mp_obj_t part, char ***out_strs, size_t *out_n) {
    mp_obj_t inner = part;
    mpsh_unwrap_at_box(part, &inner);

    if (is_spliceable_iterable(inner)) {
        char **arr = NULL;
        size_t n = 0, cap = 0;
        mp_obj_iter_buf_t iter_buf;
        mp_obj_t iter = mp_getiter(inner, &iter_buf);
        mp_obj_t item;
        mpsh_buf_t b;
        mpsh_buf_init(&b);
        while ((item = mp_iternext(iter)) != MP_OBJ_STOP_ITERATION) {
            mpsh_buf_clear(&b);
            convert_scalar_to_cstr(item, &b);
            if (n + 1 > cap) {
                cap = cap ? cap * 2 : 8;
                arr = realloc(arr, cap * sizeof(char *));
            }
            arr[n++] = strdup(b.data ? b.data : "");
        }
        mpsh_buf_free(&b);
        *out_strs = arr;
        *out_n = n;
        return;
    }

    mpsh_buf_t b;
    mpsh_buf_init(&b);
    convert_scalar_to_cstr(inner, &b);
    char **arr = malloc(sizeof(char *));
    arr[0] = strdup(b.data ? b.data : "");
    mpsh_buf_free(&b);
    *out_strs = arr;
    *out_n = 1;
}

mp_obj_t mpsh_exec_subproc_spec(mp_obj_t spec, mpsh_subproc_mode_t mode) {
    size_t n_items = 0;
    mp_obj_t *items = NULL;
    mp_obj_get_array(spec, &n_items, &items);

    mpsh_chain_t chain = {0};
    mpsh_pipeline_t *cur_pipe = chain_add_pipeline(&chain);
    mpsh_stage_t *cur_stage = pipeline_add_stage(cur_pipe);
    bool has_pending_redir = false;
    mpsh_redir_kind_t pending_redir_kind = MPSH_REDIR_OUT_TRUNC;
    const char *syntax_err = NULL;

    for (size_t i = 0; i < n_items && !syntax_err; i++) {
        mp_obj_t it = items[i];

        /* 1. Tuple item: either (None, op_str[, extra]) control op OR (True, glob_word) */
        if (mp_obj_is_type(it, &mp_type_tuple)) {
            size_t tlen = 0;
            mp_obj_t *titems = NULL;
            mp_obj_tuple_get(it, &tlen, &titems);
            if (tlen >= 2 && titems[0] == mp_const_none) {
                const char *op = mp_obj_str_get_str(titems[1]);
                if (has_pending_redir) {
                    syntax_err = "expected filename after redirection";
                    break;
                }
                if (strcmp(op, "|") == 0) {
                    if (cur_stage->argc == 0 && cur_stage->subshell_code == NULL &&
                        cur_stage->callable_alias == MP_OBJ_NULL && cur_stage->n_redirs == 0) {
                        syntax_err = "unexpected token '|'";
                        break;
                    }
                    cur_stage = pipeline_add_stage(cur_pipe);
                } else if (strcmp(op, "&&") == 0) {
                    if (cur_stage->argc == 0 && cur_stage->subshell_code == NULL &&
                        cur_stage->callable_alias == MP_OBJ_NULL && cur_stage->n_redirs == 0) {
                        syntax_err = "unexpected token '&&'";
                        break;
                    }
                    cur_pipe->next_conn = MPSH_CONN_AND;
                    cur_pipe = chain_add_pipeline(&chain);
                    cur_stage = pipeline_add_stage(cur_pipe);
                } else if (strcmp(op, "||") == 0) {
                    if (cur_stage->argc == 0 && cur_stage->subshell_code == NULL &&
                        cur_stage->callable_alias == MP_OBJ_NULL && cur_stage->n_redirs == 0) {
                        syntax_err = "unexpected token '||'";
                        break;
                    }
                    cur_pipe->next_conn = MPSH_CONN_OR;
                    cur_pipe = chain_add_pipeline(&chain);
                    cur_stage = pipeline_add_stage(cur_pipe);
                } else if (strcmp(op, ";") == 0) {
                    if (i + 1 < n_items) {
                        cur_pipe->next_conn = MPSH_CONN_SEMI;
                        cur_pipe = chain_add_pipeline(&chain);
                        cur_stage = pipeline_add_stage(cur_pipe);
                    }
                } else if (strcmp(op, "&") == 0) {
                    cur_pipe->background = true;
                    if (i + 1 < n_items) {
                        cur_pipe->next_conn = MPSH_CONN_SEMI;
                        cur_pipe = chain_add_pipeline(&chain);
                        cur_stage = pipeline_add_stage(cur_pipe);
                    }
                } else if (strcmp(op, "SUBSHELL") == 0 && tlen >= 3) {
                    cur_stage->subshell_code = strdup(mp_obj_str_get_str(titems[2]));
                } else if (strcmp(op, "ENV") == 0 && tlen >= 4) {
                    const char *k = mp_obj_str_get_str(titems[2]);
                    mp_obj_t vobj = titems[3];
                    if (vobj == mpsh_get_delete_var_sentinel()) {
                        stage_push_env(cur_stage, k, NULL);
                    } else {
                        mpsh_buf_t vb;
                        mpsh_buf_init(&vb);
                        convert_scalar_to_cstr(vobj, &vb);
                        stage_push_env(cur_stage, k, vb.data ? vb.data : "");
                        mpsh_buf_free(&vb);
                    }
                } else {
                    mpsh_redir_kind_t rkind = MPSH_REDIR_OUT_TRUNC;
                    bool needs_target = false, pipe_err = false, pipe_all = false;
                    if (classify_redir_op(op, &rkind, &needs_target, &pipe_err, &pipe_all)) {
                        if (pipe_err) {
                            cur_stage->pipe_stderr = true;
                        } else if (pipe_all) {
                            cur_stage->pipe_all = true;
                        } else if (!needs_target) {
                            stage_push_redir(cur_stage, rkind, NULL);
                        } else {
                            has_pending_redir = true;
                            pending_redir_kind = rkind;
                        }
                    }
                }
                continue;
            }
            if (tlen == 2 && titems[0] == mp_const_true && mp_obj_is_str(titems[1])) {
                /* Unquoted shell word: apply tilde + glob expansion */
                bool cleared = false;
                push_expanded_shell_word(cur_stage, mp_obj_str_get_str(titems[1]), true,
                                         has_pending_redir, pending_redir_kind, &cleared);
                if (cleared) {
                    has_pending_redir = false;
                }
                continue;
            }
        }

        /* 2. Standalone @(expr) box (or XonshList from backtick glob!) */
        mp_obj_t at_val = MP_OBJ_NULL;
        if (mpsh_unwrap_at_box(it, &at_val) || mp_obj_is_type(it, &mpsh_xonsh_list_type)) {
            if (at_val == MP_OBJ_NULL) {
                at_val = it;
            }
            if (at_val == mp_const_none) {
                /* @(None) in Xonsh splices 0 arguments */
                continue;
            }
            if (!has_pending_redir && cur_stage->argc == 0 && cur_stage->callable_alias == MP_OBJ_NULL &&
                mp_obj_is_callable(at_val)) {
                cur_stage->callable_alias = at_val;
                continue;
            }
            if (is_spliceable_iterable(at_val)) {
                mp_obj_iter_buf_t iter_buf;
                mp_obj_t iter = mp_getiter(at_val, &iter_buf);
                mp_obj_t elem;
                mpsh_buf_t eb;
                mpsh_buf_init(&eb);
                while ((elem = mp_iternext(iter)) != MP_OBJ_STOP_ITERATION) {
                    mpsh_buf_clear(&eb);
                    convert_scalar_to_cstr(elem, &eb);
                    if (has_pending_redir) {
                        stage_push_redir(cur_stage, pending_redir_kind, eb.data ? eb.data : "");
                        has_pending_redir = false;
                    } else {
                        stage_push_arg(cur_stage, eb.data ? eb.data : "");
                    }
                }
                mpsh_buf_free(&eb);
                continue;
            }
            mpsh_buf_t sb;
            mpsh_buf_init(&sb);
            convert_scalar_to_cstr(at_val, &sb);
            if (has_pending_redir) {
                stage_push_redir(cur_stage, pending_redir_kind, sb.data ? sb.data : "");
                has_pending_redir = false;
            } else {
                stage_push_arg(cur_stage, sb.data ? sb.data : "");
            }
            mpsh_buf_free(&sb);
            continue;
        }

        /* 3. List of adjacent parts `[part1, part2, ...]` -> outer-product concatenation! */
        if (mp_obj_is_type(it, &mp_type_list)) {
            size_t plen = 0;
            mp_obj_t *pitems = NULL;
            mp_obj_list_get(it, &plen, &pitems);
            if (plen == 0) {
                continue;
            }
            char **acc = malloc(sizeof(char *));
            acc[0] = strdup("");
            size_t n_acc = 1;

            for (size_t p = 0; p < plen; p++) {
                char **pstrs = NULL;
                size_t np = 0;
                part_to_strings(pitems[p], &pstrs, &np);
                if (np == 0) {
                    for (size_t a = 0; a < n_acc; a++) {
                        free(acc[a]);
                    }
                    free(acc);
                    acc = NULL;
                    n_acc = 0;
                    free(pstrs);
                    break;
                }
                size_t next_n = n_acc * np;
                char **next_acc = malloc(next_n * sizeof(char *));
                size_t idx = 0;
                for (size_t a = 0; a < n_acc; a++) {
                    for (size_t b = 0; b < np; b++) {
                        mpsh_buf_t cb;
                        mpsh_buf_init(&cb);
                        mpsh_buf_puts(&cb, acc[a]);
                        mpsh_buf_puts(&cb, pstrs[b]);
                        next_acc[idx++] = strdup(cb.data ? cb.data : "");
                        mpsh_buf_free(&cb);
                    }
                }
                for (size_t a = 0; a < n_acc; a++) {
                    free(acc[a]);
                }
                free(acc);
                for (size_t b = 0; b < np; b++) {
                    free(pstrs[b]);
                }
                free(pstrs);
                acc = next_acc;
                n_acc = next_n;
            }

            for (size_t a = 0; a < n_acc; a++) {
                mpsh_buf_t exp;
                mpsh_buf_init(&exp);
                mpsh_expand_tilde(acc[a], &exp);
                if (has_pending_redir) {
                    stage_push_redir(cur_stage, pending_redir_kind, exp.data ? exp.data : "");
                    has_pending_redir = false;
                } else {
                    stage_push_arg(cur_stage, exp.data ? exp.data : "");
                }
                mpsh_buf_free(&exp);
                free(acc[a]);
            }
            free(acc);
            continue;
        }

        /* 4. Quoted / literal string item */
        mpsh_buf_t sb;
        mpsh_buf_init(&sb);
        convert_scalar_to_cstr(it, &sb);
        if (has_pending_redir) {
            stage_push_redir(cur_stage, pending_redir_kind, sb.data ? sb.data : "");
            has_pending_redir = false;
        } else {
            stage_push_arg(cur_stage, sb.data ? sb.data : "");
        }
        mpsh_buf_free(&sb);
    }

    if (!syntax_err && has_pending_redir) {
        syntax_err = "expected filename after redirection";
    }
    if (!syntax_err && chain.n_pipes > 0) {
        mpsh_pipeline_t *lp = &chain.pipes[chain.n_pipes - 1];
        if (lp->n_stages > 0) {
            mpsh_stage_t *ls = &lp->stages[lp->n_stages - 1];
            if ((lp->n_stages > 1 || (chain.n_pipes > 1 &&
                 (chain.pipes[chain.n_pipes - 2].next_conn == MPSH_CONN_AND ||
                  chain.pipes[chain.n_pipes - 2].next_conn == MPSH_CONN_OR))) &&
                ls->argc == 0 && ls->subshell_code == NULL &&
                ls->callable_alias == MP_OBJ_NULL && ls->n_redirs == 0) {
                syntax_err = "unexpected end of command";
            }
        }
    }

    mp_obj_t pobj = mp_const_none;
    int rc = 0;
    if (syntax_err) {
        chain_free(&chain);
        char emsg[128];
        int elen = snprintf(emsg, sizeof(emsg), "mpsh: syntax error: %s\n", syntax_err);
        if (mode != MPSH_SUBPROC_CAPTURE_OBJ) {
            fprintf(stderr, "%s", emsg);
        }
        rc = 2;
        pobj = mpsh_cmd_pipeline_new(
            0, 0, -1, -1, true, 2, NULL, 0,
            emsg, elen > 0 ? (size_t)elen : 0,
            mp_obj_new_list(0, NULL), mode == MPSH_SUBPROC_CAPTURE_OBJ);
    } else {
        rc = execute_chain(&chain, mode, false, &pobj);
        chain_free(&chain);
    }

    if (mode == MPSH_SUBPROC_STATEMENT || mode == MPSH_SUBPROC_HIDDEN_OBJ) {
        if (pobj != mp_const_none) {
            mpsh_rt_set_lastcmd(pobj);
        }
    }
    maybe_raise_subproc_error(rc, mode);

    switch (mode) {
        case MPSH_SUBPROC_CAPTURE_STR: {
            if (pobj != mp_const_none && mp_obj_is_type(pobj, &mpsh_cmd_pipeline_type)) {
                mpsh_cmd_pipeline_obj_t *cp = MP_OBJ_TO_PTR(pobj);
                mpsh_cmd_pipeline_wait(cp);
                return mpsh_format_captured_stdout(cp->raw_out_buf.data, cp->raw_out_buf.len, NULL);
            }
            return MP_OBJ_NEW_QSTR(MP_QSTR_);
        }
        case MPSH_SUBPROC_INJECT: {
            mp_obj_t list = mp_obj_new_list(0, NULL);
            if (pobj != mp_const_none && mp_obj_is_type(pobj, &mpsh_cmd_pipeline_type)) {
                mpsh_cmd_pipeline_obj_t *cp = MP_OBJ_TO_PTR(pobj);
                mpsh_cmd_pipeline_wait(cp);
                char **toks = NULL;
                size_t n_toks = 0;
                mpsh_shell_split(cp->raw_out_buf.data ? cp->raw_out_buf.data : "",
                                 cp->raw_out_buf.len, &toks, &n_toks);
                for (size_t k = 0; k < n_toks; k++) {
                    mp_obj_list_append(list, mp_obj_new_str_from_cstr(toks[k]));
                    free(toks[k]);
                }
                free(toks);
            }
            return list;
        }
        case MPSH_SUBPROC_CAPTURE_OBJ:
        case MPSH_SUBPROC_HIDDEN_OBJ:
            return pobj;
        case MPSH_SUBPROC_UNCAPTURED:
        case MPSH_SUBPROC_STATEMENT:
        default:
            return mp_const_none;
    }
}
