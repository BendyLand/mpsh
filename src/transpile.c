#define _GNU_SOURCE
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mpsh.h"

/* ==========================================================================
 * Lexing & Balanced Delimiter Helpers
 * ========================================================================== */

static inline bool is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static inline bool is_ident_cont(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* Emit a safely escaped Python string literal using quote_char (' or ") */
static void emit_py_str_lit(mpsh_buf_t *out, const char *s, size_t len, char quote_char) {
    mpsh_buf_push(out, quote_char);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == (unsigned char)quote_char) {
            mpsh_buf_push(out, '\\');
            mpsh_buf_push(out, quote_char);
        } else if (c == '\\') {
            mpsh_buf_puts(out, "\\\\");
        } else if (c == '\n') {
            mpsh_buf_puts(out, "\\n");
        } else if (c == '\r') {
            mpsh_buf_puts(out, "\\r");
        } else if (c == '\t') {
            mpsh_buf_puts(out, "\\t");
        } else if (c < 0x20) {
            mpsh_buf_printf(out, "\\x%02x", c);
        } else {
            mpsh_buf_push(out, (char)c);
        }
    }
    mpsh_buf_push(out, quote_char);
}

/* Advance past a Python string literal starting at s[i] (s[i] is ' or ") */
static size_t skip_quoted_literal(const char *s, size_t len, size_t i) {
    char q = s[i];
    bool triple = (i + 2 < len && s[i + 1] == q && s[i + 2] == q);
    if (triple) {
        i += 3;
        while (i < len) {
            if (s[i] == '\\' && i + 1 < len) {
                i += 2;
                continue;
            }
            if (i + 2 < len && s[i] == q && s[i + 1] == q && s[i + 2] == q) {
                return i + 3;
            }
            i++;
        }
        return len;
    }
    i++;
    while (i < len) {
        if (s[i] == '\\' && i + 1 < len) {
            i += 2;
            continue;
        }
        if (s[i] == q) {
            return i + 1;
        }
        i++;
    }
    return len;
}

/* Find matching closing bracket/paren/brace starting after opener at s[start] */
static size_t find_matching_closer(const char *s, size_t len, size_t start, char opener, char closer) {
    int depth = 1;
    size_t i = start;
    while (i < len && depth > 0) {
        if (s[i] == '\'' || s[i] == '"') {
            i = skip_quoted_literal(s, len, i);
            continue;
        }
        if (s[i] == '`') {
            i++;
            while (i < len && s[i] != '`') {
                if (s[i] == '\\' && i + 1 < len) {
                    i++;
                }
                i++;
            }
            if (i < len) {
                i++;
            }
            continue;
        }
        if (s[i] == '#' && opener != '(' && opener != '[') {
            /* Inside { ... } or Python blocks, skip comments to newline */
            while (i < len && s[i] != '\n') {
                i++;
            }
            continue;
        }
        if (s[i] == opener) {
            depth++;
        } else if (s[i] == closer) {
            depth--;
            if (depth == 0) {
                return i;
            }
        } else if (opener != '(' && s[i] == '(') {
            /* Also respect nested () inside [] or {} so `![echo @(a[0])]` works! */
            size_t sub = find_matching_closer(s, len, i + 1, '(', ')');
            i = (sub < len) ? sub + 1 : len;
            continue;
        } else if (opener != '[' && s[i] == '[') {
            size_t sub = find_matching_closer(s, len, i + 1, '[', ']');
            i = (sub < len) ? sub + 1 : len;
            continue;
        } else if (opener != '{' && s[i] == '{') {
            size_t sub = find_matching_closer(s, len, i + 1, '{', '}');
            i = (sub < len) ? sub + 1 : len;
            continue;
        }
        i++;
    }
    return i;
}

/* ==========================================================================
 * Block-Local Variable Tracker (for disambiguating local math vs shell inside def/for)
 * ========================================================================== */

static size_t measure_line_indent(const char *s, size_t len) {
    size_t cols = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == ' ') cols++;
        else if (s[i] == '\t') cols += 4 - (cols % 4);
        else break;
    }
    return cols;
}

typedef struct {
    char *name;
    size_t scope_depth;
} local_var_entry_t;

typedef struct {
    local_var_entry_t *entries;
    size_t len;
    size_t cap;
    char **deleted_globals;
    size_t del_len;
    size_t del_cap;
    size_t scope_indents[64];
    size_t scope_sp;
} local_vars_t;

static void locals_unmark_deleted_global(local_vars_t *lv, const char *name, size_t nlen) {
    for (size_t i = 0; i < lv->del_len; i++) {
        if (strlen(lv->deleted_globals[i]) == nlen && memcmp(lv->deleted_globals[i], name, nlen) == 0) {
            free(lv->deleted_globals[i]);
            lv->deleted_globals[i] = lv->deleted_globals[--lv->del_len];
            return;
        }
    }
}

