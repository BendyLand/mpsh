#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef _WIN32
#include <poll.h>
#include <sys/wait.h>
#endif

#include "mpsh.h"

static void sb_dprintf(int fd, const char *fmt, ...) {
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

/* ==========================================================================
 * BashCallable MicroPython Object (wraps imported Bash functions & complex aliases)
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
    bool is_func;               /* true = bash function, false = complex bash alias */
    mp_obj_t name;              /* str: function or alias name */
    mp_obj_t cmd_or_funcs;      /* str: declare -f blob (for func) or raw cmd (for alias) */
    mp_obj_t extra_funcs;       /* str: declare -f blob available to complex aliases */
    mp_obj_t aliases_prelude;   /* str: alias definitions prelude for expand_aliases */
} mpsh_bash_callable_obj_t;

static void bash_callable_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    (void)kind;
    mpsh_bash_callable_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_printf(print, "<Bash%s '%s'>",
              self->is_func ? "Function" : "Alias",
              mp_obj_str_get_str(self->name));
}

static bool is_ignored_bash_env_key(const char *k, size_t klen) {
    static const char *const exact[] = {
        "PWD", "OLDPWD", "SHLVL", "_", "PS1", "PS2", "PS3", "PS4",
        "PROMPT_COMMAND", "HISTFILE", "HISTSIZE", "HISTFILESIZE", "HISTCMD",
        "HISTCONTROL", "SHELLOPTS", "BASHOPTS", "EUID", "UID", "PPID",
        "RANDOM", "SECONDS", "LINENO", "COLUMNS", "LINES", "COMP_WORDBREAKS",
        "BASH", "BASHPID", "__MPSH_SYNC_FD", "__MPSH_TARGET", "__MPSH_SKIP_COMP", NULL
    };
    for (size_t i = 0; exact[i]; i++) {
        if (strlen(exact[i]) == klen && memcmp(exact[i], k, klen) == 0) {
            return true;
        }
    }
    if ((klen >= 5 && memcmp(k, "BASH_", 5) == 0) ||
        (klen >= 5 && memcmp(k, "EPOCH", 5) == 0)) {
        return true;
    }
    return false;
}

static bool is_path_like_key(const char *k, size_t klen) {
    return (klen >= 4 && (memcmp(k + klen - 4, "PATH", 4) == 0 ||
                          memcmp(k + klen - 4, "DIRS", 4) == 0));
}

static bool resolve_bash_binary(char *out_path, size_t out_sz) {
    if (mpsh_resolve_executable("bash", out_path, out_sz)) {
        return true;
    }
#ifdef _WIN32
    static const char *const win_candidates[] = {
        "C:/Program Files/Git/bin/bash.exe",
        "C:/Program Files/Git/usr/bin/bash.exe",
        "C:/msys64/usr/bin/bash.exe",
        NULL
    };
    for (size_t i = 0; win_candidates[i]; i++) {
        struct stat st;
        if (stat(win_candidates[i], &st) == 0 && !S_ISDIR(st.st_mode)) {
            snprintf(out_path, out_sz, "%s", win_candidates[i]);
            return true;
        }
    }
    out_path[0] = '\0';
    return false;
#else
    if (access("/bin/bash", X_OK) == 0) {
        snprintf(out_path, out_sz, "/bin/bash");
        return true;
    }
    if (access("/usr/bin/bash", X_OK) == 0) {
        snprintf(out_path, out_sz, "/usr/bin/bash");
        return true;
    }
    snprintf(out_path, out_sz, "/bin/bash");
    return true;
#endif
}

