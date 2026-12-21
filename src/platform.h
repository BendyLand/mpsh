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

/* ==========================================================================
 * UTF-8 Codepoint Decoding & Terminal Column Width (East Asian Wide / Emoji)
 * ========================================================================== */

static inline uint32_t mpsh_utf8_decode(const char *s, size_t len, size_t *out_bytes) {
    if (len == 0) {
        if (out_bytes) *out_bytes = 0;
        return 0;
    }
    unsigned char c0 = (unsigned char)s[0];
    if (c0 < 0x80) {
        if (out_bytes) *out_bytes = 1;
        return c0;
    }
    if ((c0 & 0xe0) == 0xc0 && len >= 2 && ((unsigned char)s[1] & 0xc0) == 0x80) {
        uint32_t cp = ((uint32_t)(c0 & 0x1f) << 6) | (uint32_t)((unsigned char)s[1] & 0x3f);
        if (cp >= 0x80) {
            if (out_bytes) *out_bytes = 2;
            return cp;
        }
    } else if ((c0 & 0xf0) == 0xe0 && len >= 3 &&
               ((unsigned char)s[1] & 0xc0) == 0x80 &&
               ((unsigned char)s[2] & 0xc0) == 0x80) {
        uint32_t cp = ((uint32_t)(c0 & 0x0f) << 12) |
                      ((uint32_t)((unsigned char)s[1] & 0x3f) << 6) |
                      (uint32_t)((unsigned char)s[2] & 0x3f);
        if (cp >= 0x800) {
            if (out_bytes) *out_bytes = 3;
            return cp;
        }
    } else if ((c0 & 0xf8) == 0xf0 && len >= 4 &&
               ((unsigned char)s[1] & 0xc0) == 0x80 &&
               ((unsigned char)s[2] & 0xc0) == 0x80 &&
               ((unsigned char)s[3] & 0xc0) == 0x80) {
        uint32_t cp = ((uint32_t)(c0 & 0x07) << 18) |
                      ((uint32_t)((unsigned char)s[1] & 0x3f) << 12) |
                      ((uint32_t)((unsigned char)s[2] & 0x3f) << 6) |
                      (uint32_t)((unsigned char)s[3] & 0x3f);
        if (cp >= 0x10000 && cp <= 0x10ffff) {
            if (out_bytes) *out_bytes = 4;
            return cp;
        }
    }
    if (out_bytes) *out_bytes = 1;
    return c0;
}

static inline size_t mpsh_codepoint_width(uint32_t cp) {
    if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) {
        return 0;
    }
    /* Zero-width combining marks & variation selectors */
    if ((cp >= 0x0300 && cp <= 0x036f) ||
        (cp >= 0x1ab0 && cp <= 0x1aff) ||
        (cp >= 0x1dc0 && cp <= 0x1dff) ||
        (cp >= 0x20d0 && cp <= 0x20ff) ||
        (cp >= 0xfe00 && cp <= 0xfe0f) ||
        (cp >= 0xfe20 && cp <= 0xfe2f) ||
        cp == 0x200b || cp == 0x200d) {
        return 0;
    }
    /* East Asian Wide / Fullwidth (CJK, Hiragana, Katakana, Hangul) & Emoji */
    if ((cp >= 0x1100 && cp <= 0x115f) ||
        cp == 0x2329 || cp == 0x232a ||
        (cp >= 0x2e80 && cp <= 0x303e) ||
        (cp >= 0x3040 && cp <= 0xa4cf) ||
        (cp >= 0xac00 && cp <= 0xd7a3) ||
        (cp >= 0xf900 && cp <= 0xfaff) ||
        (cp >= 0xfe10 && cp <= 0xfe19) ||
        (cp >= 0xfe30 && cp <= 0xfe6f) ||
        (cp >= 0xff00 && cp <= 0xff60) ||
        (cp >= 0xffe0 && cp <= 0xffe6) ||
        (cp >= 0x1f300 && cp <= 0x1f64f) ||
        (cp >= 0x1f680 && cp <= 0x1f6ff) ||
        (cp >= 0x1f900 && cp <= 0x1f9ff) ||
        (cp >= 0x1fa70 && cp <= 0x1faff) ||
        (cp >= 0x20000 && cp <= 0x2fffd) ||
        (cp >= 0x30000 && cp <= 0x3fffd)) {
        return 2;
    }
    return 1;
}

static inline size_t mpsh_utf8_cols(const char *s, size_t len) {
    size_t cols = 0;
    size_t i = 0;
    while (i < len) {
        size_t n = 1;
        uint32_t cp = mpsh_utf8_decode(s + i, len - i, &n);
        cols += mpsh_codepoint_width(cp);
        i += (n > 0) ? n : 1;
    }
    return cols;
}

static inline size_t mpsh_utf8_prev_char_len(const char *buf, size_t pos, size_t min_pos) {
    if (pos <= min_pos) {
        return 0;
    }
    size_t total = 0;
    size_t cur = pos;
    while (cur > min_pos) {
        size_t start = cur - 1;
        size_t cont = 0;
        while (start > min_pos && cont < 3 && (((unsigned char)buf[start] & 0xc0) == 0x80)) {
            start--;
            cont++;
        }
        size_t n = 0;
        uint32_t cp = mpsh_utf8_decode(buf + start, cur - start, &n);
        if (n != cur - start) {
            /* Malformed tail byte: step back 1 byte */
            total += 1;
            break;
        }
        total += (cur - start);
        cur = start;
        if (mpsh_codepoint_width(cp) > 0 || cur <= min_pos) {
            break;
        }
    }
    return total;
}

static inline size_t mpsh_utf8_next_char_len(const char *buf, size_t pos, size_t max_len) {
    if (pos >= max_len) {
        return 0;
    }
    size_t n = 1;
    mpsh_utf8_decode(buf + pos, max_len - pos, &n);
    size_t end = pos + (n > 0 ? n : 1);
    /* Include any trailing zero-width combining marks attached to this base character */
    while (end < max_len) {
        size_t cn = 1;
        uint32_t cp = mpsh_utf8_decode(buf + end, max_len - end, &cn);
        if (cn == 0 || mpsh_codepoint_width(cp) > 0 || cp < 0x80) {
            break;
        }
        end += cn;
    }
    return end - pos;
}

#endif /* MPSH_PLATFORM_H */