static bool locals_is_deleted_global(const local_vars_t *lv, const char *name, size_t nlen) {
    if (!lv) return false;
    for (size_t i = 0; i < lv->del_len; i++) {
        if (strlen(lv->deleted_globals[i]) == nlen && memcmp(lv->deleted_globals[i], name, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static void locals_add_at_depth(local_vars_t *lv, const char *name, size_t nlen, size_t depth) {
    if (nlen == 0) {
        return;
    }
    if (depth == 0) {
        locals_unmark_deleted_global(lv, name, nlen);
    }
    for (size_t i = 0; i < lv->len; i++) {
        if (lv->entries[i].scope_depth == depth &&
            strlen(lv->entries[i].name) == nlen &&
            memcmp(lv->entries[i].name, name, nlen) == 0) {
            return;
        }
    }
    if (lv->len + 1 > lv->cap) {
        lv->cap = lv->cap ? lv->cap * 2 : 16;
        lv->entries = realloc(lv->entries, lv->cap * sizeof(local_var_entry_t));
    }
    lv->entries[lv->len].name = strndup(name, nlen);
    lv->entries[lv->len].scope_depth = depth;
    lv->len++;
}

static void locals_remove_at_depth(local_vars_t *lv, const char *name, size_t nlen, size_t depth) {
    for (size_t i = 0; i < lv->len; ) {
        if (lv->entries[i].scope_depth == depth &&
            strlen(lv->entries[i].name) == nlen &&
            memcmp(lv->entries[i].name, name, nlen) == 0) {
            free(lv->entries[i].name);
            lv->entries[i] = lv->entries[--lv->len];
        } else {
            i++;
        }
    }
    if (depth == 0 && !locals_is_deleted_global(lv, name, nlen)) {
        if (lv->del_len + 1 > lv->del_cap) {
            lv->del_cap = lv->del_cap ? lv->del_cap * 2 : 8;
            lv->deleted_globals = realloc(lv->deleted_globals, lv->del_cap * sizeof(char *));
        }
        lv->deleted_globals[lv->del_len++] = strndup(name, nlen);
    }
}

static void locals_pop_scopes_for_indent(local_vars_t *lv, size_t line_indent) {
    while (lv->scope_sp > 0 && line_indent <= lv->scope_indents[lv->scope_sp - 1]) {
        lv->scope_sp--;
    }
    for (size_t i = 0; i < lv->len; ) {
        if (lv->entries[i].scope_depth > lv->scope_sp) {
            free(lv->entries[i].name);
            lv->entries[i] = lv->entries[--lv->len];
        } else {
            i++;
        }
    }
}

static bool locals_has(const local_vars_t *lv, const char *name, size_t nlen) {
    if (!lv) {
        return false;
    }
    for (size_t i = 0; i < lv->len; i++) {
        if (strlen(lv->entries[i].name) == nlen && memcmp(lv->entries[i].name, name, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static void locals_free(local_vars_t *lv) {
    for (size_t i = 0; i < lv->len; i++) {
        free(lv->entries[i].name);
    }
    free(lv->entries);
    for (size_t i = 0; i < lv->del_len; i++) {
        free(lv->deleted_globals[i]);
    }
    free(lv->deleted_globals);
    memset(lv, 0, sizeof(*lv));
}

/* Harvest simple / tuple target identifiers in `s[0..end)` (`a, (b, *c)` -> `a`, `b`, `c`) */
static void harvest_target_idents(local_vars_t *lv, const char *s, size_t end, size_t depth, bool remove_mode) {
    size_t p = 0;
    while (p < end) {
        while (p < end && (s[p] == ' ' || s[p] == '\t' || s[p] == '(' || s[p] == ')' ||
                           s[p] == '[' || s[p] == ']' || s[p] == ',' || s[p] == '*')) {
            p++;
        }
        if (p >= end || !is_ident_start(s[p])) {
            break;
        }
        size_t ns = p;
        while (p < end && is_ident_cont(s[p])) {
            p++;
        }
        /* Ignore attribute/subscript assignments like `obj.attr = 1` or `arr[0] = 1` */
        if (p < end && (s[p] == '.' || s[p] == '[')) {
            while (p < end && s[p] != ',') {
                if (s[p] == '[' || s[p] == '(') {
                    char cl_ch = (s[p] == '[') ? ']' : ')';
                    size_t cl = find_matching_closer(s, end, p + 1, s[p], cl_ch);
                    p = (cl < end) ? (cl + 1) : end;
                } else {
                    p++;
                }
            }
            continue;
        }
        if (remove_mode) {
            locals_remove_at_depth(lv, s + ns, p - ns, depth);
        } else {
            locals_add_at_depth(lv, s + ns, p - ns, depth);
        }
    }
}

static void harvest_locals_from_py_line(local_vars_t *lv, const char *s, size_t len, size_t line_indent) {
    size_t cur_depth = lv->scope_sp;
    size_t i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }
    if (i + 6 <= len && strncmp(s + i, "async ", 6) == 0) {
        i += 6;
        while (i < len && s[i] == ' ') {
            i++;
        }
    }
    /* def fname(p1, p2=..., *args, **kw): */
    if (i + 4 < len && strncmp(s + i, "def ", 4) == 0 && is_ident_start(s[i + 4])) {
        i += 4;
        while (i < len && s[i] == ' ') {
            i++;
        }
        size_t ns = i;
        while (i < len && is_ident_cont(s[i])) {
            i++;
        }
        locals_add_at_depth(lv, s + ns, i - ns, cur_depth);
        size_t inner_depth = cur_depth;
        if (lv->scope_sp < 64) {
            lv->scope_indents[lv->scope_sp++] = line_indent;
            inner_depth = lv->scope_sp;
        }
        while (i < len && s[i] != '(') {
            i++;
        }
        if (i < len && s[i] == '(') {
            size_t cl = find_matching_closer(s, len, i + 1, '(', ')');
            size_t p = i + 1;
            bool expect_param = true;
            int depth = 0;
            while (p < cl) {
                if (s[p] == '(' || s[p] == '[' || s[p] == '{') {
                    depth++;
                    p++;
                } else if (s[p] == ')' || s[p] == ']' || s[p] == '}') {
                    depth--;
                    p++;
                } else if (depth == 0 && s[p] == ',') {
                    expect_param = true;
                    p++;
                } else if (depth == 0 && (s[p] == '=' || s[p] == ':')) {
                    expect_param = false;
                    p++;
                } else if (depth == 0 && expect_param && is_ident_start(s[p])) {
                    size_t ps = p;
                    while (p < cl && is_ident_cont(s[p])) {
                        p++;
                    }
                    locals_add_at_depth(lv, s + ps, p - ps, inner_depth);
                    expect_param = false;
                } else {
                    p++;
                }
            }
        }
        return;
    }
    /* class CName... */
    if (i + 6 < len && strncmp(s + i, "class ", 6) == 0 && is_ident_start(s[i + 6])) {
        i += 6;
        while (i < len && s[i] == ' ') {
            i++;
        }
        size_t ns = i;
        while (i < len && is_ident_cont(s[i])) {
            i++;
        }
        locals_add_at_depth(lv, s + ns, i - ns, cur_depth);
        if (lv->scope_sp < 64) {
            lv->scope_indents[lv->scope_sp++] = line_indent;
        }
        return;
    }
    /* for a, b in ...: */
    if (i + 4 < len && strncmp(s + i, "for ", 4) == 0) {
        i += 4;
        while (i < len) {
            while (i < len && (s[i] == ' ' || s[i] == '(' || s[i] == ')' || s[i] == ',' || s[i] == '*')) {
                i++;
            }
            if (i + 3 <= len && strncmp(s + i, "in ", 3) == 0) {
                break;
            }
            if (is_ident_start(s[i])) {
                size_t ns = i;
                while (i < len && is_ident_cont(s[i])) {
                    i++;
                }
                locals_add_at_depth(lv, s + ns, i - ns, cur_depth);
            } else {
                break;
            }
        }
        return;
    }
    /* del a, b */
    if (i + 4 < len && strncmp(s + i, "del ", 4) == 0) {
        size_t p = i + 4;
        while (p < len && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p < len && s[p] != '$') {
            harvest_target_idents(lv, s + p, len - p, cur_depth, true);
        }
        return;
    }
    /* import a, b as c  /  from pkg import a, b as c */
    if ((i + 7 < len && strncmp(s + i, "import ", 7) == 0) ||
        (i + 5 < len && strncmp(s + i, "from ", 5) == 0)) {
        size_t p = i;
        if (strncmp(s + i, "from ", 5) == 0) {
            const char *imp = strstr(s + i, " import ");
            if (!imp || (size_t)(imp - s) >= len) return;
            p = (size_t)(imp - s) + 8;
        } else {
            p = i + 7;
        }
        while (p < len) {
            while (p < len && (s[p] == ' ' || s[p] == '\t' || s[p] == '(' || s[p] == ')' || s[p] == ',')) p++;
            if (p >= len || s[p] == '#' || s[p] == '*') break;
            if (!is_ident_start(s[p])) break;
            size_t first_s = p;
            while (p < len && is_ident_cont(s[p])) p++;
            size_t first_e = p;
            while (p < len && s[p] == '.') {
                p++;
                while (p < len && is_ident_cont(s[p])) p++;
            }
            while (p < len && s[p] == ' ') p++;
            if (p + 3 < len && strncmp(s + p, "as ", 3) == 0) {
                p += 3;
                while (p < len && s[p] == ' ') p++;
                size_t as_s = p;
                while (p < len && is_ident_cont(s[p])) p++;
                if (p > as_s) {
                    locals_add_at_depth(lv, s + as_s, p - as_s, cur_depth);
                }
            } else {
                locals_add_at_depth(lv, s + first_s, first_e - first_s, cur_depth);
            }
            while (p < len && s[p] != ',') p++;
        }
        return;
    }
    /* with ... as var:  /  except ... as err: */
    if ((i + 5 < len && strncmp(s + i, "with ", 5) == 0) ||
        (i + 7 < len && strncmp(s + i, "except ", 7) == 0)) {
        int d = 0;
        for (size_t p = i; p + 4 < len; p++) {
            if (s[p] == '\'' || s[p] == '"') {
                p = skip_quoted_literal(s, len, p) - 1;
                continue;
            }
            if (s[p] == '(' || s[p] == '[' || s[p] == '{') d++;
            else if (s[p] == ')' || s[p] == ']' || s[p] == '}') d--;
            else if (d == 0 && (s[p] == ' ' || s[p] == '\t') &&
                     strncmp(s + p + 1, "as ", 3) == 0) {
                size_t ts = p + 4;
                size_t te = ts;
                int td = 0;
                while (te < len && !(td == 0 && (s[te] == ':' || s[te] == ','))) {
                    if (s[te] == '(' || s[te] == '[') td++;
                    else if (s[te] == ')' || s[te] == ']') td--;
                    te++;
                }
                harvest_target_idents(lv, s + ts, te - ts, cur_depth, false);
                p = te - 1;
            }
        }
        return;
    }
    /* Simple / tuple / augmented assignment: `a, b = ...` or `x += ...` */
    {
        int d = 0;
        for (size_t p = i; p < len; p++) {
            if (s[p] == '\'' || s[p] == '"') {
                p = skip_quoted_literal(s, len, p) - 1;
                continue;
            }
            if (s[p] == '#') break;
            if (s[p] == '(' || s[p] == '[' || s[p] == '{') d++;
            else if (s[p] == ')' || s[p] == ']' || s[p] == '}') d--;
            else if (d == 0) {
                if (s[p] == '=' && (p + 1 >= len || s[p + 1] != '=') &&
                    (p == i || !strchr("!<>=:", s[p - 1]))) {
                    size_t lhs_end = p;
                    if (lhs_end > i && strchr("+-*/%@&|^", s[lhs_end - 1])) {
                        lhs_end--;
                        if (lhs_end > i && (s[lhs_end - 1] == '*' || s[lhs_end - 1] == '/' ||
                                            s[lhs_end - 1] == '<' || s[lhs_end - 1] == '>')) {
                            lhs_end--;
                        }
                    }
                    harvest_target_idents(lv, s + i, lhs_end - i, cur_depth, false);
                    break;
                }
            }
        }
    }
}

/* ==========================================================================
 * Python Keyword & Operator Tables for Statement Disambiguation
 * ========================================================================== */

static bool is_python_stmt_keyword(const char *w, size_t len) {
    static const char *const kws[] = {
        "def", "class", "for", "while", "if", "elif", "else",
        "try", "except", "finally", "with", "return", "yield",
        "import", "from", "raise", "assert", "pass", "break", "continue",
        "global", "nonlocal", "del", "lambda", "async", "await",
        "not", "True", "False", "None", NULL
    };
    for (size_t i = 0; kws[i]; i++) {
        if (strlen(kws[i]) == len && memcmp(kws[i], w, len) == 0) {
            return true;
        }
    }
    return false;
}

static bool starts_with_py_assign_op(const char *s, size_t len) {
    if (len == 0) {
        return false;
    }
    if (s[0] == '=' && (len < 2 || s[1] != '=')) {
        return true;
    }
    if (len >= 2 && s[1] == '=' && strchr("+-*/%@&|^:", s[0]) != NULL) {
        return true;
    }
    if (len >= 3 && s[2] == '=' &&
        ((s[0] == '*' && s[1] == '*') || (s[0] == '/' && s[1] == '/') ||
         (s[0] == '<' && s[1] == '<') || (s[0] == '>' && s[1] == '>'))) {
        return true;
    }
    return false;
}

static bool starts_with_py_bin_or_word_op(const char *s, size_t len) {
    if (len == 0) {
        return false;
    }
    if (strchr("+-*/%<>&|^", s[0]) != NULL) {
        return true;
    }
    if (len >= 2 && ((s[0] == '=' && s[1] == '=') || (s[0] == '!' && s[1] == '='))) {
        return true;
    }
    static const char *const word_ops[] = { "and", "or", "in", "is", "not", "if", NULL };
    for (size_t i = 0; word_ops[i]; i++) {
        size_t wl = strlen(word_ops[i]);
        if (len >= wl && memcmp(s, word_ops[i], wl) == 0 &&
            (len == wl || !is_ident_cont(s[wl]))) {
            return true;
        }
    }
    return false;
}

/* Check if a single trimmed logical line contains any hybrid Xonsh/Python tokens
 * that prevent the pure-C shell fast path */
static bool line_has_hybrid_tokens(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            break;
        }
        if (s[i] == '`') {
            return true;
        }
        if (s[i] == '@' && i + 1 < len && (s[i + 1] == '(' || s[i + 1] == '$' || s[i + 1] == '!' || s[i + 1] == '.')) {
            return true;
        }
        if (s[i] == '$' && i + 1 < len && (s[i + 1] == '(' || s[i + 1] == '[')) {
            return true;
        }
        if (s[i] == '!' && i + 1 < len && (s[i + 1] == '(' || s[i + 1] == '[')) {
            return true;
        }
        if (s[i] == '$' && i + 1 < len && s[i + 1] == '{') {
            /* Simple ${IDENT} is ok in pure shell; complex ${expr} needs Python */
            size_t j = i + 2;
            while (j < len && is_ident_cont(s[j])) {
                j++;
            }
            if (j <= i + 2 || j >= len || s[j] != '}') {
                return true;
            }
        }
        if (s[i] == '\'' || s[i] == '"') {
            /* Triple quotes go through transpiler */
            if (i + 2 < len && s[i + 1] == s[i] && s[i + 2] == s[i]) {
                return true;
            }
            /* f-string or p-string */
            if (i > 0 && (s[i - 1] == 'f' || s[i - 1] == 'F' || s[i - 1] == 'p' || s[i - 1] == 'P') &&
                (i == 1 || !is_ident_cont(s[i - 2]))) {
                return true;
            }
            i = skip_quoted_literal(s, len, i) - 1;
            continue;
        }
    }
    return false;
}

/* Determine whether a trimmed logical line [s, s+len) is a Shell statement or a Python statement! */
static bool is_shell_statement_line(const char *s, size_t len, const local_vars_t *locals, bool is_indented) {
    /* Trim trailing whitespace and trailing comment */
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    if (len == 0 || s[0] == '#') {
        return false;
    }

    /* Trailing ? / ?? help introspection (`$HOME?`, `range?`) -> Python transpiler */
    if (s[len - 1] == '?' && (len < 2 || (s[len - 2] != '/' && s[len - 2] != ' ' && s[len - 2] != '\t'))) {
        /* Note: `echo /?` has space before `/?`, while `ls *.?` has `.?`; introspection has ident or $IDENT before `?` */
        size_t q = len - 1;
        if (q > 0 && s[q - 1] == '?') {
            q--;
        }
        if (q > 0 && is_ident_cont(s[q - 1])) {
            /* Check if entire line before ? is a single chain like `$HOME` or `range.index` */
            bool all_chain = true;
            for (size_t k = 0; k < q; k++) {
                if (!(is_ident_cont(s[k]) || s[k] == '.' || (k == 0 && s[k] == '$'))) {
                    all_chain = false;
                    break;
                }
            }
            if (all_chain) {
                return false;
            }
        }
    }

    /* Explicit path prefixes: ./cmd, ../cmd, /bin/cmd, ~/bin/cmd */
    if ((s[0] == '.' && len >= 2 && s[1] == '/') ||
        (s[0] == '.' && len >= 3 && s[1] == '.' && s[2] == '/') ||
        s[0] == '/' ||
        (s[0] == '~' && (len == 1 || s[1] == '/' || is_ident_start(s[1])))) {
        return true;
    }

    /* Leading redirections: `< input.txt cat`, `> out.txt` */
    if (s[0] == '<' || s[0] == '>') {
        return true;
    }

    /* Subshell `(cd /tmp; ls)` vs Python tuple/grouping `(1 + 2)` */
    if (s[0] == '(') {
        size_t cl = find_matching_closer(s, len, 1, '(', ')');
        if (cl < len) {
            /* Check if after ')' there is a pipe or redirection: `(cat) < in.txt` or `(echo a) | grep a` */
            size_t after = cl + 1;
            while (after < len && (s[after] == ' ' || s[after] == '\t')) {
                after++;
            }
            if (after < len && (s[after] == '|' || s[after] == '<' || s[after] == '>')) {
                return true;
            }
            /* Or semicolon inside parens (valid in subshells, never valid inside Python parens!) */
            for (size_t k = 1; k < cl; k++) {
                if (s[k] == '\'' || s[k] == '"') {
                    k = skip_quoted_literal(s, cl, k) - 1;
                    continue;
                }
                if (s[k] == ';') {
                    return true;
                }
            }
        }
        return false;
    }

    /* Leading @: `@(cmd) args` or `@$(which ls)` -> Shell; `@.env`, `@@...`, `@decorator` -> Python */
    if (s[0] == '@') {
        if (len >= 2 && s[1] == '$') {
            return true;
        }
        if (len >= 2 && s[1] == '(') {
            size_t cl = find_matching_closer(s, len, 2, '(', ')');
            size_t after = (cl < len) ? cl + 1 : len;
            while (after < len && (s[after] == ' ' || s[after] == '\t')) {
                after++;
            }
            /* `@(cmd)` at statement start is shell unless followed by Python operator/assignment */
            if (after < len && (starts_with_py_assign_op(s + after, len - after) ||
                                s[after] == '.')) {
                return false;
            }
            return true;
        }
        return false;
    }

    /* Leading $:
     * - `$(...)`, `$[...]` at statement start -> Python expression (evaluates & returns str/None, allows `$(cmd).strip()`)
     * - `${expr} = ...` or `${expr}` -> Python expression unless followed by command args
     * - `$VAR = expr` / `$VAR += expr` -> Python env assignment!
     * - `$VAR=VAL cmd args` (inline env override followed by command!) -> Shell!
     * - `$CMD arg1 arg2` (where arg1 is not a Python operator) -> Shell!
     * - `$VAR` alone or `$VAR + "x"` or `$PATH.append(...)` -> Python!
     */
    if (s[0] == '$') {
        if (len >= 2 && (s[1] == '(' || s[1] == '[' || s[1] == '{')) {
            return false;
        }
        if (len >= 2 && is_ident_start(s[1])) {
            /* Scan sequence of inline `$K=V` prefixes */
            size_t p = 0;
            bool saw_inline_assign = false;
            while (p < len && s[p] == '$' && p + 1 < len && is_ident_start(s[p + 1])) {
                size_t ks = p + 1;
                size_t ke = ks;
                while (ke < len && is_ident_cont(s[ke])) {
                    ke++;
                }
                /* Only inline env override if `=` follows IMMEDIATELY with no space (`$FOO=bar cmd`) */
                if (ke < len && s[ke] == '=' && (ke + 1 >= len || s[ke + 1] != '=')) {
                    size_t vs = ke + 1;
                    size_t ve = vs;
                    while (ve < len && s[ve] != ' ' && s[ve] != '\t') {
                        if (s[ve] == '\'' || s[ve] == '"') {
                            ve = skip_quoted_literal(s, len, ve);
                        } else if (s[ve] == '(') {
                            size_t cl = find_matching_closer(s, len, ve + 1, '(', ')');
                            ve = (cl < len) ? cl + 1 : len;
                        } else {
                            ve++;
                        }
                    }
                    size_t nxt = ve;
                    while (nxt < len && (s[nxt] == ' ' || s[nxt] == '\t')) {
                        nxt++;
                    }
                    if (nxt < len && s[nxt] != '#') {
                        saw_inline_assign = true;
                        p = nxt;
                        if (s[p] == '$') {
                            continue;
                        }
                        /* Followed by a command! */
                        return true;
                    }
                    /* Standalone `$FOO=bar` with no command after it -> Python env assignment! */
                    return false;
                }
                break;
            }
            (void)saw_inline_assign;

            /* `$VAR ...` without immediate `=` */
            size_t ke = 1;
            while (ke < len && is_ident_cont(s[ke])) {
                ke++;
            }
            if (ke >= len) {
                return false; /* Bare `$HOME` -> Python expression */
            }
            if (s[ke] == '.' || s[ke] == '[' || s[ke] == '(') {
                return false; /* `$PATH.append(...)`, `$PATH[0]` -> Python */
            }
            size_t after = ke;
            while (after < len && (s[after] == ' ' || s[after] == '\t')) {
                after++;
            }
            if (after >= len || starts_with_py_assign_op(s + after, len - after) ||
                starts_with_py_bin_or_word_op(s + after, len - after) ||
                s[after] == ',' || s[after] == ';') {
                return false;
            }
            return true; /* `$EDITOR file.txt` -> Shell! */
        }
        return false;
    }

    /* Leading `!(...)` or `![...]` -> Python expression (handles `!(ls) == 0`, `![a] && ![b]`, `r = ![ls]`) */
    if (s[0] == '!' && len >= 2 && (s[1] == '(' || s[1] == '[')) {
        return false;
    }

    /* Literals starting with digit, quote, `[`, `{`, backtick -> Python */
    if (!is_ident_start(s[0])) {
        return false;
    }

    /* Identifier start! Extract pure Python identifier prefix `id0` */
    size_t id_end = 0;
    while (id_end < len && is_ident_cont(s[id_end])) {
        id_end++;
    }

    /* Python keywords (`def`, `for`, `if`, `return`, `import`, `del`, `match`, `case`, etc.) */
    if (is_python_stmt_keyword(s, id_end)) {
        if (id_end == len || !is_ident_cont(s[id_end])) {
            return false;
        }
    }
    /* Soft keywords `match` / `case`: only Python keywords if followed by expr and `:` at end of header! */
    if ((id_end == 5 && memcmp(s, "match", 5) == 0) || (id_end == 4 && memcmp(s, "case", 4) == 0)) {
        if (s[len - 1] == ':') {
            return false;
        }
    }

    /* String/path prefixes: r'...', b'...', f'...', p'...', pf'...', g`...`, r`...`, m`...` */
    if (id_end <= 2 && id_end < len && (s[id_end] == '\'' || s[id_end] == '"' || s[id_end] == '`')) {
        bool all_prefix = true;
        for (size_t k = 0; k < id_end; k++) {
            if (!strchr("rRbBfFpPgGmM", s[k])) {
                all_prefix = false;
                break;
            }
        }
        if (all_prefix) {
            return false;
        }
    }

    /* Check scope of `id0` in MicroPython C dictionaries & current block locals! */
    bool is_builtin_only = false;
    bool in_mp_scope = mpsh_is_in_python_scope(s, id_end, &is_builtin_only);
    bool in_locals = locals_has(locals, s, id_end);
    bool is_del_global = locals_is_deleted_global(locals, s, id_end);
    bool in_user_py_scope = in_locals || (!is_del_global && in_mp_scope && !is_builtin_only);
    bool is_cmd_alias_or_builtin = mpsh_is_alias(s, id_end) || mpsh_is_shell_builtin(s, id_end);

    /* Character immediately following `id0` (no intervening whitespace) */
    if (id_end < len && s[id_end] != ' ' && s[id_end] != '\t') {
        char ch = s[id_end];
        /* Hyphenated/slashed command name without space: `apt-get update`, `pkg-config --libs`, `bin/tool` */
        if (ch == '/') {
            /* `bin/tool` vs `a/b` Python division: disambiguate via MicroPython C scope lookup */
            return !in_user_py_scope;
        }
        if (ch == '-' && id_end + 1 < len && (isalnum((unsigned char)s[id_end + 1]) || s[id_end + 1] == '-')) {
            /* `git-lfs` vs `a-b`: if `id0` is not a user Python variable, it's a hyphenated command! */
            if (!in_user_py_scope) {
                return true;
            }
            return false;
        }
        if (ch == '!') {
            /* Macro call `f!(...)` if f in user python scope, otherwise subproc bang `echo!x` */
            if (id_end + 1 < len && s[id_end + 1] == '(' && in_user_py_scope) {
                return false;
            }
            return true;
        }
        if (ch == ';') {
            /* `ls; pwd` vs `x; y` */
            if (is_cmd_alias_or_builtin) {
                return true;
            }
            return !in_user_py_scope;
        }
        if (ch == '|' || ch == '&' || ch == '>' || ch == '<') {
            if (!in_user_py_scope) {
                return true;
            }
        }
        /* `foo(...)`, `foo[...]`, `foo.bar`, `x: int = 1`, `a, b = 1, 2`, `x=1` -> Python! */
        return false;
    }

    /* Whitespace (or EOL) follows `id0` */
    size_t after = id_end;
    while (after < len && (s[after] == ' ' || s[after] == '\t')) {
        after++;
    }

    /* Case 1: Bare single-token line (e.g. `ls`, `pwd`, `x`, `id`, `len`) */
    if (after >= len) {
        if (is_cmd_alias_or_builtin && !in_user_py_scope) {
            return true;
        }
        if (in_user_py_scope) {
            return false;
        }
        char *cmd_name = strndup(s, id_end);
        bool on_path = mpsh_resolve_executable(cmd_name, NULL, 0);
        free(cmd_name);
        if (on_path) {
            return true; /* Includes bare builtins on PATH like `id`, `dir`, `zip` per Xonsh! */
        }
        if (in_mp_scope) {
            return false; /* Pure Python builtin like `len`, `list`, `int` */
        }
        /* Unknown bare identifier: inside an indented Python function body keep as Python NameError;
         * at top-level shell prompt dispatch as shell command (prints command not found). */
        return !is_indented;
    }

    /* Case 2: Assignment after `id0` (`x = 10`, `ls = 10`, `a += 1`, `a, b = 1, 2`) -> Python! */
    if (starts_with_py_assign_op(s + after, len - after) || s[after] == ',') {
        /* Wait: `echo ,` has `echo` followed by `,`! Check if `,` is tuple unpack `a, b = ...`! */
        if (s[after] == ',') {
            /* Scan for `=` outside brackets to see if tuple assignment `a, b = ...` */
            for (size_t k = after + 1; k < len; k++) {
                if (s[k] == '=' && (k + 1 >= len || s[k + 1] != '=') && s[k - 1] != '!' && s[k - 1] != '<' && s[k - 1] != '>') {
                    return false;
                }
            }
            if (in_user_py_scope) {
                return false; /* Python tuple expression `a, b` */
            }
            return true; /* `echo ,`! */
        }
        return false;
    }

    /* Case 3: `id0` is a live user variable in Python scope (`ls = 10; ls - 5`, `a + b`, `x == 1`) */
    if (in_user_py_scope) {
        if (starts_with_py_bin_or_word_op(s + after, len - after) ||
            s[after] == '(' || s[after] == '[' || s[after] == ';') {
            return false;
        }
    }

    /* Case 4: `id0` is a Python builtin ONLY (e.g. `print ("hi")` vs `id $(whoami)` vs `id -u`) */
    if (in_mp_scope && is_builtin_only && !is_cmd_alias_or_builtin) {
        if (s[after] == '(') {
            return false; /* `print ("hi")` */
        }
        if (starts_with_py_bin_or_word_op(s + after, len - after)) {
            /* Check if executable exists on PATH (like `id -u` or `zip --help` vs `int + 1`) */
            char *cmd_name = strndup(s, id_end);
            bool on_path = mpsh_resolve_executable(cmd_name, NULL, 0);
            free(cmd_name);
            if (!on_path) {
                return false;
            }
            /* `id -u` or `zip --help`: if `-flag`, it's a CLI flag if flag ident isn't in user scope! */
            if (s[after] == '-') {
                size_t fs = after + 1;
                if (fs < len && s[fs] == '-') {
                    return true; /* `zip --help` */
                }
                if (fs < len && is_ident_start(s[fs])) {
                    size_t fe = fs;
                    while (fe < len && is_ident_cont(s[fe])) {
                        fe++;
                    }
                    bool fb = false;
                    if (!locals_has(locals, s + fs, fe - fs) && !mpsh_is_in_python_scope(s + fs, fe - fs, &fb)) {
                        return true; /* `id -u`! */
                    }
                }
            }
            return false;
        }
    }

    /* Otherwise (`git status`, `ls -l`, `touch @(f)`, `mkdir -p build`, `id $(whoami)`): Shell! */
    return true;
}

/* ==========================================================================
 * Mutual Recursive Transpiler: Python Expressions <-> Subprocess Specs
 * ========================================================================== */

static void transpile_py_segment(const char *s, size_t len, mpsh_buf_t *out, char pref_quote);
static size_t transpile_subproc_body(const char *s, size_t len, size_t start,
                                     char close_ch, mpsh_buf_t *out_list_py, char **out_decorator);

/* Match shell operator inside subprocess body */
static size_t match_subproc_op(const char *s, size_t len, size_t i, char close_ch, char *op_buf, size_t op_sz) {
    if (i >= len || (close_ch != '\0' && s[i] == close_ch)) {
        return 0;
    }
    static const char *const ops[] = {
        "err>&1", "out>&2", "err>out", "out>err",
        "err>>", "out>>", "all>>",
        "err>p", "all>p", "err>o", "err>1", "out>e", "out>2",
        "e>&1", "o>&2", "2>&1", "1>&2", "e>out", "o>err", "2>out", "1>err",
        "err>", "out>", "all>", "&>>", "o>>", "e>>", "a>>", "1>>", "2>>",
        "e>p", "2>p", "a>p", "&>p", "e>o", "e>1", "2>o", "2>1", "o>e", "o>2", "1>e", "1>2",
        "&&", "||", ">>", "&>", "o>", "e>", "a>", "1>", "2>",
        "|", ";", "&", "<", ">", NULL
    };
    for (size_t k = 0; ops[k]; k++) {
        const char *m = ops[k];
        size_t ml = strlen(m);
        if (i + ml <= len && memcmp(s + i, m, ml) == 0) {
            snprintf(op_buf, op_sz, "%s", m);
            return ml;
        }
    }
    return 0;
}

/* Parse a backtick glob starting at `prefix_start` where backtick is at `bt_pos`.
 * Emits `__sh_glob('kind', ...)` or `func(...)` and returns index past closing '`'. */
static size_t transpile_backtick_glob(const char *s, size_t len, size_t prefix_start, size_t bt_pos,
                                      mpsh_buf_t *out, char pref_quote, bool wrap_at_for_custom) {
    size_t pat_start = bt_pos + 1;
    size_t p = pat_start;
    while (p < len && s[p] != '`') {
        if (s[p] == '\\' && p + 1 < len && s[p + 1] == '`') {
            p += 2;
            continue;
        }
        p++;
    }
    size_t pat_len = p - pat_start;
    size_t next_i = (p < len && s[p] == '`') ? (p + 1) : len;

    /* Custom `@func`pattern`` */
    if (s[prefix_start] == '@') {
        if (wrap_at_for_custom) {
            mpsh_buf_puts(out, "__sh_at(");
        }
        mpsh_buf_append(out, s + prefix_start + 1, bt_pos - (prefix_start + 1));
        mpsh_buf_push(out, '(');
        emit_py_str_lit(out, s + pat_start, pat_len, pref_quote);
        mpsh_buf_push(out, ')');
        if (wrap_at_for_custom) {
            mpsh_buf_push(out, ')');
        }
        return next_i;
    }

    bool has_f = false, has_g = false, has_m = false, has_p = false;
    for (size_t k = prefix_start; k < bt_pos; k++) {
        char c = (char)tolower((unsigned char)s[k]);
        if (c == 'f') has_f = true;
        else if (c == 'g') has_g = true;
        else if (c == 'm') has_m = true;
        else if (c == 'p') has_p = true;
    }

    char kind[8] = {0};
    size_t ki = 0;
    if (has_p) kind[ki++] = 'p';
    if (has_m) kind[ki++] = 'm';
    else if (has_g) kind[ki++] = 'g';
    else kind[ki++] = 'r';
    kind[ki] = '\0';

    mpsh_buf_puts(out, "__sh_glob(");
    emit_py_str_lit(out, kind, ki, pref_quote);
    mpsh_buf_puts(out, ", ");
    if (has_f) {
        /* Format as f-string with Xonsh expressions inside {...} transpiled! */
        mpsh_buf_t fsrc;
        mpsh_buf_init(&fsrc);
        mpsh_buf_push(&fsrc, 'f');
        mpsh_buf_push(&fsrc, pref_quote);
        for (size_t k = 0; k < pat_len; k++) {
            if (s[pat_start + k] == pref_quote || s[pat_start + k] == '\\') {
                mpsh_buf_push(&fsrc, '\\');
            }
            mpsh_buf_push(&fsrc, s[pat_start + k]);
        }
        mpsh_buf_push(&fsrc, pref_quote);
        transpile_py_segment(fsrc.data, fsrc.len, out, pref_quote);
        mpsh_buf_free(&fsrc);
    } else {
        emit_py_str_lit(out, s + pat_start, pat_len, pref_quote);
    }
    mpsh_buf_push(out, ')');
    return next_i;
}

typedef struct {
    char *code;
    bool is_pure_unquoted_lit;
    bool is_pure_quoted_lit;
    char *raw_lit;
    size_t raw_lit_len;
} word_part_t;

/* Transpile a subprocess body up to `close_ch` ('\0', ')', or ']') into a Python list literal `[...]` */
static size_t transpile_subproc_body(const char *s, size_t len, size_t start,
                                     char close_ch, mpsh_buf_t *out_list_py, char **out_decorator) {
    if (out_decorator) {
        *out_decorator = NULL;
    }
    mpsh_buf_push(out_list_py, '[');
    bool first_item = true;
    bool stage_at_start = true;
    size_t i = start;

    /* Check for Xonsh command decorator at start of $(@lines ...) / $(@json ...) / !(@thread ...) */
    while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) {
        i++;
    }
    if (i + 1 < len && s[i] == '@' && is_ident_start(s[i + 1])) {
        size_t ds = i + 1;
        size_t de = ds;
        while (de < len && is_ident_cont(s[de])) {
            de++;
        }
        if (de >= len || s[de] == ' ' || s[de] == '\t') {
            size_t dlen = de - ds;
            if ((dlen == 5 && memcmp(s + ds, "lines", 5) == 0) ||
                (dlen == 4 && memcmp(s + ds, "json", 4) == 0)) {
                if (out_decorator) {
                    *out_decorator = strndup(s + ds, dlen);
                }
                i = de;
            } else if ((dlen == 6 && memcmp(s + ds, "thread", 6) == 0) ||
                       (dlen == 8 && memcmp(s + ds, "unthread", 8) == 0)) {
                i = de; /* No-op threading hint decorator */
            }
        }
    }

    while (i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' ||
                           (close_ch != '\0' && s[i] == '\n'))) {
            i++;
        }
        if (i >= len) {
            break;
        }
        if (close_ch != '\0' && s[i] == close_ch) {
            i++;
            break;
        }
        if (close_ch == '\0' && (s[i] == '\n' || s[i] == '#')) {
            break;
        }
        /* Line continuation `\` + `# comment` + newline inside $(...) */
        if (s[i] == '\\' && i + 1 < len && s[i + 1] == '\n') {
            i += 2;
            continue;
        }
        if (s[i] == '#' && close_ch != '\0') {
            while (i < len && s[i] != '\n' && s[i] != close_ch) {
                i++;
            }
            continue;
        }

        /* 1. Subshell `( ... )` at start of stage */
        if (stage_at_start && s[i] == '(') {
            size_t cl = find_matching_closer(s, len, i + 1, '(', ')');
            if (!first_item) mpsh_buf_puts(out_list_py, ", ");
            first_item = false;
            mpsh_buf_puts(out_list_py, "(None, 'SUBSHELL', ");
            emit_py_str_lit(out_list_py, s + i + 1, cl - (i + 1), '\'');
            mpsh_buf_push(out_list_py, ')');
            stage_at_start = false;
            i = (cl < len) ? (cl + 1) : len;
            continue;
        }

        /* 2. Operators & Redirections */
        char op_buf[16];
        size_t oplen = match_subproc_op(s, len, i, close_ch, op_buf, sizeof(op_buf));
        if (oplen > 0) {
            i += oplen;
            if (!first_item) mpsh_buf_puts(out_list_py, ", ");
            first_item = false;
            mpsh_buf_puts(out_list_py, "(None, ");
            emit_py_str_lit(out_list_py, op_buf, strlen(op_buf), '\'');
            mpsh_buf_push(out_list_py, ')');
            if (strcmp(op_buf, "|") == 0 || strcmp(op_buf, "&&") == 0 ||
                strcmp(op_buf, "||") == 0 || strcmp(op_buf, ";") == 0 ||
                strcmp(op_buf, "&") == 0) {
                stage_at_start = true;
            }
            continue;
        }

        /* 3. Inline `$KEY=VAL` env override before command */
        if (stage_at_start && s[i] == '$' && i + 1 < len && is_ident_start(s[i + 1])) {
            size_t ks = i + 1, ke = ks;
            while (ke < len && is_ident_cont(s[ke])) {
                ke++;
            }
            if (ke < len && s[ke] == '=' && (ke + 1 >= len || s[ke + 1] != '=')) {
                size_t vs = ke + 1;
                size_t ve = vs;
                while (ve < len && s[ve] != ' ' && s[ve] != '\t' && s[ve] != '\n' &&
                       (close_ch == '\0' || s[ve] != close_ch)) {
                    if (s[ve] == '\'' || s[ve] == '"') {
                        ve = skip_quoted_literal(s, len, ve);
                    } else if (s[ve] == '(') {
                        size_t cl = find_matching_closer(s, len, ve + 1, '(', ')');
                        ve = (cl < len) ? cl + 1 : len;
                    } else {
                        ve++;
                    }
                }
                if (!first_item) mpsh_buf_puts(out_list_py, ", ");
                first_item = false;
                mpsh_buf_puts(out_list_py, "(None, 'ENV', ");
                emit_py_str_lit(out_list_py, s + ks, ke - ks, '\'');
                mpsh_buf_puts(out_list_py, ", ");
                /* Value expression: could be `'foo'`, `True`, `False`, `None`, `@.env.DELETE_VAR`, `2`, `bar` */
                size_t vlen = ve - vs;
                if (vlen == 0) {
                    mpsh_buf_puts(out_list_py, "''");
                } else if (s[vs] == '\'' || s[vs] == '"' || s[vs] == '@' || s[vs] == '$' ||
                           isdigit((unsigned char)s[vs]) ||
                           (vlen == 4 && memcmp(s + vs, "True", 4) == 0) ||
                           (vlen == 5 && memcmp(s + vs, "False", 5) == 0) ||
                           (vlen == 4 && memcmp(s + vs, "None", 4) == 0)) {
                    if (vlen >= 2 && s[vs] == '@' && s[vs + 1] == '(') {
                        size_t cl = find_matching_closer(s, ve, vs + 2, '(', ')');
                        transpile_py_segment(s + vs + 2, cl - (vs + 2), out_list_py, '\'');
                    } else {
                        transpile_py_segment(s + vs, vlen, out_list_py, '\'');
                    }
                } else {
                    emit_py_str_lit(out_list_py, s + vs, vlen, '\'');
                }
                mpsh_buf_push(out_list_py, ')');
                i = ve;
                continue;
            }
        }

        /* 4. Subprocess `!` raw-rest-of-command macro (`echo ! x + y`) */
        if (!stage_at_start && s[i] == '!') {
            i++;
            while (i < len && (s[i] == ' ' || s[i] == '\t')) {
                i++;
            }
            size_t end = i;
            if (close_ch != '\0') {
                char op_ch = (close_ch == ')') ? '(' : '[';
                end = find_matching_closer(s, len, i, op_ch, close_ch);
            } else {
                while (end < len && s[end] != '\n') {
                    end++;
                }
            }
            size_t trim_end = end;
            while (trim_end > i && (s[trim_end - 1] == ' ' || s[trim_end - 1] == '\t' || s[trim_end - 1] == '\r')) {
                trim_end--;
            }
            if (!first_item) mpsh_buf_puts(out_list_py, ", ");
            first_item = false;
            emit_py_str_lit(out_list_py, s + i, trim_end - i, '\'');
            i = (close_ch != '\0' && end < len) ? (end + 1) : end;
            break;
        }

        /* 5. Standalone backtick glob argument (`` `...` ``, ``g`...` ``, ``r`...` ``, ``@foo`...` ``) */
        {
            size_t bt = i;
            if (s[bt] == '@') {
                bt++;
                while (bt < len && is_ident_cont(s[bt])) bt++;
            } else {
                while (bt < len && bt - i <= 3 && strchr("rRgGmMpPfF", s[bt])) bt++;
            }
            if (bt < len && s[bt] == '`' && (bt == i || s[i] == '@' || bt - i <= 3)) {
                if (!first_item) mpsh_buf_puts(out_list_py, ", ");
                first_item = false;
                i = transpile_backtick_glob(s, len, i, bt, out_list_py, '\'', true);
                stage_at_start = false;
                continue;
            }
        }

        /* 6. Parse a general/compound subprocess word into 1 or more adjacent parts! */
        word_part_t *parts = NULL;
        size_t n_parts = 0, cap_parts = 0;
        bool hit_inline_bang = false;

        #define PUSH_PART(code_str, unq, quo, rlit, rlen) do { \
            if (n_parts + 1 > cap_parts) { \
                cap_parts = cap_parts ? cap_parts * 2 : 4; \
                parts = realloc(parts, cap_parts * sizeof(word_part_t)); \
            } \
            parts[n_parts].code = (code_str); \
            parts[n_parts].is_pure_unquoted_lit = (unq); \
            parts[n_parts].is_pure_quoted_lit = (quo); \
            parts[n_parts].raw_lit = (rlit); \
            parts[n_parts].raw_lit_len = (rlen); \
            n_parts++; \
        } while (0)

        while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') {
            if (close_ch != '\0' && s[i] == close_ch) {
                break;
            }
            if (s[i] == ';' || s[i] == '|' || s[i] == '&' || s[i] == '<' || s[i] == '>') {
                break;
            }
            /* Inline `!` bang immediately attached to word (`echo!x`, `echo -n!x`, `timeit!!!!`) */
            if (s[i] == '!' && (n_parts > 0 || !stage_at_start)) {
                hit_inline_bang = true;
                break;
            }

            /* @!(expr) raw source macro */
            if (i + 2 < len && s[i] == '@' && s[i + 1] == '!' && s[i + 2] == '(') {
                size_t cl = find_matching_closer(s, len, i + 3, '(', ')');
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                emit_py_str_lit(&pb, s + i + 3, cl - (i + 3), '\'');
                PUSH_PART(pb.data, false, true, strndup(s + i + 3, cl - (i + 3)), cl - (i + 3));
                i = (cl < len) ? cl + 1 : len;
                continue;
            }

            /* @(py_expr) */
            if (i + 1 < len && s[i] == '@' && s[i + 1] == '(') {
                size_t cl = find_matching_closer(s, len, i + 2, '(', ')');
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                mpsh_buf_puts(&pb, "__sh_at(");
                /* Note: support generator expressions `@(i**2 for i in range(5))` and bare tuples `@("a", 7)`!
                 * Wrapping in `(...)` inside `__sh_at((...))` makes bare tuples `@("a", 7)` a tuple AND
                 * generator expressions `@(i**2 for i in range(5))` valid Python inside a 1-arg call! */
                mpsh_buf_push(&pb, '(');
                transpile_py_segment(s + i + 2, cl - (i + 2), &pb, '\'');
                mpsh_buf_puts(&pb, "))");
                PUSH_PART(pb.data, false, false, NULL, 0);
                i = (cl < len) ? cl + 1 : len;
                continue;
            }

            /* @$(sub_cmd) */
            if (i + 2 < len && s[i] == '@' && s[i + 1] == '$' && s[i + 2] == '(') {
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                mpsh_buf_puts(&pb, "__sh_at(__sh_inj(");
                i = transpile_subproc_body(s, len, i + 3, ')', &pb, NULL);
                mpsh_buf_puts(&pb, "))");
                PUSH_PART(pb.data, false, false, NULL, 0);
                continue;
            }

            /* $(sub_cmd) */
            if (i + 1 < len && s[i] == '$' && s[i + 1] == '(') {
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                char *dec = NULL;
                mpsh_buf_puts(&pb, "__sh_cap(");
                i = transpile_subproc_body(s, len, i + 2, ')', &pb, &dec);
                if (dec) {
                    mpsh_buf_puts(&pb, ", ");
                    emit_py_str_lit(&pb, dec, strlen(dec), '\'');
                    free(dec);
                }
                mpsh_buf_push(&pb, ')');
                PUSH_PART(pb.data, false, false, NULL, 0);
                continue;
            }

            /* ${py_expr} */
            if (i + 1 < len && s[i] == '$' && s[i + 1] == '{') {
                size_t cl = find_matching_closer(s, len, i + 2, '{', '}');
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                mpsh_buf_puts(&pb, "__sh_at(__xonsh__.env.get((");
                transpile_py_segment(s + i + 2, cl - (i + 2), &pb, '\'');
                mpsh_buf_puts(&pb, "), ''))");
                PUSH_PART(pb.data, false, false, NULL, 0);
                i = (cl < len) ? cl + 1 : len;
                continue;
            }

            /* $VAR */
            if (i + 1 < len && s[i] == '$' && is_ident_start(s[i + 1])) {
                size_t vs = i + 1, ve = vs;
                while (ve < len && is_ident_cont(s[ve])) {
                    ve++;
                }
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                mpsh_buf_puts(&pb, "__sh_at(__xonsh__.env.get(");
                emit_py_str_lit(&pb, s + vs, ve - vs, '\'');
                mpsh_buf_puts(&pb, ", ''))");
                PUSH_PART(pb.data, false, false, NULL, 0);
                i = ve;
                continue;
            }

            /* Raw string literal r'...' or r"..." */
            if ((s[i] == 'r' || s[i] == 'R') && i + 1 < len && (s[i + 1] == '\'' || s[i + 1] == '"')) {
                char q = s[i + 1];
                size_t qs = i + 2;
                size_t qe = skip_quoted_literal(s, len, i + 1);
                size_t content_len = (qe > qs && s[qe - 1] == q) ? (qe - 1 - qs) : (qe - qs);
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                emit_py_str_lit(&pb, s + qs, content_len, '\'');
                PUSH_PART(pb.data, false, true, strndup(s + qs, content_len), content_len);
                i = qe;
                continue;
            }

            /* Quoted string '...' or "..." (expands $ENV inside quotes per Xonsh subprocess rules!) */
            if (s[i] == '\'' || s[i] == '"') {
                char q = s[i];
                bool triple = (i + 2 < len && s[i + 1] == q && s[i + 2] == q);
                size_t p = triple ? (i + 3) : (i + 1);
                mpsh_buf_t lit;
                mpsh_buf_init(&lit);
                bool closed = false;
                while (p < len) {
                    if (triple && p + 2 < len && s[p] == q && s[p + 1] == q && s[p + 2] == q) {
                        p += 3;
                        closed = true;
                        break;
                    }
                    if (!triple && s[p] == q) {
                        p++;
                        closed = true;
                        break;
                    }
                    if (s[p] == '\\' && p + 1 < len &&
                        (s[p + 1] == q || s[p + 1] == '\\' || (q == '"' && s[p + 1] == '$'))) {
                        p++;
                        mpsh_buf_push(&lit, s[p++]);
                        continue;
                    }
                    if (s[p] == '$' && p + 1 < len && is_ident_start(s[p + 1])) {
                        if (lit.len > 0) {
                            mpsh_buf_t pb;
                            mpsh_buf_init(&pb);
                            emit_py_str_lit(&pb, lit.data, lit.len, '\'');
                            PUSH_PART(pb.data, false, true, strndup(lit.data, lit.len), lit.len);
                            mpsh_buf_clear(&lit);
                        }
                        size_t vs = p + 1, ve = vs;
                        while (ve < len && is_ident_cont(s[ve])) ve++;
                        mpsh_buf_t pb;
                        mpsh_buf_init(&pb);
                        mpsh_buf_puts(&pb, "__sh_envstr(");
                        emit_py_str_lit(&pb, s + vs, ve - vs, '\'');
                        mpsh_buf_puts(&pb, ", ");
                        emit_py_str_lit(&pb, s + p, ve - p, '\'');
                        mpsh_buf_push(&pb, ')');
                        PUSH_PART(pb.data, false, false, NULL, 0);
                        p = ve;
                        continue;
                    }
                    if (s[p] == '$' && p + 2 < len && s[p + 1] == '{' && is_ident_start(s[p + 2])) {
                        size_t vs = p + 2, ve = vs;
                        while (ve < len && is_ident_cont(s[ve])) ve++;
                        if (ve < len && s[ve] == '}') {
                            if (lit.len > 0) {
                                mpsh_buf_t pb;
                                mpsh_buf_init(&pb);
                                emit_py_str_lit(&pb, lit.data, lit.len, '\'');
                                PUSH_PART(pb.data, false, true, strndup(lit.data, lit.len), lit.len);
                                mpsh_buf_clear(&lit);
                            }
                            mpsh_buf_t pb;
                            mpsh_buf_init(&pb);
                            mpsh_buf_puts(&pb, "__sh_envstr(");
                            emit_py_str_lit(&pb, s + vs, ve - vs, '\'');
                            mpsh_buf_puts(&pb, ", ");
                            emit_py_str_lit(&pb, s + p, (ve + 1) - p, '\'');
                            mpsh_buf_push(&pb, ')');
                            PUSH_PART(pb.data, false, false, NULL, 0);
                            p = ve + 1;
                            continue;
                        }
                    }
                    mpsh_buf_push(&lit, s[p++]);
                }
                if (!closed) {
                    /* Unterminated quote -> emit invalid Python quote so MicroPython raises SyntaxError! */
                    PUSH_PART(strdup("\"\"\"unterminated"), false, false, NULL, 0);
                } else if (lit.len > 0 || n_parts == 0) {
                    mpsh_buf_t pb;
                    mpsh_buf_init(&pb);
                    emit_py_str_lit(&pb, lit.data ? lit.data : "", lit.len, '\'');
                    PUSH_PART(pb.data, false, true, strndup(lit.data ? lit.data : "", lit.len), lit.len);
                }
                mpsh_buf_free(&lit);
                i = p;
                continue;
            }

            /* Bracketed text `[...]` inside word (e.g. `echo [a@([1,2])]`) — keep balanced `[`...`]` within same word! */
            if (s[i] == '[' && close_ch != ']') {
                /* Consume `[` as plain char so inner `@(...)` still gets parsed as part! */
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                emit_py_str_lit(&pb, "[", 1, '\'');
                PUSH_PART(pb.data, true, false, strdup("["), 1);
                i++;
                continue;
            }

            /* Plain unquoted text chunk (if we reached here on a bare '$' or '@', treat it as literal) */
            mpsh_buf_t lit;
            mpsh_buf_init(&lit);
            if (s[i] == '$' || s[i] == '@') {
                mpsh_buf_push(&lit, s[i++]);
            }
            while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n' &&
                   s[i] != ';' && s[i] != '|' && s[i] != '&' && s[i] != '<' && s[i] != '>' &&
                   s[i] != '\'' && s[i] != '"' && s[i] != '$' && s[i] != '@') {
                if (close_ch != '\0' && s[i] == close_ch) {
                    break;
                }
                if (s[i] == '!') {
                    hit_inline_bang = true;
                    break;
                }
                if (s[i] == '\\' && i + 1 < len) {
                    i++;
                }
                mpsh_buf_push(&lit, s[i++]);
            }
            if (lit.len > 0) {
                mpsh_buf_t pb;
                mpsh_buf_init(&pb);
                emit_py_str_lit(&pb, lit.data, lit.len, '\'');
                PUSH_PART(pb.data, true, false, strndup(lit.data, lit.len), lit.len);
            }
            mpsh_buf_free(&lit);
            if (hit_inline_bang) {
                break;
            }
        }
        #undef PUSH_PART

        if (n_parts > 0) {
            if (!first_item) mpsh_buf_puts(out_list_py, ", ");
            first_item = false;
            stage_at_start = false;

            /* Merge if all parts are pure unquoted literals */
            bool all_unq = true;
            for (size_t p = 0; p < n_parts; p++) {
                if (!parts[p].is_pure_unquoted_lit) {
                    all_unq = false;
                    break;
                }
            }
            if (all_unq) {
                mpsh_buf_t merged;
                mpsh_buf_init(&merged);
                for (size_t p = 0; p < n_parts; p++) {
                    mpsh_buf_append(&merged, parts[p].raw_lit, parts[p].raw_lit_len);
                }
                mpsh_buf_puts(out_list_py, "(True, ");
                emit_py_str_lit(out_list_py, merged.data ? merged.data : "", merged.len, '\'');
                mpsh_buf_push(out_list_py, ')');
                mpsh_buf_free(&merged);
            } else if (n_parts == 1) {
                mpsh_buf_puts(out_list_py, parts[0].code);
            } else {
                mpsh_buf_push(out_list_py, '[');
                for (size_t p = 0; p < n_parts; p++) {
                    if (p > 0) mpsh_buf_puts(out_list_py, ", ");
                    mpsh_buf_puts(out_list_py, parts[p].code);
                }
                mpsh_buf_push(out_list_py, ']');
            }

            for (size_t p = 0; p < n_parts; p++) {
                free(parts[p].code);
                free(parts[p].raw_lit);
            }
            free(parts);
        }

        if (hit_inline_bang && i < len && s[i] == '!') {
            /* Next loop iteration will see ! at !stage_at_start and emit raw bang rest! */
            stage_at_start = false;
        }
    }

    mpsh_buf_push(out_list_py, ']');
    return i;
}