#ifdef _WIN32
static void win32_append_quoted_arg(mpsh_buf_t *cmd, const char *arg) {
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

static char *win32_build_env_block(char **envp) {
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

static bool win32_run_bash(const char *bash_bin, char **bargv, char **envp,
                           const char *stdin_data, size_t stdin_len, bool has_stdin_data,
                           bool capture_stdio, mpsh_buf_t *out_buf, mpsh_buf_t *err_buf,
                           int *out_rc) {
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    HANDLE hInRd = INVALID_HANDLE_VALUE, hInWr = INVALID_HANDLE_VALUE;
    HANDLE hOutRd = INVALID_HANDLE_VALUE, hOutWr = INVALID_HANDLE_VALUE;
    HANDLE hErrRd = INVALID_HANDLE_VALUE, hErrWr = INVALID_HANDLE_VALUE;
    HANDLE hNullIn = INVALID_HANDLE_VALUE;

    if (has_stdin_data) {
        if (!CreatePipe(&hInRd, &hInWr, &sa, 0)) return false;
        SetHandleInformation(hInWr, HANDLE_FLAG_INHERIT, 0);
    } else if (capture_stdio) {
        hNullIn = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    }
    if (capture_stdio) {
        if (!CreatePipe(&hOutRd, &hOutWr, &sa, 0) || !CreatePipe(&hErrRd, &hErrWr, &sa, 0)) {
            if (hInRd != INVALID_HANDLE_VALUE) CloseHandle(hInRd);
            if (hInWr != INVALID_HANDLE_VALUE) CloseHandle(hInWr);
            if (hNullIn != INVALID_HANDLE_VALUE) CloseHandle(hNullIn);
            if (hOutRd != INVALID_HANDLE_VALUE) CloseHandle(hOutRd);
            if (hOutWr != INVALID_HANDLE_VALUE) CloseHandle(hOutWr);
            return false;
        }
        SetHandleInformation(hOutRd, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(hErrRd, HANDLE_FLAG_INHERIT, 0);
    }

    mpsh_buf_t cmdline;
    mpsh_buf_init(&cmdline);
    for (size_t i = 0; bargv[i]; i++) {
        if (i > 0) mpsh_buf_push(&cmdline, ' ');
        win32_append_quoted_arg(&cmdline, bargv[i]);
    }
    char *env_block = win32_build_env_block(envp);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = has_stdin_data ? hInRd : (capture_stdio ? hNullIn : GetStdHandle(STD_INPUT_HANDLE));
    si.hStdOutput = capture_stdio ? hOutWr : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = capture_stdio ? hErrWr : GetStdHandle(STD_ERROR_HANDLE);

    BOOL ok = CreateProcessA(bash_bin, cmdline.data, NULL, NULL, TRUE, 0, env_block, NULL, &si, &pi);
    mpsh_buf_free(&cmdline);
    free(env_block);

    if (hInRd != INVALID_HANDLE_VALUE) CloseHandle(hInRd);
    if (hNullIn != INVALID_HANDLE_VALUE) CloseHandle(hNullIn);
    if (hOutWr != INVALID_HANDLE_VALUE) CloseHandle(hOutWr);
    if (hErrWr != INVALID_HANDLE_VALUE) CloseHandle(hErrWr);

    if (!ok) {
        if (hInWr != INVALID_HANDLE_VALUE) CloseHandle(hInWr);
        if (hOutRd != INVALID_HANDLE_VALUE) CloseHandle(hOutRd);
        if (hErrRd != INVALID_HANDLE_VALUE) CloseHandle(hErrRd);
        return false;
    }

    if (hInWr != INVALID_HANDLE_VALUE) {
        size_t off = 0;
        while (off < stdin_len) {
            DWORD chunk = (stdin_len - off) > 65536 ? 65536 : (DWORD)(stdin_len - off);
            DWORD written = 0;
            if (!WriteFile(hInWr, stdin_data + off, chunk, &written, NULL) || written == 0) break;
            off += written;
        }
        CloseHandle(hInWr);
    }

    if (capture_stdio) {
        bool open_o = true, open_e = true;
        char tmp[4096];
        while (open_o || open_e) {
            bool progressed = false;
            if (open_o) {
                DWORD avail = 0;
                if (!PeekNamedPipe(hOutRd, NULL, 0, NULL, &avail, NULL)) {
                    open_o = false;
                } else if (avail > 0) {
                    DWORD nr = 0;
                    if (ReadFile(hOutRd, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &nr, NULL) && nr > 0) {
                        if (out_buf) mpsh_buf_append(out_buf, tmp, nr);
                        progressed = true;
                    } else {
                        open_o = false;
                    }
                }
            }
            if (open_e) {
                DWORD avail = 0;
                if (!PeekNamedPipe(hErrRd, NULL, 0, NULL, &avail, NULL)) {
                    open_e = false;
                } else if (avail > 0) {
                    DWORD nr = 0;
                    if (ReadFile(hErrRd, tmp, avail < sizeof(tmp) ? avail : sizeof(tmp), &nr, NULL) && nr > 0) {
                        if (err_buf) mpsh_buf_append(err_buf, tmp, nr);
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
        CloseHandle(hOutRd);
        CloseHandle(hErrRd);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (out_rc) *out_rc = (int)code;
    return true;
}
#else
/* Read all bytes from two fds concurrently until both hit EOF */
static void drain_two_fds(int fd1, mpsh_buf_t *b1, int fd2, mpsh_buf_t *b2) {
    bool open1 = (fd1 >= 0);
    bool open2 = (fd2 >= 0);
    while (open1 || open2) {
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        if (open1) {
            pfds[nfds].fd = fd1;
            pfds[nfds].events = POLLIN | POLLHUP;
            nfds++;
        }
        if (open2) {
            pfds[nfds].fd = fd2;
            pfds[nfds].events = POLLIN | POLLHUP;
            nfds++;
        }
        int pr = poll(pfds, nfds, 100);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        char tmp[4096];
        for (nfds_t i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            ssize_t n = read(pfds[i].fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (pfds[i].fd == fd1 && b1) {
                    mpsh_buf_append(b1, tmp, (size_t)n);
                } else if (pfds[i].fd == fd2 && b2) {
                    mpsh_buf_append(b2, tmp, (size_t)n);
                }
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                close(pfds[i].fd);
                if (pfds[i].fd == fd1) open1 = false;
                if (pfds[i].fd == fd2) open2 = false;
            }
        }
    }
}
#endif

/* Sync PWD and any exported/unset env deltas emitted on sync_pipe back into mpsh! */
static void apply_post_call_sync(char **pre_envp, const char *sync_data, size_t sync_len) {
    if (!sync_data || sync_len == 0) {
        return;
    }
    /* First NUL-terminated string is post-call $PWD */
    const char *nul0 = memchr(sync_data, '\0', sync_len);
    if (!nul0) {
        return;
    }
    size_t pwd_len = (size_t)(nul0 - sync_data);
    if (pwd_len > 0 && pwd_len < PATH_MAX) {
        char new_pwd[PATH_MAX];
        memcpy(new_pwd, sync_data, pwd_len);
        new_pwd[pwd_len] = '\0';
        char cur_pwd[PATH_MAX];
        if (!getcwd(cur_pwd, sizeof(cur_pwd))) {
            cur_pwd[0] = '\0';
        }
        if (strcmp(new_pwd, cur_pwd) != 0 && chdir(new_pwd) == 0) {
            if (cur_pwd[0]) {
                mpsh_env_set_cstr("OLDPWD", cur_pwd);
            }
            char resolved_pwd[PATH_MAX];
            if (getcwd(resolved_pwd, sizeof(resolved_pwd))) {
                mpsh_env_set_cstr("PWD", resolved_pwd);
                mpsh_notify_chdir(resolved_pwd);
            } else {
                mpsh_env_set_cstr("PWD", new_pwd);
                mpsh_notify_chdir(new_pwd);
            }
        }
    }

    /* Remaining NUL-separated entries are `env -0` KEY=VAL pairs */
    size_t pos = pwd_len + 1;
    while (pos < sync_len) {
        const char *rem = sync_data + pos;
        size_t rem_len = sync_len - pos;
        const char *nul = memchr(rem, '\0', rem_len);
        size_t elen = nul ? (size_t)(nul - rem) : rem_len;
        pos += elen + (nul ? 1 : 0);
        if (elen == 0) {
            continue;
        }
        const char *eq = memchr(rem, '=', elen);
        if (!eq) {
            continue;
        }
        size_t klen = (size_t)(eq - rem);
        if (klen == 0 || is_ignored_bash_env_key(rem, klen)) {
            continue;
        }
        const char *val = eq + 1;
        size_t vlen = elen - klen - 1;

        /* Compare against pre_envp to see if added or modified by the function */
        bool same_as_pre = false;
        if (pre_envp) {
            for (size_t i = 0; pre_envp[i]; i++) {
                if (strncmp(pre_envp[i], rem, klen) == 0 && pre_envp[i][klen] == '=') {
                    const char *pv = pre_envp[i] + klen + 1;
                    if (strlen(pv) == vlen && memcmp(pv, val, vlen) == 0) {
                        same_as_pre = true;
                    }
                    break;
                }
            }
        }
        if (!same_as_pre) {
            char *k_cstr = strndup(rem, klen);
            char *v_cstr = strndup(val, vlen);
            mpsh_env_set_cstr(k_cstr, v_cstr);
            free(k_cstr);
            free(v_cstr);
        }
    }
}

static mp_obj_t bash_callable_call(mp_obj_t self_in, size_t n_args, size_t n_kw, const mp_obj_t *args) {
    (void)n_kw;
    mpsh_bash_callable_obj_t *self = MP_OBJ_TO_PTR(self_in);

    size_t call_argc = 0;
    mp_obj_t *call_items = NULL;
    if (n_args >= 1 && (mp_obj_is_type(args[0], &mp_type_list) || mp_obj_is_type(args[0], &mp_type_tuple))) {
        mp_obj_get_array(args[0], &call_argc, &call_items);
    }

    bool has_piped_str_stdin = (n_args >= 2 && args[1] != mp_const_none && mp_obj_is_str(args[1]));
    size_t stdin_len = 0;
    const char *stdin_data = has_piped_str_stdin ? mp_obj_str_get_data(args[1], &stdin_len) : NULL;

    char bash_bin[PATH_MAX];
    if (!resolve_bash_binary(bash_bin, sizeof(bash_bin))) {
        mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("bash executable not found"));
    }

    /* Build wrapper script */
    mpsh_buf_t script;
    mpsh_buf_init(&script);
    /* Suppress zoxide's PROMPT_COMMAND doctor false-positive inside ephemeral subshells
     * (mpsh natively runs `zoxide add` on directory changes when zoxide is active) */
    mpsh_buf_puts(&script, ": \"${_ZO_DOCTOR:=0}\"\nshopt -s expand_aliases\n");
    const char *al_pre = mp_obj_str_get_str(self->aliases_prelude);
    if (al_pre[0]) {
        mpsh_buf_puts(&script, al_pre);
        mpsh_buf_push(&script, '\n');
    }
    if (self->is_func) {
        mpsh_buf_puts(&script, mp_obj_str_get_str(self->cmd_or_funcs));
        mpsh_buf_printf(&script, "\n%s \"$@\"\n", mp_obj_str_get_str(self->name));
    } else {
        const char *ef = mp_obj_str_get_str(self->extra_funcs);
        if (ef[0]) {
            mpsh_buf_puts(&script, ef);
            mpsh_buf_push(&script, '\n');
        }
        if (call_argc > 0) {
            mpsh_buf_printf(&script, "%s \"$@\"\n", mp_obj_str_get_str(self->cmd_or_funcs));
        } else {
            mpsh_buf_printf(&script, "%s\n", mp_obj_str_get_str(self->cmd_or_funcs));
        }
    }

#ifdef _WIN32
    mpsh_buf_puts(&script,
        "__mpsh_rc=$?\n"
        "if [ -n \"$__MPSH_SYNC_FILE\" ]; then\n"
        "  printf '%s\\0' \"$PWD\" >\"$__MPSH_SYNC_FILE\" 2>/dev/null\n"
        "  env -0 >>\"$__MPSH_SYNC_FILE\" 2>/dev/null\n"
        "fi\n"
        "exit $__mpsh_rc\n");

    char tmp_dir[MAX_PATH];
    DWORD tlen = GetTempPathA(sizeof(tmp_dir), tmp_dir);
    if (tlen == 0 || tlen >= sizeof(tmp_dir)) snprintf(tmp_dir, sizeof(tmp_dir), ".");
    char sync_file[PATH_MAX];
    snprintf(sync_file, sizeof(sync_file), "%smpsh_sync_%lu_%lu.tmp",
             tmp_dir, (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount());
    for (char *p = sync_file; *p; p++) {
        if (*p == '\\') *p = '/';
    }

    mpsh_env_kv_t sync_kv = { .key = "__MPSH_SYNC_FILE", .val = sync_file };
    char **child_envp = mpsh_env_build_envp(&sync_kv, 1);

    char **bargv = calloc(call_argc + 7, sizeof(char *));
    bargv[0] = bash_bin;
    bargv[1] = "--norc";
    bargv[2] = "--noprofile";
    bargv[3] = "-c";
    bargv[4] = script.data;
    bargv[5] = (char *)mp_obj_str_get_str(self->name);
    for (size_t i = 0; i < call_argc; i++) {
        bargv[6 + i] = (char *)mp_obj_str_get_str(call_items[i]);
    }
    bargv[6 + call_argc] = NULL;

    fflush(stdout);
    fflush(stderr);
    int rc = 1;
    bool ok = win32_run_bash(bash_bin, bargv, child_envp, stdin_data, stdin_len, has_piped_str_stdin,
                             false, NULL, NULL, &rc);
    free(bargv);
    mpsh_buf_free(&script);
    if (!ok) {
        mpsh_env_free_envp(child_envp);
        unlink(sync_file);
        mp_raise_OSError(ENOENT);
    }

    mpsh_buf_t sync_buf;
    mpsh_buf_init(&sync_buf);
    FILE *sf = fopen(sync_file, "rb");
    if (sf) {
        char tmp[4096];
        size_t nr;
        while ((nr = fread(tmp, 1, sizeof(tmp), sf)) > 0) {
            mpsh_buf_append(&sync_buf, tmp, nr);
        }
        fclose(sf);
    }
    unlink(sync_file);
    apply_post_call_sync(child_envp, sync_buf.data, sync_buf.len);
    mpsh_buf_free(&sync_buf);
    mpsh_env_free_envp(child_envp);
    return MP_OBJ_NEW_SMALL_INT(rc);
#else
    int in_pipe[2] = {-1, -1};
    if (has_piped_str_stdin && pipe(in_pipe) < 0) {
        mpsh_buf_free(&script);
        mp_raise_OSError(errno);
    }

    int sync_pipe[2] = {-1, -1};
    if (pipe(sync_pipe) < 0) {
        if (in_pipe[0] >= 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        mpsh_buf_free(&script);
        mp_raise_OSError(errno);
    }

    mpsh_buf_puts(&script,
        "__mpsh_rc=$?\n"
        "if [ -n \"$__MPSH_SYNC_FD\" ]; then\n"
        "  printf '%s\\0' \"$PWD\" >&\"$__MPSH_SYNC_FD\" 2>/dev/null\n"
        "  env -0 >&\"$__MPSH_SYNC_FD\" 2>/dev/null\n"
        "fi\n"
        "exit $__mpsh_rc\n");

    char fd_str[32];
    snprintf(fd_str, sizeof(fd_str), "%d", sync_pipe[1]);
    mpsh_env_kv_t sync_kv = { .key = "__MPSH_SYNC_FD", .val = fd_str };
    char **child_envp = mpsh_env_build_envp(&sync_kv, 1);

    /* argv: [bash, --norc, --noprofile, -c, script, bash_name, arg1, arg2, ..., NULL] */
    char **bargv = calloc(call_argc + 7, sizeof(char *));
    bargv[0] = bash_bin;
    bargv[1] = "--norc";
    bargv[2] = "--noprofile";
    bargv[3] = "-c";
    bargv[4] = script.data;
    bargv[5] = (char *)mp_obj_str_get_str(self->name);
    for (size_t i = 0; i < call_argc; i++) {
        bargv[6 + i] = (char *)mp_obj_str_get_str(call_items[i]);
    }
    bargv[6 + call_argc] = NULL;

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        free(bargv);
        mpsh_buf_free(&script);
        mpsh_env_free_envp(child_envp);
        close(sync_pipe[0]);
        close(sync_pipe[1]);
        if (in_pipe[0] >= 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        mp_raise_OSError(err);
    }

    if (pid == 0) {
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        close(sync_pipe[0]);
        if (in_pipe[0] >= 0) {
            close(in_pipe[1]);
            if (in_pipe[0] != STDIN_FILENO) {
                dup2(in_pipe[0], STDIN_FILENO);
                close(in_pipe[0]);
            }
        }
        execve(bash_bin, bargv, child_envp);
        fprintf(stderr, "mpsh: failed to exec %s: %s\n", bash_bin, strerror(errno));
        _exit(127);
    }

    /* Parent */
    free(bargv);
    mpsh_buf_free(&script);
    close(sync_pipe[1]);

    if (in_pipe[1] >= 0) {
        close(in_pipe[0]);
        size_t off = 0;
        while (off < stdin_len) {
            ssize_t w = write(in_pipe[1], stdin_data + off, stdin_len - off);
            if (w > 0) {
                off += (size_t)w;
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(in_pipe[1]);
    }

    mpsh_buf_t sync_buf;
    mpsh_buf_init(&sync_buf);
    drain_two_fds(sync_pipe[0], &sync_buf, -1, NULL);

    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);

    int rc = 0;
    if (WIFEXITED(status)) {
        rc = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        rc = 128 + WTERMSIG(status);
    }

    apply_post_call_sync(child_envp, sync_buf.data, sync_buf.len);
    mpsh_buf_free(&sync_buf);
    mpsh_env_free_envp(child_envp);
    return MP_OBJ_NEW_SMALL_INT(rc);
#endif
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_bash_callable_type,
    MP_QSTR_BashCallable,
    MP_TYPE_FLAG_NONE,
    print, bash_callable_print,
    call, bash_callable_call
);

/* ==========================================================================
 * Structured Snapshot & mtime Cache Data Model
 * ========================================================================== */

typedef struct {
    char *path;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t size;
} watched_file_t;

typedef struct {
    char *key;
    char *val;
    bool is_path_prepend;       /* true = prepend entry to *PATH, false = regular env var or path append */
    bool is_path_append;
} env_delta_t;

typedef struct {
    char *name;
    char *raw_value;
    bool is_complex;
} parsed_alias_t;

typedef struct {
    watched_file_t *files;
    size_t n_files;

    env_delta_t *env_deltas;
    size_t n_env_deltas;

    parsed_alias_t *aliases;
    size_t n_aliases;

    char **func_names;
    size_t n_funcs;

    char *funcs_blob;           /* Combined `declare -f` definitions */
    char *aliases_prelude;      /* Raw `alias -p` block for bash function context */
} bash_snapshot_t;

static void snapshot_free(bash_snapshot_t *sn) {
    for (size_t i = 0; i < sn->n_files; i++) {
        free(sn->files[i].path);
    }
    free(sn->files);
    for (size_t i = 0; i < sn->n_env_deltas; i++) {
        free(sn->env_deltas[i].key);
        free(sn->env_deltas[i].val);
    }
    free(sn->env_deltas);
    for (size_t i = 0; i < sn->n_aliases; i++) {
        free(sn->aliases[i].name);
        free(sn->aliases[i].raw_value);
    }
    free(sn->aliases);
    for (size_t i = 0; i < sn->n_funcs; i++) {
        free(sn->func_names[i]);
    }
    free(sn->func_names);
    free(sn->funcs_blob);
    free(sn->aliases_prelude);
    memset(sn, 0, sizeof(*sn));
}

static void snapshot_add_watched_file(bash_snapshot_t *sn, const char *raw_path) {
    if (!raw_path || !raw_path[0]) {
        return;
    }
    mpsh_buf_t exp;
    mpsh_buf_init(&exp);
    mpsh_expand_tilde(raw_path, &exp);
    char *rp = realpath(exp.data ? exp.data : raw_path, NULL);
    mpsh_buf_free(&exp);
    if (!rp) {
        return;
    }
    for (size_t i = 0; i < sn->n_files; i++) {
        if (strcmp(sn->files[i].path, rp) == 0) {
            free(rp);
            return;
        }
    }
    struct stat st;
    if (stat(rp, &st) != 0 || !S_ISREG(st.st_mode)) {
        free(rp);
        return;
    }
    sn->files = realloc(sn->files, (sn->n_files + 1) * sizeof(watched_file_t));
    sn->files[sn->n_files].path = rp;
    mpsh_stat_mtime(&st, &sn->files[sn->n_files].mtime_sec, &sn->files[sn->n_files].mtime_nsec);
    sn->files[sn->n_files].size = (int64_t)st.st_size;
    sn->n_files++;
}

static void snapshot_add_env_delta(bash_snapshot_t *sn, const char *k, const char *v,
                                   bool path_pre, bool path_app) {
    sn->env_deltas = realloc(sn->env_deltas, (sn->n_env_deltas + 1) * sizeof(env_delta_t));
    sn->env_deltas[sn->n_env_deltas].key = strdup(k);
    sn->env_deltas[sn->n_env_deltas].val = strdup(v);
    sn->env_deltas[sn->n_env_deltas].is_path_prepend = path_pre;
    sn->env_deltas[sn->n_env_deltas].is_path_append = path_app;
    sn->n_env_deltas++;
}

static bool alias_needs_bash_wrapper(const char *val) {
    bool in_sq = false, in_dq = false;
    for (size_t i = 0; val[i]; i++) {
        char c = val[i];
        if (c == '\\' && !in_sq && val[i + 1]) {
            i++;
            continue;
        }
        if (c == '\'' && !in_dq) {
            in_sq = !in_sq;
            continue;
        }
        if (c == '"' && !in_sq) {
            in_dq = !in_dq;
            continue;
        }
        if (!in_sq) {
            if (c == '`' || (c == '$' && (val[i + 1] == '(' || val[i + 1] == '{' || isdigit((unsigned char)val[i + 1]) ||
                                          val[i + 1] == '@' || val[i + 1] == '*' || val[i + 1] == '?'))) {
                return true;
            }
        }
        if (!in_sq && !in_dq) {
            if (c == ';' || c == '|' || c == '&' || c == '>' || c == '<' || c == '\n' || c == '(' || c == ')') {
                return true;
            }
            /* Inline VAR=val assignment in alias like `alias foo='FOO=1 cmd'` */
            if (i == 0 && (isalpha((unsigned char)c) || c == '_')) {
                size_t k = 1;
                while (isalnum((unsigned char)val[k]) || val[k] == '_') k++;
                if (val[k] == '=') {
                    return true;
                }
            }
        }
    }
    return false;
}

/* ==========================================================================
 * Binary Cache Serialization (~/.cache/mpsh/source_bash_<fnv1a64>.cache)
 * ========================================================================== */

#define CACHE_MAGIC "MPSHBC02"

static uint64_t fnv1a_64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (; *s; s++) {
        h ^= (uint8_t)(*s);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool get_cache_filepath(const char *canonical_target, bool create_dirs, char *out_path, size_t out_sz) {
    char xdg[PATH_MAX];
    const char *cache_root = mpsh_env_get_cstr("XDG_CACHE_HOME", xdg, sizeof(xdg));
    if (!cache_root || !cache_root[0]) {
        cache_root = getenv("XDG_CACHE_HOME");
    }
    char base_dir[PATH_MAX];
    if (cache_root && cache_root[0]) {
        snprintf(base_dir, sizeof(base_dir), "%s/mpsh", cache_root);
    } else {
        char home_buf[PATH_MAX];
        const char *home = mpsh_env_get_cstr("HOME", home_buf, sizeof(home_buf));
        if (!home || !home[0]) {
            home = mpsh_os_home();
        }
        if (!home || !home[0]) {
            return false;
        }
        if (create_dirs) {
            char dot_cache[PATH_MAX];
            snprintf(dot_cache, sizeof(dot_cache), "%s/.cache", home);
            mpsh_mkdir(dot_cache);
        }
        snprintf(base_dir, sizeof(base_dir), "%s/.cache/mpsh", home);
    }
    if (create_dirs) {
        mpsh_mkdir(base_dir);
    }
    uint64_t hash = fnv1a_64(canonical_target);
    char hex[17];
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        hex[15 - i] = digits[hash & 0xf];
        hash >>= 4;
    }
    hex[16] = '\0';
    int n = snprintf(out_path, out_sz, "%s/source_bash_%s.cache", base_dir, hex);
    return n > 0 && (size_t)n < out_sz;
}

static bool write_u32(FILE *f, uint32_t v) { return fwrite(&v, sizeof(v), 1, f) == 1; }
static bool write_i64(FILE *f, int64_t v)  { return fwrite(&v, sizeof(v), 1, f) == 1; }
static bool write_u8(FILE *f, uint8_t v)   { return fwrite(&v, sizeof(v), 1, f) == 1; }
static bool write_str(FILE *f, const char *s) {
    uint32_t len = s ? (uint32_t)strlen(s) : 0;
    if (!write_u32(f, len)) return false;
    return len == 0 || fwrite(s, 1, len, f) == len;
}

static bool read_u32(FILE *f, uint32_t *v) { return fread(v, sizeof(*v), 1, f) == 1; }
static bool read_i64(FILE *f, int64_t *v)  { return fread(v, sizeof(*v), 1, f) == 1; }
static bool read_u8(FILE *f, uint8_t *v)   { return fread(v, sizeof(*v), 1, f) == 1; }
static char *read_str(FILE *f) {
    uint32_t len = 0;
    if (!read_u32(f, &len) || len > (16U * 1024U * 1024U)) {
        return NULL;
    }
    char *s = malloc((size_t)len + 1);
    if (!s) return NULL;
    if (len > 0 && fread(s, 1, len, f) != len) {
        free(s);
        return NULL;
    }
    s[len] = '\0';
    return s;
}

static void save_snapshot_cache(const char *canonical_target, const bash_snapshot_t *sn) {
    char cpath[PATH_MAX];
    if (!get_cache_filepath(canonical_target, true, cpath, sizeof(cpath))) {
        return;
    }
    char tmp_path[PATH_MAX + 32];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", cpath, (int)getpid());
    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        return;
    }
    bool ok = (fwrite(CACHE_MAGIC, 1, 8, f) == 8);
    ok = ok && write_u32(f, (uint32_t)sn->n_files);
    for (size_t i = 0; ok && i < sn->n_files; i++) {
        ok = write_str(f, sn->files[i].path) &&
             write_i64(f, sn->files[i].mtime_sec) &&
             write_i64(f, sn->files[i].mtime_nsec) &&
             write_i64(f, sn->files[i].size);
    }
    ok = ok && write_u32(f, (uint32_t)sn->n_env_deltas);
    for (size_t i = 0; ok && i < sn->n_env_deltas; i++) {
        uint8_t flags = (sn->env_deltas[i].is_path_prepend ? 1 : 0) |
                        (sn->env_deltas[i].is_path_append ? 2 : 0);
        ok = write_str(f, sn->env_deltas[i].key) &&
             write_str(f, sn->env_deltas[i].val) &&
             write_u8(f, flags);
    }
    ok = ok && write_u32(f, (uint32_t)sn->n_aliases);
    for (size_t i = 0; ok && i < sn->n_aliases; i++) {
        ok = write_str(f, sn->aliases[i].name) &&
             write_str(f, sn->aliases[i].raw_value) &&
             write_u8(f, sn->aliases[i].is_complex ? 1 : 0);
    }
    ok = ok && write_u32(f, (uint32_t)sn->n_funcs);
    for (size_t i = 0; ok && i < sn->n_funcs; i++) {
        ok = write_str(f, sn->func_names[i]);
    }
    ok = ok && write_str(f, sn->funcs_blob ? sn->funcs_blob : "");
    ok = ok && write_str(f, sn->aliases_prelude ? sn->aliases_prelude : "");
    fclose(f);

    if (ok) {
        rename(tmp_path, cpath);
    } else {
        unlink(tmp_path);
    }
}

static bool load_snapshot_cache_if_fresh(const char *canonical_target, bash_snapshot_t *sn) {
    memset(sn, 0, sizeof(*sn));
    char cpath[PATH_MAX];
    if (!get_cache_filepath(canonical_target, false, cpath, sizeof(cpath))) {
        return false;
    }
    FILE *f = fopen(cpath, "rb");
    if (!f) {
        return false;
    }
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, CACHE_MAGIC, 8) != 0) {
        fclose(f);
        return false;
    }

    uint32_t n_files = 0;
    if (!read_u32(f, &n_files) || n_files == 0 || n_files > 1024) {
        fclose(f);
        return false;
    }
    sn->files = calloc(n_files, sizeof(watched_file_t));
    sn->n_files = n_files;
    for (uint32_t i = 0; i < n_files; i++) {
        sn->files[i].path = read_str(f);
        if (!sn->files[i].path ||
            !read_i64(f, &sn->files[i].mtime_sec) ||
            !read_i64(f, &sn->files[i].mtime_nsec) ||
            !read_i64(f, &sn->files[i].size)) {
            fclose(f);
            snapshot_free(sn);
            return false;
        }
        /* Ensure primary file matches canonical_target (guards against any hash collision) */
        if (i == 0 && strcmp(sn->files[0].path, canonical_target) != 0) {
            fclose(f);
            snapshot_free(sn);
            return false;
        }
        /* Validate stat() mtime + size in ~1us per watched file! */
        struct stat st;
        int64_t cur_sec = 0, cur_nsec = 0;
        if (stat(sn->files[i].path, &st) != 0) {
            fclose(f);
            snapshot_free(sn);
            return false;
        }
        mpsh_stat_mtime(&st, &cur_sec, &cur_nsec);
        if (cur_sec != sn->files[i].mtime_sec ||
            cur_nsec != sn->files[i].mtime_nsec ||
            (int64_t)st.st_size != sn->files[i].size) {
            fclose(f);
            snapshot_free(sn);
            return false;
        }
    }

    /* Also check if ~/.bash_aliases newly appeared on disk since cache was written! */
    char home_buf[PATH_MAX];
    const char *home = mpsh_env_get_cstr("HOME", home_buf, sizeof(home_buf));
    if (home && home[0]) {
        char ba_path[PATH_MAX];
        snprintf(ba_path, sizeof(ba_path), "%s/.bash_aliases", home);
        char *ba_rp = realpath(ba_path, NULL);
        if (ba_rp) {
            bool tracked = false;
            for (size_t i = 0; i < sn->n_files; i++) {
                if (strcmp(sn->files[i].path, ba_rp) == 0) {
                    tracked = true;
                    break;
                }
            }
            free(ba_rp);
            /* If target was ~/.bashrc and ~/.bash_aliases exists now without being tracked, invalidate! */
            char brc_path[PATH_MAX];
            snprintf(brc_path, sizeof(brc_path), "%s/.bashrc", home);
            char *brc_rp = realpath(brc_path, NULL);
            if (brc_rp) {
                bool is_bashrc = (strcmp(brc_rp, canonical_target) == 0);
                free(brc_rp);
                if (is_bashrc && !tracked) {
                    fclose(f);
                    snapshot_free(sn);
                    return false;
                }
            }
        }
    }

    uint32_t n_env = 0;
    if (!read_u32(f, &n_env) || n_env > 16384) {
        fclose(f);
        snapshot_free(sn);
        return false;
    }
    if (n_env > 0) {
        sn->env_deltas = calloc(n_env, sizeof(env_delta_t));
        sn->n_env_deltas = n_env;
        for (uint32_t i = 0; i < n_env; i++) {
            uint8_t flags = 0;
            sn->env_deltas[i].key = read_str(f);
            sn->env_deltas[i].val = read_str(f);
            if (!sn->env_deltas[i].key || !sn->env_deltas[i].val || !read_u8(f, &flags)) {
                fclose(f);
                snapshot_free(sn);
                return false;
            }
            sn->env_deltas[i].is_path_prepend = (flags & 1) != 0;
            sn->env_deltas[i].is_path_append = (flags & 2) != 0;
        }
    }

    uint32_t n_al = 0;
    if (!read_u32(f, &n_al) || n_al > 16384) {
        fclose(f);
        snapshot_free(sn);
        return false;
    }
    if (n_al > 0) {
        sn->aliases = calloc(n_al, sizeof(parsed_alias_t));
        sn->n_aliases = n_al;
        for (uint32_t i = 0; i < n_al; i++) {
            uint8_t comp = 0;
            sn->aliases[i].name = read_str(f);
            sn->aliases[i].raw_value = read_str(f);
            if (!sn->aliases[i].name || !sn->aliases[i].raw_value || !read_u8(f, &comp)) {
                fclose(f);
                snapshot_free(sn);
                return false;
            }
            sn->aliases[i].is_complex = (comp != 0);
        }
    }

    uint32_t n_fn = 0;
    if (!read_u32(f, &n_fn) || n_fn > 16384) {
        fclose(f);
        snapshot_free(sn);
        return false;
    }
    if (n_fn > 0) {
        sn->func_names = calloc(n_fn, sizeof(char *));
        sn->n_funcs = n_fn;
        for (uint32_t i = 0; i < n_fn; i++) {
            sn->func_names[i] = read_str(f);
            if (!sn->func_names[i]) {
                fclose(f);
                snapshot_free(sn);
                return false;
            }
        }
    }

    sn->funcs_blob = read_str(f);
    sn->aliases_prelude = read_str(f);
    fclose(f);
    if (!sn->funcs_blob || !sn->aliases_prelude) {
        snapshot_free(sn);
        return false;
    }
    return true;
}

/* ==========================================================================
 * Live Bash Extractor (`bash --norc --noprofile -i`)
 * ========================================================================== */

#define MK_BEG    "__MPSH_SRC_BEG_7f3a__\n"
#define MK_FILES  "\n__MPSH_FILES_END_7f3a__\n"
#define MK_ENV    "\n__MPSH_ENV_END_7f3a__\n"
#define MK_ALIAS  "\n__MPSH_ALIAS_END_7f3a__\n"
#define MK_FNAMES "\n__MPSH_FNAMES_END_7f3a__\n"
#define MK_FDEFS  "\n__MPSH_FDEFS_END_7f3a__\n"

static const char *find_mem(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) {
        return NULL;
    }
    return memmem(hay, hay_len, needle, nlen);
}

/* Parse `alias -p` section accurately (handles multi-line aliases and `'\''` quoting!) */
static void parse_bash_aliases_section(const char *sec, size_t len, bash_snapshot_t *sn) {
    sn->aliases_prelude = strndup(sec, len);
    size_t i = 0;
    mpsh_buf_t val;
    mpsh_buf_init(&val);

    while (i < len) {
        while (i < len && (sec[i] == '\n' || sec[i] == '\r' || sec[i] == ' ' || sec[i] == '\t')) {
            i++;
        }
        if (i + 6 >= len || memcmp(sec + i, "alias ", 6) != 0) {
            while (i < len && sec[i] != '\n') i++;
            continue;
        }
        i += 6;
        if (i + 3 < len && memcmp(sec + i, "-p ", 3) == 0) {
            i += 3;
        }
        while (i < len && sec[i] == ' ') i++;
        size_t ns = i;
        while (i < len && sec[i] != '=' && sec[i] != '\n') {
            i++;
        }
        if (i >= len || sec[i] != '=' || i == ns) {
            while (i < len && sec[i] != '\n') i++;
            continue;
        }
        char *aname = strndup(sec + ns, i - ns);
        i++; /* skip '=' */

        mpsh_buf_clear(&val);
        if (i < len && sec[i] == '\'') {
            i++; /* opening single quote */
            while (i < len) {
                if (sec[i] == '\'') {
                    /* Check for Bash's `'\''` escaped single quote sequence */
                    if (i + 3 < len && sec[i + 1] == '\\' && sec[i + 2] == '\'' && sec[i + 3] == '\'') {
                        mpsh_buf_push(&val, '\'');
                        i += 4;
                        continue;
                    }
                    i++; /* closing single quote */
                    break;
                }
                mpsh_buf_push(&val, sec[i++]);
            }
        } else {
            size_t vs = i;
            while (i < len && sec[i] != '\n') i++;
            mpsh_buf_append(&val, sec + vs, i - vs);
        }

        const char *vstr = val.data ? val.data : "";
        sn->aliases = realloc(sn->aliases, (sn->n_aliases + 1) * sizeof(parsed_alias_t));
        sn->aliases[sn->n_aliases].name = aname;
        sn->aliases[sn->n_aliases].raw_value = strdup(vstr);
        sn->aliases[sn->n_aliases].is_complex = alias_needs_bash_wrapper(vstr);
        sn->n_aliases++;
    }

    mpsh_buf_free(&val);
}

static bool colon_list_contains(const char *colon_str, const char *entry, size_t elen) {
    if (!colon_str || elen == 0) return false;
    const char *p = colon_str;
    while (*p) {
        const char *sep = strchr(p, ':');
        size_t l = sep ? (size_t)(sep - p) : strlen(p);
        if (l == elen && memcmp(p, entry, elen) == 0) {
            return true;
        }
        if (!sep) break;
        p = sep + 1;
    }
    return false;
}

static void extract_path_deltas(const char *key, const char *pre_val, const char *post_val, bash_snapshot_t *sn) {
    /* Split post_val on ':' and find where pre_val's first item appears so we preserve prepend vs append order! */
    const char *first_pre = pre_val ? pre_val : "";
    const char *first_sep = strchr(first_pre, ':');
    size_t first_pre_len = first_sep ? (size_t)(first_sep - first_pre) : strlen(first_pre);

    bool seen_anchor = (first_pre_len == 0);
    /* Collect prepended items in reverse or forward order: if we store in order and apply nicely */
    char **prepends = NULL;
    size_t n_prep = 0;

    const char *p = post_val;
    while (*p) {
        const char *sep = strchr(p, ':');
        size_t elen = sep ? (size_t)(sep - p) : strlen(p);
        if (elen > 0) {
            if (!seen_anchor && elen == first_pre_len && memcmp(p, first_pre, elen) == 0) {
                seen_anchor = true;
            } else if (!colon_list_contains(pre_val, p, elen)) {
                char *entry = strndup(p, elen);
                if (!seen_anchor) {
                    prepends = realloc(prepends, (n_prep + 1) * sizeof(char *));
                    prepends[n_prep++] = entry;
                } else {
                    snapshot_add_env_delta(sn, key, entry, false, true);
                    free(entry);
                }
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
    /* Store prepends in reverse so inserting each at index 0 reconstructs exact prepend order! */
    for (size_t i = n_prep; i > 0; i--) {
        snapshot_add_env_delta(sn, key, prepends[i - 1], true, false);
        free(prepends[i - 1]);
    }
    free(prepends);
}

static bool extract_snapshot_from_bash(const char *canonical_target,
                                       char **extra_args, size_t n_extra_args,
                                       bool skip_completions, bool suppress_output,
                                       int out_fd, int err_fd,
                                       bash_snapshot_t *sn) {
    memset(sn, 0, sizeof(*sn));
    snapshot_add_watched_file(sn, canonical_target);

    const char *probe_script =
        "declare -A __mpsh_pre_v=()\n"
        "for __mpsh_v in $(compgen -v); do __mpsh_pre_v[\"$__mpsh_v\"]=1; done\n"
        "__mpsh_files=()\n"
        ".() {\n"
        "  if [ \"$__MPSH_SKIP_COMP\" = 1 ]; then\n"
        "    case \"$1\" in */bash_completion|/etc/bash_completion) return 0 ;; esac\n"
        "  fi\n"
        "  __mpsh_files+=(\"$1\")\n"
        "  builtin . \"$@\"\n"
        "}\n"
        "source() { . \"$@\"; }\n"
        "builtin . \"$__MPSH_TARGET\" \"$@\"\n"
        "__mpsh_src_rc=$?\n"
        "unset -f . source\n"
        "printf '" MK_BEG "'\n"
        "for __mpsh_v in \"${__mpsh_files[@]}\"; do printf '%s\\0' \"$__mpsh_v\"; done\n"
        "printf '" MK_FILES "'\n"
        "env -0 2>/dev/null\n"
        "printf '" MK_ENV "'\n"
        "alias -p\n"
        "printf '" MK_ALIAS "'\n"
        "compgen -A function\n"
        "printf '" MK_FNAMES "'\n"
        "for __mpsh_v in $(compgen -v); do\n"
        "  if [[ -z \"${__mpsh_pre_v[$__mpsh_v]:-}\" && \"$__mpsh_v\" != __mpsh_* && \"$__mpsh_v\" != BASH* && \"$__mpsh_v\" != HIST* && \"$__mpsh_v\" != PS[1234] && \"$__mpsh_v\" != PROMPT_COMMAND && \"$__mpsh_v\" != _ ]]; then\n"
        "    __mpsh_dp=\"$(declare -p \"$__mpsh_v\" 2>/dev/null)\"\n"
        "    if [[ \"$__mpsh_dp\" != \"declare -x \"* && \"$__mpsh_dp\" != \"declare -\"*r*\" \"* ]]; then\n"
        "      printf '%s\\n' \"$__mpsh_dp\"\n"
        "    fi\n"
        "  fi\n"
        "done\n"
        "declare -f\n"
        "printf '" MK_FDEFS "'\n"
        "exec 2>/dev/null\n"
        "exit $__mpsh_src_rc\n";

    mpsh_env_kv_t kvs[2] = {
        { .key = "__MPSH_TARGET", .val = (char *)canonical_target },
        { .key = "__MPSH_SKIP_COMP", .val = skip_completions ? "1" : "0" },
    };
    char **child_envp = mpsh_env_build_envp(kvs, 2);

    char bash_bin[PATH_MAX];
    if (!resolve_bash_binary(bash_bin, sizeof(bash_bin))) {
        sb_dprintf(err_fd, "source-bash: bash executable not found on PATH\n");
        mpsh_env_free_envp(child_envp);
        snapshot_free(sn);
        return false;
    }

    char **bargv = calloc(n_extra_args + 8, sizeof(char *));
    bargv[0] = bash_bin;
    bargv[1] = "--norc";
    bargv[2] = "--noprofile";
    bargv[3] = "-i";
    bargv[4] = "-c";
    bargv[5] = (char *)probe_script;
    bargv[6] = (char *)canonical_target;
    for (size_t i = 0; i < n_extra_args; i++) {
        bargv[7 + i] = extra_args[i];
    }
    bargv[7 + n_extra_args] = NULL;

    mpsh_buf_t obuf, ebuf;
    mpsh_buf_init(&obuf);
    mpsh_buf_init(&ebuf);

#ifdef _WIN32
    int status = 0;
    bool ran = win32_run_bash(bash_bin, bargv, child_envp, NULL, 0, false, true, &obuf, &ebuf, &status);
    free(bargv);
    if (!ran) {
        mpsh_buf_free(&obuf);
        mpsh_buf_free(&ebuf);
        mpsh_env_free_envp(child_envp);
        snapshot_free(sn);
        return false;
    }
#else
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(out_pipe) < 0 || pipe(err_pipe) < 0) {
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        free(bargv);
        mpsh_env_free_envp(child_envp);
        snapshot_free(sn);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        free(bargv);
        mpsh_env_free_envp(child_envp);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        snapshot_free(sn);
        return false;
    }

    if (pid == 0) {
        /* Run in its own session so `bash -i` never steals the foreground TTY process group! */
        setsid();
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        close(out_pipe[0]);
        close(err_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        if (out_pipe[1] > 2) close(out_pipe[1]);
        if (err_pipe[1] > 2) close(err_pipe[1]);
        execve(bash_bin, bargv, child_envp);
        _exit(127);
    }

    free(bargv);
    close(out_pipe[1]);
    close(err_pipe[1]);

    drain_two_fds(out_pipe[0], &obuf, err_pipe[0], &ebuf);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
#endif

    /* Filter out bash -i's non-TTY job-control startup lines from stderr; forward genuine script errors */
    if (ebuf.data && ebuf.len > 0 && !suppress_output) {
        const char *p = ebuf.data;
        const char *end = ebuf.data + ebuf.len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t llen = nl ? (size_t)(nl - p + 1) : (size_t)(end - p);
            if (memmem(p, llen, "cannot set terminal process group", 33) == NULL &&
                memmem(p, llen, "no job control in this shell", 28) == NULL) {
                ssize_t w = write(err_fd, p, llen);
                (void)w;
            }
            p += llen;
        }
    }
    mpsh_buf_free(&ebuf);

    if (!obuf.data || obuf.len == 0) {
        mpsh_buf_free(&obuf);
        mpsh_env_free_envp(child_envp);
        snapshot_free(sn);
        return false;
    }

    const char *raw = obuf.data;
    size_t raw_len = obuf.len;

    const char *m_beg    = find_mem(raw, raw_len, MK_BEG);
    const char *m_files  = m_beg    ? find_mem(m_beg,    raw_len - (size_t)(m_beg - raw),    MK_FILES)  : NULL;
    const char *m_env    = m_files  ? find_mem(m_files,  raw_len - (size_t)(m_files - raw),  MK_ENV)    : NULL;
    const char *m_alias  = m_env    ? find_mem(m_env,    raw_len - (size_t)(m_env - raw),    MK_ALIAS)  : NULL;
    const char *m_fnames = m_alias  ? find_mem(m_alias,  raw_len - (size_t)(m_alias - raw),  MK_FNAMES) : NULL;
    const char *m_fdefs  = m_fnames ? find_mem(m_fnames, raw_len - (size_t)(m_fnames - raw), MK_FDEFS)  : NULL;

    if (!m_beg || !m_files || !m_env || !m_alias || !m_fnames || !m_fdefs) {
        if (!suppress_output && raw_len > 0) {
            ssize_t w = write(out_fd, raw, raw_len);
            (void)w;
        }
        mpsh_buf_free(&obuf);
        mpsh_env_free_envp(child_envp);
        snapshot_free(sn);
        return false;
    }

    /* Forward any pre-marker stdout produced by the script itself unless suppressed */
    if (!suppress_output && m_beg > raw) {
        ssize_t w = write(out_fd, raw, (size_t)(m_beg - raw));
        (void)w;
    }

    /* 1. Watched transitive sourced files */
    const char *files_s = m_beg + strlen(MK_BEG);
    size_t files_len = (size_t)(m_files - files_s);
    size_t fp = 0;
    while (fp < files_len) {
        const char *rem = files_s + fp;
        size_t rlen = files_len - fp;
        const char *nul = memchr(rem, '\0', rlen);
        size_t elen = nul ? (size_t)(nul - rem) : rlen;
        if (elen > 0) {
            char *fstr = strndup(rem, elen);
            snapshot_add_watched_file(sn, fstr);
            free(fstr);
        }
        fp += elen + (nul ? 1 : 0);
    }

    /* 2. Environment deltas (env -0) */
    const char *env_s = m_files + strlen(MK_FILES);
    size_t env_len = (size_t)(m_env - env_s);
    size_t ep = 0;
    while (ep < env_len) {
        const char *rem = env_s + ep;
        size_t rlen = env_len - ep;
        const char *nul = memchr(rem, '\0', rlen);
        size_t elen = nul ? (size_t)(nul - rem) : rlen;
        ep += elen + (nul ? 1 : 0);
        if (elen == 0) continue;
        const char *eq = memchr(rem, '=', elen);
        if (!eq) continue;
        size_t klen = (size_t)(eq - rem);
        if (klen == 0 || is_ignored_bash_env_key(rem, klen)) {
            continue;
        }
        const char *val = eq + 1;
        size_t vlen = elen - klen - 1;

        const char *pre_val = NULL;
        for (size_t i = 0; child_envp[i]; i++) {
            if (strncmp(child_envp[i], rem, klen) == 0 && child_envp[i][klen] == '=') {
                pre_val = child_envp[i] + klen + 1;
                break;
            }
        }
        if (pre_val && strlen(pre_val) == vlen && memcmp(pre_val, val, vlen) == 0) {
            continue; /* Unchanged */
        }

        char *k_cstr = strndup(rem, klen);
        char *v_cstr = strndup(val, vlen);
        if (is_path_like_key(rem, klen) && pre_val != NULL) {
            extract_path_deltas(k_cstr, pre_val, v_cstr, sn);
        } else {
            snapshot_add_env_delta(sn, k_cstr, v_cstr, false, false);
        }
        free(k_cstr);
        free(v_cstr);
    }

    /* 3. Aliases (`alias -p`) */
    const char *al_s = m_env + strlen(MK_ENV);
    size_t al_len = (size_t)(m_alias - al_s);
    parse_bash_aliases_section(al_s, al_len, sn);

    /* 4. Function names (`compgen -A function`) */
    const char *fn_s = m_alias + strlen(MK_ALIAS);
    size_t fn_len = (size_t)(m_fnames - fn_s);
    size_t np = 0;
    while (np < fn_len) {
        const char *rem = fn_s + np;
        size_t rlen = fn_len - np;
        const char *nl = memchr(rem, '\n', rlen);
        size_t llen = nl ? (size_t)(nl - rem) : rlen;
        np += llen + (nl ? 1 : 0);
        while (llen > 0 && (rem[llen - 1] == '\r' || rem[llen - 1] == ' ')) {
            llen--;
        }
        if (llen == 0) continue;
        sn->func_names = realloc(sn->func_names, (sn->n_funcs + 1) * sizeof(char *));
        sn->func_names[sn->n_funcs++] = strndup(rem, llen);
    }

    /* 5. Function bodies (`declare -f`) */
    const char *fd_s = m_fnames + strlen(MK_FNAMES);
    size_t fd_len = (size_t)(m_fdefs - fd_s);
    sn->funcs_blob = strndup(fd_s, fd_len);

    mpsh_buf_free(&obuf);
    mpsh_env_free_envp(child_envp);
    return true;
}

/* ==========================================================================
 * Apply Snapshot to Live mpsh Session (@.env and aliases)
 * ========================================================================== */

static bool mp_list_contains_cstr(mp_obj_t list_obj, const char *s) {
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(list_obj, &len, &items);
    for (size_t i = 0; i < len; i++) {
        if (mp_obj_is_str(items[i]) && strcmp(mp_obj_str_get_str(items[i]), s) == 0) {
            return true;
        }
    }
    return false;
}

static void apply_snapshot_to_session(const bash_snapshot_t *sn,
                                      bool import_env, bool import_aliases,
                                      bool import_funcs, bool all_funcs,
                                      bool overwrite_aliases) {
    mp_obj_t env_obj = mpsh_get_env_obj();
    mp_obj_t aliases_obj = mpsh_get_aliases_obj();

    /* 1. Apply environment deltas */
    if (import_env) {
        for (size_t i = 0; i < sn->n_env_deltas; i++) {
            const env_delta_t *d = &sn->env_deltas[i];
            if (d->is_path_prepend || d->is_path_append) {
                mp_obj_t kobj = mp_obj_new_str_from_cstr(d->key);
                mp_obj_t get_m[4];
                mp_load_method(env_obj, MP_QSTR_get, get_m);
                get_m[2] = kobj;
                get_m[3] = mp_const_none;
                mp_obj_t cur = mp_call_method_n_kw(2, 0, get_m);
                if (!mp_obj_is_type(cur, &mp_type_list)) {
                    cur = mp_obj_new_list(0, NULL);
                    mp_obj_subscr(env_obj, kobj, cur);
                }
                if (!mp_list_contains_cstr(cur, d->val)) {
                    mp_obj_t vobj = mp_obj_new_str_from_cstr(d->val);
                    if (d->is_path_prepend) {
                        mp_obj_t ins_m[4];
                        mp_load_method(cur, MP_QSTR_insert, ins_m);
                        ins_m[2] = MP_OBJ_NEW_SMALL_INT(0);
                        ins_m[3] = vobj;
                        mp_call_method_n_kw(2, 0, ins_m);
                    } else {
                        mp_obj_list_append(cur, vobj);
                    }
                    /* Trigger OS PATH sync */
                    mp_obj_subscr(env_obj, kobj, cur);
                }
            } else {
                mpsh_env_set_cstr(d->key, d->val);
            }
        }
    }

    mp_obj_t shared_funcs_str = mp_obj_new_str_from_cstr(sn->funcs_blob ? sn->funcs_blob : "");
    mp_obj_t shared_al_pre_str = mp_obj_new_str_from_cstr(sn->aliases_prelude ? sn->aliases_prelude : "");

    /* 2. Apply aliases */
    if (import_aliases) {
        for (size_t i = 0; i < sn->n_aliases; i++) {
            const parsed_alias_t *al = &sn->aliases[i];
            if (!overwrite_aliases && mpsh_is_alias(al->name, strlen(al->name))) {
                continue;
            }
            mp_obj_t kobj = mp_obj_new_str_from_cstr(al->name);
            if (!al->is_complex) {
                /* Simple command alias: store as clean token list so execve runs directly with 0 bash overhead! */
                char **toks = NULL;
                size_t n_toks = 0;
                mpsh_shell_split(al->raw_value, strlen(al->raw_value), &toks, &n_toks);
                mp_obj_t list = mp_obj_new_list(0, NULL);
                for (size_t t = 0; t < n_toks; t++) {
                    mp_obj_list_append(list, mp_obj_new_str_from_cstr(toks[t]));
                    free(toks[t]);
                }
                free(toks);
                if (n_toks > 0) {
                    mp_obj_subscr(aliases_obj, kobj, list);
                }
            } else {
                /* Complex shell alias (contains pipes, `;`, `&&`, `$(...)`, etc.): wrap in BashCallable! */
                mpsh_bash_callable_obj_t *bc = mp_obj_malloc(mpsh_bash_callable_obj_t, &mpsh_bash_callable_type);
                bc->is_func = false;
                bc->name = kobj;
                bc->cmd_or_funcs = mp_obj_new_str_from_cstr(al->raw_value);
                bc->extra_funcs = shared_funcs_str;
                bc->aliases_prelude = shared_al_pre_str;
                mp_obj_subscr(aliases_obj, kobj, MP_OBJ_FROM_PTR(bc));
            }
        }
    }

    /* 3. Apply Bash functions */
    for (size_t i = 0; i < sn->n_funcs; i++) {
        if (strcmp(sn->func_names[i], "__zoxide_hook") == 0 ||
            strcmp(sn->func_names[i], "__zoxide_z") == 0) {
            mpsh_set_zoxide_enabled(true);
            break;
        }
    }
    if (import_funcs) {
        for (size_t i = 0; i < sn->n_funcs; i++) {
            const char *fn = sn->func_names[i];
            /* Skip private/completion `_` helper functions unless --all-funcs is passed,
             * and never shadow critical mpsh builtins like `cd`, `exit`, `source-bash` */
            if (!all_funcs && fn[0] == '_') {
                continue;
            }
            if (strcmp(fn, "cd") == 0 || strcmp(fn, "exit") == 0 || strcmp(fn, "source-bash") == 0) {
                continue;
            }
            if (!overwrite_aliases && mpsh_is_alias(fn, strlen(fn))) {
                continue;
            }
            mp_obj_t kobj = mp_obj_new_str_from_cstr(fn);
            mpsh_bash_callable_obj_t *bc = mp_obj_malloc(mpsh_bash_callable_obj_t, &mpsh_bash_callable_type);
            bc->is_func = true;
            bc->name = kobj;
            bc->cmd_or_funcs = shared_funcs_str;
            bc->extra_funcs = MP_OBJ_NEW_QSTR(MP_QSTR_);
            bc->aliases_prelude = shared_al_pre_str;
            mp_obj_subscr(aliases_obj, kobj, MP_OBJ_FROM_PTR(bc));
        }
    }
}

/* ==========================================================================
 * `source-bash` Shell Builtin Entrypoint
 * ========================================================================== */

int mpsh_source_bash_cmd(char **argv, size_t argc, int out_fd, int err_fd) {
    bool read_cache = true;
    bool write_cache = true;
    bool import_env = true;
    bool import_aliases = true;
    bool import_funcs = true;
    bool all_funcs = false;
    bool overwrite_aliases = true;
    bool skip_completions = true;
    bool suppress_output = false;
    const char *target_arg = NULL;
    size_t extra_start = argc;

    for (size_t i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (target_arg == NULL && a[0] == '-') {
            if (strcmp(a, "--reload") == 0) {
                read_cache = false;
            } else if (strcmp(a, "--no-cache") == 0) {
                read_cache = false;
                write_cache = false;
            } else if (strcmp(a, "--no-env") == 0) {
                import_env = false;
            } else if (strcmp(a, "--no-aliases") == 0) {
                import_aliases = false;
            } else if (strcmp(a, "--no-funcs") == 0 || strcmp(a, "--no-functions") == 0) {
                import_funcs = false;
            } else if (strcmp(a, "--all-funcs") == 0) {
                all_funcs = true;
            } else if (strcmp(a, "--no-overwrite-aliases") == 0) {
                overwrite_aliases = false;
            } else if (strcmp(a, "--with-completions") == 0) {
                skip_completions = false;
            } else if (strcmp(a, "-q") == 0 || strcmp(a, "--suppress-output") == 0) {
                suppress_output = true;
            } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
                const char *help =
                    "usage: source-bash [options] [file [args...]]\n"
                    "Import aliases, functions, and environment from a Bash script (default: ~/.bashrc).\n"
                    "Options:\n"
                    "  --reload, --no-cache      Bypass mtime cache and re-evaluate in bash\n"
                    "  --no-aliases              Do not import Bash aliases\n"
                    "  --no-funcs                Do not import Bash functions\n"
                    "  --all-funcs               Also import leading-underscore (_*) helper functions\n"
                    "  --no-env                  Do not import environment variable changes\n"
                    "  --no-overwrite-aliases    Keep existing mpsh aliases on name collision\n"
                    "  -q, --suppress-output     Suppress stdout/stderr printed during sourcing\n";
                ssize_t w = write(out_fd, help, strlen(help));
                (void)w;
                return 0;
            } else {
                sb_dprintf(err_fd, "source-bash: unknown option '%s'\n", a);
                return 2;
            }
        } else {
            target_arg = a;
            extra_start = i + 1;
            break;
        }
    }

    mpsh_buf_t target_exp;
    mpsh_buf_init(&target_exp);
    if (target_arg == NULL) {
        mpsh_expand_tilde("~/.bashrc", &target_exp);
    } else {
        mpsh_expand_tilde(target_arg, &target_exp);
    }

    char *canonical = realpath(target_exp.data ? target_exp.data : "", NULL);
    if (!canonical) {
        sb_dprintf(err_fd, "source-bash: %s: %s\n",
                   target_exp.data ? target_exp.data : "", strerror(errno));
        mpsh_buf_free(&target_exp);
        return 1;
    }
    mpsh_buf_free(&target_exp);

    size_t n_extra = (extra_start < argc) ? (argc - extra_start) : 0;
    char **extra_args = (n_extra > 0) ? (argv + extra_start) : NULL;

    /* Disable cache when positional script arguments or --with-completions are passed */
    bool cache_eligible = (n_extra == 0) && skip_completions;

    bash_snapshot_t sn = {0};
    bool loaded_from_cache = false;
    if (cache_eligible && read_cache) {
        loaded_from_cache = load_snapshot_cache_if_fresh(canonical, &sn);
    }

    if (!loaded_from_cache) {
        if (!extract_snapshot_from_bash(canonical, extra_args, n_extra,
                                        skip_completions, suppress_output,
                                        out_fd, err_fd, &sn)) {
            sb_dprintf(err_fd, "source-bash: failed to source '%s'\n", canonical);
            free(canonical);
            return 1;
        }
        if (cache_eligible && write_cache) {
            save_snapshot_cache(canonical, &sn);
        }
    }

    apply_snapshot_to_session(&sn, import_env, import_aliases, import_funcs, all_funcs, overwrite_aliases);
    snapshot_free(&sn);
    free(canonical);
    return 0;
}
