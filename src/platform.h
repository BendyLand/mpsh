#ifndef MPSH_PLATFORM_H
#define MPSH_PLATFORM_H

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <fnmatch.h>
#include <pwd.h>
#include <sys/ioctl.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifdef _WIN32
#define MPSH_PATH_SEP ';'
#define MPSH_PATH_SEP_STR ";"
#ifndef lstat
#define lstat stat
#endif
static inline int mpsh_mkdir(const char *path) { return _mkdir(path); }
static inline int mpsh_setenv(const char *k, const char *v) { return _putenv_s(k, v ? v : ""); }
static inline int mpsh_unsetenv(const char *k) { return _putenv_s(k, ""); }
#else
#define MPSH_PATH_SEP ':'
#define MPSH_PATH_SEP_STR ":"
static inline int mpsh_mkdir(const char *path) { return mkdir(path, 0700); }
static inline int mpsh_setenv(const char *k, const char *v) { return setenv(k, v ? v : "", 1); }
static inline int mpsh_unsetenv(const char *k) { return unsetenv(k); }
#endif

/* Portable strndup & memmem (present in glibc/macOS, missing in MinGW CRT) */
static inline char *mpsh_strndup(const char *s, size_t n) {
    size_t len = 0;
    while (len < n && s[len] != '\0') {
        len++;
    }
    char *out = (char *)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, s, len);
    }
    out[len] = '\0';
    return out;
}

static inline const void *mpsh_memmem(const void *hay_in, size_t hlen, const void *needle_in, size_t nlen) {
    if (nlen == 0) return hay_in;
    if (hlen < nlen) return NULL;
    const unsigned char *hay = (const unsigned char *)hay_in;
    const unsigned char *needle = (const unsigned char *)needle_in;
    unsigned char first = needle[0];
    size_t limit = hlen - nlen;
    for (size_t i = 0; i <= limit; i++) {
        if (hay[i] == first && memcmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

#ifdef _WIN32
#undef strndup
#define strndup mpsh_strndup
#undef memmem
#define memmem mpsh_memmem
#endif

/* Portable high-resolution stat mtime extraction across Linux, macOS, and Windows */
static inline void mpsh_stat_mtime(const struct stat *st, int64_t *out_sec, int64_t *out_nsec) {
#if defined(__APPLE__)
    *out_sec = (int64_t)st->st_mtimespec.tv_sec;
    *out_nsec = (int64_t)st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    *out_sec = (int64_t)st->st_mtime;
    *out_nsec = 0;
#else
    *out_sec = (int64_t)st->st_mtim.tv_sec;
    *out_nsec = (int64_t)st->st_mtim.tv_nsec;
#endif
}

/* Portable terminal column width query */
static inline size_t mpsh_get_term_cols(void) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(h, &csbi)) {
        int cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        if (cols >= 20) {
            return (size_t)cols;
        }
    }
    return 80;
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20) {
        return (size_t)ws.ws_col;
    }
    return 80;
#endif
}

/* Portable home directory, username, and hostname helpers */
static inline const char *mpsh_os_home(void) {
    const char *h = getenv("HOME");
#ifdef _WIN32
    if (!h || !h[0]) h = getenv("USERPROFILE");
#endif
    return h;
}

static inline void mpsh_os_username(char *buf, size_t sz) {
#ifdef _WIN32
    const char *u = getenv("USERNAME");
    if (!u || !u[0]) u = getenv("USER");
    snprintf(buf, sz, "%s", (u && u[0]) ? u : "user");
#else
    const char *u = getenv("USER");
    if (u && u[0]) {
        snprintf(buf, sz, "%s", u);
        return;
    }
    struct passwd *pw = getpwuid(getuid());
    snprintf(buf, sz, "%s", (pw && pw->pw_name) ? pw->pw_name : "user");
#endif
}

static inline void mpsh_os_hostname(char *buf, size_t sz) {
#ifdef _WIN32
    const char *h = getenv("COMPUTERNAME");
    snprintf(buf, sz, "%s", (h && h[0]) ? h : "windows");
#else
    if (gethostname(buf, sz - 1) == 0) {
        buf[sz - 1] = '\0';
        char *dot = strchr(buf, '.');
        if (dot) *dot = '\0';
    } else {
        snprintf(buf, sz, "host");
    }
#endif
}

/* Portable wildcard matcher (`*`, `?`, `[abc]`, `[!abc]`, `[a-z]`) */
static inline bool mpsh_fnmatch(const char *pat, const char *str) {
#ifndef _WIN32
    return fnmatch(pat, str, 0) == 0;
#else
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (*pat == '\0') return true;
            for (const char *s = str; *s; s++) {
                if (mpsh_fnmatch(pat, s)) return true;
            }
            return mpsh_fnmatch(pat, "");
        }
        if (*str == '\0') return false;
        if (*pat == '?') {
            pat++;
            str++;
            continue;
        }
        if (*pat == '[') {
            pat++;
            bool neg = (*pat == '!' || *pat == '^');
            if (neg) pat++;
            bool matched = false;
            unsigned char sc = (unsigned char)*str;
            while (*pat && *pat != ']') {
                unsigned char c1 = (unsigned char)*pat++;
                if (*pat == '-' && pat[1] && pat[1] != ']') {
                    pat++;
                    unsigned char c2 = (unsigned char)*pat++;
                    if (sc >= c1 && sc <= c2) matched = true;
                } else {
                    if (sc == c1) matched = true;
                }
            }
            if (*pat == ']') pat++;
            if (matched == neg) return false;
            str++;
            continue;
        }
        if (*pat == '\\' && pat[1]) pat++;
        if (tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return false;
        pat++;
        str++;
    }
    return *str == '\0';
#endif
}

#endif /* MPSH_PLATFORM_H */