/* Transpile an f-string starting at `prefix_start` where quote is at `q_pos` */
static size_t transpile_fstring_literal(const char *s, size_t len, size_t prefix_start, size_t q_pos,
                                        bool wrap_path, mpsh_buf_t *out) {
    char q = s[q_pos];
    bool triple = (q_pos + 2 < len && s[q_pos + 1] == q && s[q_pos + 2] == q);
    bool is_raw = false;
    for (size_t k = prefix_start; k < q_pos; k++) {
        if (s[k] == 'r' || s[k] == 'R') {
            is_raw = true;
        }
    }
    char inner_quote = (q == '"') ? '\'' : '"';

    if (wrap_path) {
        mpsh_buf_puts(out, "__sh_path(");
    }
    mpsh_buf_push(out, 'f');
    if (is_raw) {
        mpsh_buf_push(out, 'r');
    }
    if (triple) {
        mpsh_buf_append(out, s + q_pos, 3);
    } else {
        mpsh_buf_push(out, q);
    }

    size_t i = triple ? (q_pos + 3) : (q_pos + 1);
    while (i < len) {
        if (triple && i + 2 < len && s[i] == q && s[i + 1] == q && s[i + 2] == q) {
            mpsh_buf_append(out, s + i, 3);
            i += 3;
            break;
        }
        if (!triple && s[i] == q) {
            mpsh_buf_push(out, q);
            i++;
            break;
        }
        if (!is_raw && s[i] == '\\' && i + 1 < len) {
            mpsh_buf_append(out, s + i, 2);
            i += 2;
            continue;
        }
        if (s[i] == '{') {
            if (i + 1 < len && s[i + 1] == '{') {
                mpsh_buf_puts(out, "{{");
                i += 2;
                continue;
            }
            /* Find matching '}' for interpolation field */
            size_t cl = find_matching_closer(s, len, i + 1, '{', '}');
            /* Split off `:format_spec` or `!r`/`!s`/`!a` at top level of `{...}` */
            size_t expr_end = cl;
            int depth = 0;
            bool has_debug_eq = false;
            size_t eq_pos = 0;
            for (size_t k = i + 1; k < cl; k++) {
                if (s[k] == '\'' || s[k] == '"') {
                    k = skip_quoted_literal(s, cl, k) - 1;
                    continue;
                }
                if (s[k] == '(' || s[k] == '[' || s[k] == '{') depth++;
                else if (s[k] == ')' || s[k] == ']' || s[k] == '}') depth--;
                else if (depth == 0) {
                    if (s[k] == '!' && k + 1 < cl && (s[k + 1] == 'r' || s[k + 1] == 's' || s[k + 1] == 'a')) {
                        expr_end = k;
                        break;
                    }
                    if (s[k] == ':') {
                        expr_end = k;
                        break;
                    }
                    if (s[k] == '=' && (k + 1 >= cl || (s[k + 1] != '=' && (k == i + 1 || !strchr("!<>:", s[k - 1]))))) {
                        /* Check if rest up to expr_end is whitespace -> Python 3.8 f"{expr=}" debug! */
                        size_t ws = k + 1;
                        while (ws < cl && (s[ws] == ' ' || s[ws] == '\t')) ws++;
                        if (ws == cl || s[ws] == ':' || s[ws] == '!') {
                            has_debug_eq = true;
                            eq_pos = k;
                            expr_end = ws;
                            break;
                        }
                    }
                }
            }
            if (has_debug_eq) {
                /* Emit raw `expr_src=` outside `{...}` and `{transpiled!r}` so `$HOME=` works in MicroPython! */
                mpsh_buf_append(out, s + i + 1, (eq_pos + 1) - (i + 1));
                mpsh_buf_push(out, '{');
                transpile_py_segment(s + i + 1, eq_pos - (i + 1), out, inner_quote);
                if (expr_end == cl) {
                    mpsh_buf_puts(out, "!r");
                } else {
                    mpsh_buf_append(out, s + expr_end, cl - expr_end);
                }
                mpsh_buf_push(out, '}');
            } else {
                mpsh_buf_push(out, '{');
                transpile_py_segment(s + i + 1, expr_end - (i + 1), out, inner_quote);
                if (expr_end < cl) {
                    /*Format spec can itself have nested `{...}`*/
                    mpsh_buf_append(out, s + expr_end, cl - expr_end);
                }
                mpsh_buf_push(out, '}');
            }
            i = (cl < len) ? (cl + 1) : len;
            continue;
        }
        mpsh_buf_push(out, s[i++]);
    }

    if (wrap_path) {
        mpsh_buf_push(out, ')');
    }
    return i;
}

/* Transpile a Python expression or statement segment [s, s+len) */
static void transpile_py_segment(const char *s, size_t len, mpsh_buf_t *out, char pref_quote) {
    /* Check for trailing `?` or `??` help introspection on single expressions (`range?`, `$HOME?`) */
    size_t trim_end = len;
    while (trim_end > 0 && (s[trim_end - 1] == ' ' || s[trim_end - 1] == '\t' ||
                            s[trim_end - 1] == '\r' || s[trim_end - 1] == '\n')) {
        trim_end--;
    }
    if (trim_end >= 2 && s[trim_end - 1] == '?') {
        size_t qpos = trim_end - 1;
        if (qpos > 0 && s[qpos - 1] == '?') {
            qpos--;
        }
        /* Verify no '?' inside quotes/comments: check if [0..qpos) is a simple target */
        bool simple_q = (qpos > 0);
        for (size_t k = 0; k < qpos; k++) {
            if (s[k] == '\n' || s[k] == '\'' || s[k] == '"' || s[k] == '#' || s[k] == '`') {
                simple_q = false;
                break;
            }
        }
        if (simple_q) {
            size_t ls = 0;
            while (ls < qpos && (s[ls] == ' ' || s[ls] == '\t')) ls++;
            mpsh_buf_append(out, s, ls);
            mpsh_buf_puts(out, "__sh_help(");
            if (s[ls] == '$' && ls + 1 < qpos && is_ident_start(s[ls + 1])) {
                mpsh_buf_puts(out, "__xonsh__.env.get(");
                emit_py_str_lit(out, s + ls + 1, qpos - (ls + 1), pref_quote);
                mpsh_buf_push(out, ')');
            } else {
                /* Strip any intermediate `?.` in chains like `range?.index?` */
                mpsh_buf_t cleaned;
                mpsh_buf_init(&cleaned);
                for (size_t k = ls; k < qpos; k++) {
                    if (s[k] != '?') mpsh_buf_push(&cleaned, s[k]);
                }
                transpile_py_segment(cleaned.data ? cleaned.data : "", cleaned.len, out, pref_quote);
                mpsh_buf_free(&cleaned);
            }
            mpsh_buf_puts(out, ", ");
            emit_py_str_lit(out, s + ls, qpos - ls, pref_quote);
            mpsh_buf_push(out, ')');
            mpsh_buf_append(out, s + trim_end, len - trim_end);
            return;
        }
    }

    size_t i = 0;
    while (i < len) {
        /* 1. Python comments */
        if (s[i] == '#') {
            while (i < len && s[i] != '\n') {
                mpsh_buf_push(out, s[i++]);
            }
            continue;
        }

        /* 2. String, f-string, p-string, and backtick glob prefixes (`f"..."`, `p'...'`, `pf"..."`, `g`...``, `` `...` ``) */
        if (s[i] == '`') {
            i = transpile_backtick_glob(s, len, i, i, out, pref_quote, false);
            continue;
        }
        if (is_ident_start(s[i]) && (i == 0 || !is_ident_cont(s[i - 1]))) {
            size_t ps = i;
            while (ps < len && ps - i <= 3 && is_ident_cont(s[ps])) {
                ps++;
            }
            if (ps < len && ps - i <= 3 && s[ps] == '`') {
                bool valid_bt = true;
                for (size_t k = i; k < ps; k++) {
                    if (!strchr("rRgGmMpPfF", s[k])) valid_bt = false;
                }
                if (valid_bt) {
                    i = transpile_backtick_glob(s, len, i, ps, out, pref_quote, false);
                    continue;
                }
            }
            if (ps < len && ps - i <= 2 && (s[ps] == '\'' || s[ps] == '"')) {
                bool has_f = false, has_p = false, has_r = false, has_b = false, valid_sp = true;
                for (size_t k = i; k < ps; k++) {
                    char c = (char)tolower((unsigned char)s[k]);
                    if (c == 'f') has_f = true;
                    else if (c == 'p') has_p = true;
                    else if (c == 'r') has_r = true;
                    else if (c == 'b') has_b = true;
                    else valid_sp = false;
                }
                if (valid_sp) {
                    if (has_f) {
                        i = transpile_fstring_literal(s, len, i, ps, has_p, out);
                        continue;
                    }
                    if (has_p && !has_b) {
                        size_t qe = skip_quoted_literal(s, len, ps);
                        mpsh_buf_puts(out, "__sh_path(");
                        if (has_r) mpsh_buf_push(out, 'r');
                        mpsh_buf_append(out, s + ps, qe - ps);
                        mpsh_buf_push(out, ')');
                        i = qe;
                        continue;
                    }
                    /* Normal r'...' or b'...' string */
                    size_t qe = skip_quoted_literal(s, len, ps);
                    mpsh_buf_append(out, s + i, qe - i);
                    i = qe;
                    continue;
                }
            }
        }

        /* Plain '...' or "..." literal */
        if (s[i] == '\'' || s[i] == '"') {
            size_t qe = skip_quoted_literal(s, len, i);
            mpsh_buf_append(out, s + i, qe - i);
            i = qe;
            continue;
        }

        /* 3. Xonsh Subprocess & Session Operators in Python Expressions */

        /* @@.attr decorator (`@@.contextmanager` -> `@__xonsh__.contextmanager`) */
        if (i + 2 < len && s[i] == '@' && s[i + 1] == '@' && s[i + 2] == '.') {
            mpsh_buf_puts(out, "@__xonsh__.");
            i += 3;
            continue;
        }

        /* @.attr (`@.env`, `@.imp`, `@.lastcmd`) */
        if (i + 1 < len && s[i] == '@' && s[i + 1] == '.') {
            mpsh_buf_puts(out, "__xonsh__.");
            i += 2;
            continue;
        }

        /* @$(cmd) -> `__sh_inj([...])` */
        if (i + 2 < len && s[i] == '@' && s[i + 1] == '$' && s[i + 2] == '(') {
            mpsh_buf_puts(out, "__sh_inj(");
            i = transpile_subproc_body(s, len, i + 3, ')', out, NULL);
            mpsh_buf_push(out, ')');
            continue;
        }

        /* @!(expr) -> `'expr'` */
        if (i + 2 < len && s[i] == '@' && s[i + 1] == '!' && s[i + 2] == '(') {
            size_t cl = find_matching_closer(s, len, i + 3, '(', ')');
            emit_py_str_lit(out, s + i + 3, cl - (i + 3), pref_quote);
            i = (cl < len) ? cl + 1 : len;
            continue;
        }

        /* @func`pattern` custom backtick search */
        if (i + 1 < len && s[i] == '@' && is_ident_start(s[i + 1])) {
            size_t fn_e = i + 1;
            while (fn_e < len && is_ident_cont(s[fn_e])) fn_e++;
            if (fn_e < len && s[fn_e] == '`') {
                i = transpile_backtick_glob(s, len, i, fn_e, out, pref_quote, false);
                continue;
            }
        }

        /* Standalone `@` session object (when not matrix-multiply `a @ b` and not `@decorator`) */
        if (s[i] == '@') {
            bool prev_is_expr = false;
            if (i > 0) {
                size_t p = i;
                while (p > 0 && (s[p - 1] == ' ' || s[p - 1] == '\t')) p--;
                if (p > 0 && (is_ident_cont(s[p - 1]) || s[p - 1] == ')' || s[p - 1] == ']')) {
                    prev_is_expr = true;
                }
            }
            bool next_is_ident = (i + 1 < len && is_ident_start(s[i + 1]));
            if (!prev_is_expr && !next_is_ident && (i + 1 >= len || s[i + 1] != '(')) {
                mpsh_buf_puts(out, "__xonsh__");
                i++;
                continue;
            }
        }

        /* $(cmd) -> `__sh_cap([...])` */
        if (i + 1 < len && s[i] == '$' && s[i + 1] == '(') {
            char *dec = NULL;
            mpsh_buf_puts(out, "__sh_cap(");
            i = transpile_subproc_body(s, len, i + 2, ')', out, &dec);
            if (dec) {
                mpsh_buf_puts(out, ", ");
                emit_py_str_lit(out, dec, strlen(dec), pref_quote);
                free(dec);
            }
            mpsh_buf_push(out, ')');
            continue;
        }

        /* $[cmd] -> `__sh_uncap([...])` */
        if (i + 1 < len && s[i] == '$' && s[i + 1] == '[') {
            mpsh_buf_puts(out, "__sh_uncap(");
            i = transpile_subproc_body(s, len, i + 2, ']', out, NULL);
            mpsh_buf_push(out, ')');
            continue;
        }

        /* !(cmd) -> `__sh_bang([...])` */
        if (i + 1 < len && s[i] == '!' && s[i + 1] == '(') {
            mpsh_buf_puts(out, "__sh_bang(");
            i = transpile_subproc_body(s, len, i + 2, ')', out, NULL);
            mpsh_buf_push(out, ')');
            continue;
        }

        /* ![cmd] -> `__sh_hcap([...])` */
        if (i + 1 < len && s[i] == '!' && s[i + 1] == '[') {
            mpsh_buf_puts(out, "__sh_hcap(");
            i = transpile_subproc_body(s, len, i + 2, ']', out, NULL);
            mpsh_buf_push(out, ')');
            continue;
        }

        /* ${...} (ellipsis shorthand for @.env) or ${expr} */
        if (i + 1 < len && s[i] == '$' && s[i + 1] == '{') {
            size_t cl = find_matching_closer(s, len, i + 2, '{', '}');
            size_t es = i + 2, ee = cl;
            while (es < ee && (s[es] == ' ' || s[es] == '\t')) es++;
            while (ee > es && (s[ee - 1] == ' ' || s[ee - 1] == '\t')) ee--;
            if (ee - es == 3 && memcmp(s + es, "...", 3) == 0) {
                mpsh_buf_puts(out, "__xonsh__.env");
            } else {
                mpsh_buf_puts(out, "__xonsh__.env[");
                transpile_py_segment(s + es, ee - es, out, pref_quote);
                mpsh_buf_push(out, ']');
            }
            i = (cl < len) ? cl + 1 : len;
            continue;
        }

        /* $NAME (including walrus `$NAME := expr` -> `__sh_setenv('NAME', expr)`) */
        if (i + 1 < len && s[i] == '$' && is_ident_start(s[i + 1])) {
            size_t ns = i + 1, ne = ns;
            while (ne < len && is_ident_cont(s[ne])) ne++;
            size_t ws = ne;
            while (ws < len && (s[ws] == ' ' || s[ws] == '\t')) ws++;
            if (ws + 1 < len && s[ws] == ':' && s[ws + 1] == '=') {
                /* Scan RHS up to unmatched closing paren/bracket/comma/newline */
                size_t rhs_s = ws + 2;
                size_t rhs_e = rhs_s;
                int d_p = 0, d_b = 0, d_c = 0;
                while (rhs_e < len) {
                    if (s[rhs_e] == '\'' || s[rhs_e] == '"') {
                        rhs_e = skip_quoted_literal(s, len, rhs_e);
                        continue;
                    }
                    if (s[rhs_e] == '(') d_p++;
                    else if (s[rhs_e] == '[') d_b++;
                    else if (s[rhs_e] == '{') d_c++;
                    else if (s[rhs_e] == ')') {
                        if (d_p == 0) break;
                        d_p--;
                    } else if (s[rhs_e] == ']') {
                        if (d_b == 0) break;
                        d_b--;
                    } else if (s[rhs_e] == '}') {
                        if (d_c == 0) break;
                        d_c--;
                    } else if (d_p == 0 && d_b == 0 && d_c == 0 &&
                               (s[rhs_e] == ',' || s[rhs_e] == '\n' || s[rhs_e] == ';')) {
                        break;
                    }
                    rhs_e++;
                }
                mpsh_buf_puts(out, "__sh_setenv(");
                emit_py_str_lit(out, s + ns, ne - ns, pref_quote);
                mpsh_buf_puts(out, ", ");
                transpile_py_segment(s + rhs_s, rhs_e - rhs_s, out, pref_quote);
                mpsh_buf_push(out, ')');
                i = rhs_e;
                continue;
            }
            mpsh_buf_puts(out, "__xonsh__.env[");
            emit_py_str_lit(out, s + ns, ne - ns, pref_quote);
            mpsh_buf_push(out, ']');
            i = ne;
            continue;
        }

        /* Logical `&&` and `||` in Python expressions (e.g. `![ls] && ![grep foo]`) */
        if (i + 1 < len && s[i] == '&' && s[i + 1] == '&') {
            mpsh_buf_puts(out, " and ");
            i += 2;
            continue;
        }
        if (i + 1 < len && s[i] == '|' && s[i + 1] == '|') {
            mpsh_buf_puts(out, " or ");
            i += 2;
            continue;
        }

        mpsh_buf_push(out, s[i++]);
    }
}

/* ==========================================================================
 * Multi-Line Logical Statement Grouping & Entrypoint
 * ========================================================================== */

/* Find the end of the current logical line starting at s[pos] (grouping multi-line triple quotes,
 * unclosed brackets/parens/braces, and trailing `\` line continuations) */
static size_t next_logical_line_end(const char *s, size_t len, size_t pos) {
    int d_p = 0, d_b = 0, d_c = 0;
    size_t i = pos;
    while (i < len) {
        if (s[i] == '\'' || s[i] == '"') {
            i = skip_quoted_literal(s, len, i);
            continue;
        }
        if (s[i] == '`') {
            i++;
            while (i < len && s[i] != '`') {
                if (s[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            if (i < len) i++;
            continue;
        }
        if (s[i] == '#') {
            while (i < len && s[i] != '\n') i++;
            continue;
        }
        if (s[i] == '(') d_p++;
        else if (s[i] == ')' && d_p > 0) d_p--;
        else if (s[i] == '[') d_b++;
        else if (s[i] == ']' && d_b > 0) d_b--;
        else if (s[i] == '{') d_c++;
        else if (s[i] == '}' && d_c > 0) d_c--;
        else if (s[i] == '\\' && i + 1 < len && s[i + 1] == '\n') {
            i += 2;
            continue;
        } else if (s[i] == '\n' && d_p == 0 && d_b == 0 && d_c == 0) {
            return i + 1;
        }
        i++;
    }
    return len;
}

mpsh_line_kind_t mpsh_classify_and_transpile(const char *src, mpsh_buf_t *out_py, bool is_single_repl) {
    mpsh_buf_clear(out_py);
    size_t len = strlen(src);

    /* Skip leading blank/comment-only check */
    size_t ws = 0;
    while (ws < len && (src[ws] == ' ' || src[ws] == '\t' || src[ws] == '\r' || src[ws] == '\n')) {
        ws++;
    }
    if (ws >= len) {
        return MPSH_LINE_EMPTY;
    }

    /* Check single-line top-level Pure Shell Fast-Path! */
    size_t first_end = next_logical_line_end(src, len, 0);
    bool is_single_line = (first_end == len) && (memchr(src, '\n', (len > 0 && src[len - 1] == '\n') ? len - 1 : len) == NULL);
    bool has_leading_indent = (src[0] == ' ' || src[0] == '\t');

    if (is_single_repl && is_single_line && !has_leading_indent) {
        if (src[ws] == '#') {
            return MPSH_LINE_EMPTY;
        }
        if (!line_has_hybrid_tokens(src + ws, len - ws) &&
            is_shell_statement_line(src + ws, len - ws, NULL, false)) {
            return MPSH_LINE_PURE_SHELL;
        }
    }

    /* Multi-line or Hybrid/Python mode: transpile logical lines while tracking block locals */
    local_vars_t locals = {0};
    size_t pos = 0;
    bool any_non_comment = false;

    while (pos < len) {
        size_t lend = next_logical_line_end(src, len, pos);
        size_t ls = pos;
        while (ls < lend && (src[ls] == ' ' || src[ls] == '\t')) {
            ls++;
        }
        bool is_indented = (ls > pos);
        size_t body_len = lend - ls;

        /* Blank or comment-only line */
        size_t trim = body_len;
        while (trim > 0 && (src[ls + trim - 1] == ' ' || src[ls + trim - 1] == '\t' ||
                            src[ls + trim - 1] == '\r' || src[ls + trim - 1] == '\n')) {
            trim--;
        }
        if (trim == 0 || src[ls] == '#') {
            mpsh_buf_append(out_py, src + pos, lend - pos);
            pos = lend;
            continue;
        }

        any_non_comment = true;
        size_t line_indent = measure_line_indent(src + pos, lend - pos);
        locals_pop_scopes_for_indent(&locals, line_indent);
        /* Preserve exact leading indentation */
        mpsh_buf_append(out_py, src + pos, ls - pos);

        if (is_shell_statement_line(src + ls, trim, &locals, is_indented)) {
            mpsh_buf_puts(out_py, "__sh_exec(");
            transpile_subproc_body(src + ls, trim, 0, '\0', out_py, NULL);
            mpsh_buf_push(out_py, ')');
            /* Preserve trailing newline if present */
            if (lend > pos && src[lend - 1] == '\n') {
                mpsh_buf_push(out_py, '\n');
            }
        } else {
            harvest_locals_from_py_line(&locals, src + ls, trim, line_indent);
            transpile_py_segment(src + ls, body_len, out_py, '\'');
        }
        pos = lend;
    }

    locals_free(&locals);
    if (!any_non_comment) {
        return MPSH_LINE_EMPTY;
    }
    return MPSH_LINE_PYTHON;
}

/* Interactive REPL multi-line continuation detector */
bool mpsh_needs_more_input(const char *src) {
    if (!src || src[0] == '\0') {
        return false;
    }
    size_t len = strlen(src);

    /* Check unclosed quotes, backticks, brackets, or trailing backslash */
    int d_p = 0, d_b = 0, d_c = 0;
    size_t i = 0;
    while (i < len) {
        if (src[i] == '\'' || src[i] == '"') {
            char q = src[i];
            bool triple = (i + 2 < len && src[i + 1] == q && src[i + 2] == q);
            size_t nxt = skip_quoted_literal(src, len, i);
            if (triple) {
                if (nxt < i + 6 || !(src[nxt - 1] == q && src[nxt - 2] == q && src[nxt - 3] == q)) {
                    return true;
                }
            } else {
                if (nxt == len && (nxt == i + 1 || src[nxt - 1] != q || (nxt >= i + 2 && src[nxt - 2] == '\\'))) {
                    /* Unterminated single-line quote with trailing backslash continues */
                    if (src[len - 1] == '\\') {
                        return true;
                    }
                }
            }
            i = nxt;
            continue;
        }
        if (src[i] == '`') {
            i++;
            while (i < len && src[i] != '`') {
                if (src[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            if (i >= len) {
                return true;
            }
            i++;
            continue;
        }
        if (src[i] == '#') {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (src[i] == '(') d_p++;
        else if (src[i] == ')') d_p--;
        else if (src[i] == '[') d_b++;
        else if (src[i] == ']') d_b--;
        else if (src[i] == '{') d_c++;
        else if (src[i] == '}') d_c--;
        i++;
    }

    if (d_p > 0 || d_b > 0 || d_c > 0) {
        return true;
    }
    if (len > 0 && src[len - 1] == '\\') {
        return true;
    }

    /* Check compound block header (`if`, `for`, `while`, `def`, `class`, `try`, `with`, `async`, `match`, `@deco`) */
    size_t s0 = 0;
    while (s0 < len && (src[s0] == ' ' || src[s0] == '\t')) s0++;
    static const char *const compound[] = {
        "if", "while", "for", "try", "with", "def", "class", "async", "match", NULL
    };
    bool is_compound = false;
    if (src[s0] == '@' && s0 + 1 < len && (is_ident_start(src[s0 + 1]) || src[s0 + 1] == '@')) {
        is_compound = true;
    } else {
        for (size_t k = 0; compound[k]; k++) {
            size_t kl = strlen(compound[k]);
            if (s0 + kl <= len && memcmp(src + s0, compound[k], kl) == 0 &&
                (s0 + kl == len || !is_ident_cont(src[s0 + kl]))) {
                is_compound = true;
                break;
            }
        }
    }
    if (is_compound) {
        /* If single-line compound with inline body? Wait: `if True: pass` on 1 line vs `if True:` ending in `:`! */
        const char *nl = strchr(src, '\n');
        if (!nl) {
            /* Single line so far: continue if it ends with `:` (ignoring trailing spaces/comments) or starts with `@` */
            size_t te = len;
            while (te > s0 && (src[te - 1] == ' ' || src[te - 1] == '\t')) te--;
            if (src[s0] == '@' || (te > s0 && src[te - 1] == ':')) {
                return true;
            }
            return false;
        }
        /* Multi-line compound: continue until the user submits an empty line (trailing `\n`) */
        if (src[len - 1] != '\n') {
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * Multi-Line Block Auto-Indent & Auto-Dedent Analyzers
 * ========================================================================== */

typedef struct {
    char opener;
    size_t line_indent;
} bracket_frame_t;

/* Scan src tracking open quotes and open brackets; returns stack depth and sets *in_str */
static size_t scan_open_brackets(const char *src, size_t len,
                                 bracket_frame_t *stack, size_t max_stack,
                                 bool *out_in_str) {
    *out_in_str = false;
    size_t sp = 0;
    size_t line_start = 0;
    size_t i = 0;

    while (i < len) {
        if (src[i] == '\n') {
            line_start = i + 1;
            i++;
            continue;
        }
        if (src[i] == '\'' || src[i] == '"') {
            char q = src[i];
            bool triple = (i + 2 < len && src[i + 1] == q && src[i + 2] == q);
            size_t nxt = skip_quoted_literal(src, len, i);
            if (triple) {
                if (nxt < i + 6 || !(src[nxt - 1] == q && src[nxt - 2] == q && src[nxt - 3] == q)) {
                    *out_in_str = true;
                    return sp;
                }
            } else {
                if (nxt == len && (nxt == i + 1 || src[nxt - 1] != q || (nxt >= i + 2 && src[nxt - 2] == '\\'))) {
                    if (len > 0 && src[len - 1] == '\\') {
                        *out_in_str = true;
                        return sp;
                    }
                }
            }
            /* Update line_start across any newlines inside triple-quoted string */
            for (size_t k = i; k < nxt; k++) {
                if (src[k] == '\n') line_start = k + 1;
            }
            i = nxt;
            continue;
        }
        if (src[i] == '`') {
            i++;
            while (i < len && src[i] != '`') {
                if (src[i] == '\\' && i + 1 < len) i++;
                i++;
            }
            if (i >= len) {
                *out_in_str = true;
                return sp;
            }
            i++;
            continue;
        }
        if (src[i] == '#') {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (src[i] == '(' || src[i] == '[' || src[i] == '{') {
            if (sp < max_stack) {
                stack[sp].opener = src[i];
                stack[sp].line_indent = measure_line_indent(src + line_start, len - line_start);
            }
            sp++;
        } else if (src[i] == ')' || src[i] == ']' || src[i] == '}') {
            if (sp > 0) sp--;
        }
        i++;
    }
    return sp;
}

/* Strip trailing whitespace and `#` comment (outside quotes) from a single physical line */
static size_t strip_line_code_len(const char *line, size_t len) {
    size_t code_end = len;
    size_t i = 0;
    while (i < len) {
        if (line[i] == '\'' || line[i] == '"') {
            i = skip_quoted_literal(line, len, i);
            continue;
        }
        if (line[i] == '#') {
            code_end = i;
            break;
        }
        i++;
    }
    while (code_end > 0 && (line[code_end - 1] == ' ' || line[code_end - 1] == '\t' || line[code_end - 1] == '\r')) {
        code_end--;
    }
    return code_end;
}

size_t mpsh_compute_next_indent(const char *src, bool *out_in_multiline_str) {
    if (out_in_multiline_str) {
        *out_in_multiline_str = false;
    }
    if (!src || !src[0]) {
        return 0;
    }
    size_t len = strlen(src);
    bracket_frame_t stack[64];
    bool in_str = false;
    size_t depth = scan_open_brackets(src, len, stack, 64, &in_str);
    if (in_str) {
        if (out_in_multiline_str) {
            *out_in_multiline_str = true;
        }
        return 0;
    }

    /* Locate last physical line of src */
    const char *last_nl = strrchr(src, '\n');
    const char *last_line = last_nl ? (last_nl + 1) : src;
    size_t last_len = strlen(last_line);
    size_t base_indent = measure_line_indent(last_line, last_len);
    size_t code_len = strip_line_code_len(last_line, last_len);

    /* Inside unclosed `(`, `[`, or `{`: indent one level inside the innermost opener */
    if (depth > 0) {
        size_t top_idx = (depth <= 64) ? (depth - 1) : 63;
        size_t target = stack[top_idx].line_indent + 4;
        return (base_indent > target) ? base_indent : target;
    }

    size_t ws = 0;
    while (ws < code_len && (last_line[ws] == ' ' || last_line[ws] == '\t')) {
        ws++;
    }
    if (ws >= code_len) {
        return base_indent;
    }

    /* Block header ending in `:` -> increase indent by 4 spaces */
    if (last_line[code_len - 1] == ':') {
        return base_indent + 4;
    }

    /* Block-exiting statement (`return`, `break`, `continue`, `raise`, `pass`) -> decrease indent by 4 */
    const char *stmt = last_line + ws;
    size_t slen = code_len - ws;
    static const char *const dedent_kws[] = { "return", "break", "continue", "raise", "pass", NULL };
    for (size_t k = 0; dedent_kws[k]; k++) {
        size_t kl = strlen(dedent_kws[k]);
        if (slen >= kl && memcmp(stmt, dedent_kws[k], kl) == 0 &&
            (slen == kl || !is_ident_cont(stmt[kl]))) {
            return (base_indent >= 4) ? (base_indent - 4) : 0;
        }
    }

    return base_indent;
}

typedef enum {
    CLAUSE_NONE = 0,
    CLAUSE_ELSE,
    CLAUSE_ELIF,
    CLAUSE_EXCEPT_FINALLY,
    CLAUSE_CASE,
} clause_kind_t;

static bool line_matches_clause_opener(const char *stmt, size_t slen, clause_kind_t kind) {
    if (slen == 0 || stmt[slen - 1] != ':') {
        return false;
    }
    if (slen > 6 && memcmp(stmt, "async ", 6) == 0) {
        stmt += 6;
        slen -= 6;
        while (slen > 0 && *stmt == ' ') { stmt++; slen--; }
    }
    static const char *const else_openers[] = { "if", "elif", "for", "while", "try", "except", NULL };
    static const char *const elif_openers[] = { "if", "elif", NULL };
    static const char *const exc_openers[]  = { "try", "except", NULL };
    static const char *const case_openers[] = { "case", NULL };

    const char *const *list = NULL;
    switch (kind) {
        case CLAUSE_ELSE:           list = else_openers; break;
        case CLAUSE_ELIF:           list = elif_openers; break;
        case CLAUSE_EXCEPT_FINALLY: list = exc_openers;  break;
        case CLAUSE_CASE:           list = case_openers; break;
        default: return false;
    }
    for (size_t i = 0; list[i]; i++) {
        size_t kl = strlen(list[i]);
        if (slen >= kl && memcmp(stmt, list[i], kl) == 0 &&
            (slen == kl || !is_ident_cont(stmt[kl]))) {
            return true;
        }
    }
    return false;
}

bool mpsh_compute_auto_dedent(const char *block_so_far, const char *cur_line, size_t cur_len, size_t *out_new_indent) {
    if (!block_so_far || !block_so_far[0] || !cur_line || cur_len == 0) {
        return false;
    }
    size_t cur_indent = 0;
    while (cur_indent < cur_len && cur_line[cur_indent] == ' ') {
        cur_indent++;
    }
    if (cur_indent == 0) {
        return false;
    }
    const char *rest = cur_line + cur_indent;
    size_t rlen = cur_len - cur_indent;

    /* 1. Single closing bracket `)`, `]`, `}` on an auto-indented line */
    if (rlen == 1 && (rest[0] == ')' || rest[0] == ']' || rest[0] == '}')) {
        bracket_frame_t stack[64];
        bool in_str = false;
        size_t depth = scan_open_brackets(block_so_far, strlen(block_so_far), stack, 64, &in_str);
        if (!in_str && depth > 0) {
            bracket_frame_t top = stack[(depth <= 64) ? (depth - 1) : 63];
            bool match = (top.opener == '(' && rest[0] == ')') ||
                         (top.opener == '[' && rest[0] == ']') ||
                         (top.opener == '{' && rest[0] == '}');
            if (match && cur_indent > top.line_indent) {
                *out_new_indent = top.line_indent;
                return true;
            }
        }
        return false;
    }

    /* 2. Clause header ending with `:` (`else:`, `elif ...:`, `except ...:`, `finally:`, `case ...:`) */
    if (cur_indent < 4 || rlen < 5 || rest[rlen - 1] != ':') {
        return false;
    }
    clause_kind_t kind = CLAUSE_NONE;
    if (rlen == 5 && memcmp(rest, "else:", 5) == 0) {
        kind = CLAUSE_ELSE;
    } else if (rlen > 5 && memcmp(rest, "elif ", 5) == 0) {
        kind = CLAUSE_ELIF;
    } else if ((rlen == 8 && memcmp(rest, "finally:", 8) == 0) ||
               (rlen >= 7 && memcmp(rest, "except", 6) == 0 &&
                (rest[6] == ':' || rest[6] == ' ' || rest[6] == '*'))) {
        kind = CLAUSE_EXCEPT_FINALLY;
    } else if (rlen > 5 && memcmp(rest, "case ", 5) == 0) {
        kind = CLAUSE_CASE;
    }
    if (kind == CLAUSE_NONE) {
        return false;
    }

    /* Walk physical lines of block_so_far from bottom to top respecting enclosing indent */
    size_t blen = strlen(block_so_far);
    size_t pos = blen;
    size_t min_indent_seen = cur_indent;

    while (pos > 0) {
        size_t line_end = pos;
        if (block_so_far[line_end - 1] == '\n') {
            line_end--;
        }
        size_t line_start = line_end;
        while (line_start > 0 && block_so_far[line_start - 1] != '\n') {
            line_start--;
        }
        pos = line_start;

        const char *ln = block_so_far + line_start;
        size_t llen = line_end - line_start;
        size_t clen = strip_line_code_len(ln, llen);
        size_t ws = 0;
        while (ws < clen && (ln[ws] == ' ' || ln[ws] == '\t')) ws++;
        if (ws >= clen) {
            continue; /* Skip blank/comment lines */
        }
        size_t ind = measure_line_indent(ln, clen);
        if (ind > min_indent_seen) {
            continue; /* Inside an already-exited deeper block */
        }
        min_indent_seen = ind;

        if (ind == cur_indent && line_matches_clause_opener(ln + ws, clen - ws, kind)) {
            /* User already manually aligned with an open header at cur_indent */
            return false;
        }
        if (ind == cur_indent - 4 && line_matches_clause_opener(ln + ws, clen - ws, kind)) {
            *out_new_indent = cur_indent - 4;
            return true;
        }
        if (ind < cur_indent - 4) {
            break;
        }
    }
    return false;
}
