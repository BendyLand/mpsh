#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef _WIN32
#include <poll.h>
#include <regex.h>
#include <sys/wait.h>
#endif

#include "mpsh.h"

#ifndef _WIN32
extern char **environ;
#endif

/* ==========================================================================
 * Growable byte/string buffer helpers
 * ========================================================================== */

void mpsh_buf_init(mpsh_buf_t *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void mpsh_buf_free(mpsh_buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void mpsh_buf_clear(mpsh_buf_t *b) {
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

void mpsh_buf_reserve(mpsh_buf_t *b, size_t extra) {
    size_t need = b->len + extra + 1;
    if (need <= b->cap) {
        return;
    }
    size_t ncap = b->cap ? b->cap * 2 : 64;
    while (ncap < need) {
        ncap *= 2;
    }
    char *p = realloc(b->data, ncap);
    if (!p) {
        fprintf(stderr, "mpsh: out of memory\n");
        abort();
    }
    b->data = p;
    b->cap = ncap;
}

void mpsh_buf_push(mpsh_buf_t *b, char c) {
    mpsh_buf_reserve(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void mpsh_buf_append(mpsh_buf_t *b, const char *s, size_t n) {
    if (n == 0) {
        mpsh_buf_reserve(b, 0);
        if (b->data) {
            b->data[b->len] = '\0';
        }
        return;
    }
    mpsh_buf_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void mpsh_buf_puts(mpsh_buf_t *b, const char *s) {
    if (s) {
        mpsh_buf_append(b, s, strlen(s));
    }
}

void mpsh_buf_printf(mpsh_buf_t *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        mpsh_buf_reserve(b, (size_t)n);
        vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}

/* ==========================================================================
 * Helper: convert any MicroPython object to C string into mpsh_buf_t
 * ========================================================================== */

static bool is_path_var_name(const char *key, size_t len) {
    if (len >= 4 && memcmp(key + len - 4, "PATH", 4) == 0) {
        return true;
    }
    if (len >= 4 && memcmp(key + len - 4, "DIRS", 4) == 0) {
        return true;
    }
    return false;
}

static void mp_obj_to_str_buf(mp_obj_t obj, mpsh_buf_t *out, bool is_path_key) {
    if (mp_obj_is_str(obj)) {
        size_t slen = 0;
        const char *s = mp_obj_str_get_data(obj, &slen);
        mpsh_buf_append(out, s, slen);
        return;
    }
    if (mp_obj_is_type(obj, &mp_type_bytes)) {
        size_t blen = 0;
        const char *s = mp_obj_str_get_data(obj, &blen);
        mpsh_buf_append(out, s, blen);
        return;
    }
    if (is_path_key && (mp_obj_is_type(obj, &mp_type_list) || mp_obj_is_type(obj, &mp_type_tuple))) {
        size_t len = 0;
        mp_obj_t *items = NULL;
        mp_obj_get_array(obj, &len, &items);
        for (size_t i = 0; i < len; i++) {
            if (i > 0) {
                mpsh_buf_push(out, MPSH_PATH_SEP);
            }
            mp_obj_to_str_buf(items[i], out, false);
        }
        return;
    }
    vstr_t vstr;
    mp_print_t print;
    vstr_init_print(&vstr, 32, &print);
    mp_obj_print_helper(&print, obj, PRINT_STR);
    mpsh_buf_append(out, vstr.buf, vstr.len);
    vstr_clear(&vstr);
}

static mp_obj_t split_colon_to_list(const char *val) {
    mp_obj_t list = mp_obj_new_list(0, NULL);
    if (!val || !*val) {
        return list;
    }
    const char *p = val;
    while (1) {
        const char *sep = strchr(p, MPSH_PATH_SEP);
        if (!sep) {
            if (*p) {
                mp_obj_list_append(list, mp_obj_new_str_from_cstr(p));
            }
            break;
        }
        mp_obj_list_append(list, mp_obj_new_str(p, (size_t)(sep - p)));
        p = sep + 1;
    }
    return list;
}

/* ==========================================================================
 * @.env.DELETE_VAR Sentinel
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
} mpsh_delete_var_obj_t;

static void delete_var_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    (void)self_in;
    (void)kind;
    mp_print_str(print, "<DELETE_VAR>");
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_delete_var_type,
    MP_QSTR_DELETE_VAR,
    MP_TYPE_FLAG_NONE,
    print, delete_var_print
);

static const mpsh_delete_var_obj_t mpsh_delete_var_singleton = {
    .base = { &mpsh_delete_var_type }
};

mp_obj_t mpsh_get_delete_var_sentinel(void) {
    return MP_OBJ_FROM_PTR(&mpsh_delete_var_singleton);
}

static inline bool is_delete_var(mp_obj_t o) {
    return o == MP_OBJ_FROM_PTR(&mpsh_delete_var_singleton);
}

/* ==========================================================================
 * PosixPath (p'/foo', pf'/foo/{x}')
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
    mp_obj_t path_str;
} mpsh_path_obj_t;

static mp_obj_t mpsh_path_from_str(mp_obj_t s_obj) {
    if (mp_obj_is_type(s_obj, &mpsh_posix_path_type)) {
        return s_obj;
    }
    size_t len = 0;
    const char *s = mp_obj_str_get_data(s_obj, &len);
    /* Trim trailing slashes except root '/' */
    while (len > 1 && s[len - 1] == '/') {
        len--;
    }
    mpsh_path_obj_t *o = mp_obj_malloc(mpsh_path_obj_t, &mpsh_posix_path_type);
    o->path_str = mp_obj_new_str(s, len);
    return MP_OBJ_FROM_PTR(o);
}

static mp_obj_t path_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args) {
    (void)type;
    mp_arg_check_num(n_args, n_kw, 0, 1, false);
    if (n_args == 0) {
        return mpsh_path_from_str(mp_obj_new_str_from_cstr("."));
    }
    return mpsh_path_from_str(args[0]);
}

static void path_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (kind == PRINT_STR) {
        mp_obj_print_helper(print, self->path_str, PRINT_STR);
    } else {
        mp_print_str(print, "PosixPath(");
        mp_obj_print_helper(print, self->path_str, PRINT_REPR);
        mp_print_str(print, ")");
    }
}

static mp_obj_t path_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    switch (op) {
        case MP_UNARY_OP_BOOL:
            return mp_const_true;
        case MP_UNARY_OP_HASH:
            return mp_unary_op(MP_UNARY_OP_HASH, self->path_str);
        default:
            return MP_OBJ_NULL;
    }
}

static mp_obj_t path_binary_op(mp_binary_op_t op, mp_obj_t lhs_in, mp_obj_t rhs_in) {
    mpsh_path_obj_t *lhs = MP_OBJ_TO_PTR(lhs_in);
    if (op == MP_BINARY_OP_EQUAL) {
        if (mp_obj_is_type(rhs_in, &mpsh_posix_path_type)) {
            mpsh_path_obj_t *rhs = MP_OBJ_TO_PTR(rhs_in);
            return mp_obj_new_bool(mp_obj_equal(lhs->path_str, rhs->path_str));
        }
        return mp_const_false;
    }
    if (op == MP_BINARY_OP_TRUE_DIVIDE) {
        const char *l = mp_obj_str_get_str(lhs->path_str);
        const char *r = NULL;
        if (mp_obj_is_type(rhs_in, &mpsh_posix_path_type)) {
            r = mp_obj_str_get_str(((mpsh_path_obj_t *)MP_OBJ_TO_PTR(rhs_in))->path_str);
        } else if (mp_obj_is_str(rhs_in)) {
            r = mp_obj_str_get_str(rhs_in);
        } else {
            return MP_OBJ_NULL;
        }
        if (r[0] == '/') {
            return mpsh_path_from_str(mp_obj_new_str_from_cstr(r));
        }
        mpsh_buf_t b;
        mpsh_buf_init(&b);
        if (strcmp(l, ".") == 0) {
            mpsh_buf_puts(&b, r);
        } else if (strcmp(l, "/") == 0) {
            mpsh_buf_printf(&b, "/%s", r);
        } else {
            mpsh_buf_printf(&b, "%s/%s", l, r);
        }
        mp_obj_t res = mpsh_path_from_str(mp_obj_new_str(b.data ? b.data : "", b.len));
        mpsh_buf_free(&b);
        return res;
    }
    return MP_OBJ_NULL;
}

static mp_obj_t path_exists(mp_obj_t self_in) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    struct stat st;
    return mp_obj_new_bool(stat(mp_obj_str_get_str(self->path_str), &st) == 0);
}
static MP_DEFINE_CONST_FUN_OBJ_1(path_exists_obj, path_exists);

static mp_obj_t path_is_file(mp_obj_t self_in) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    struct stat st;
    return mp_obj_new_bool(stat(mp_obj_str_get_str(self->path_str), &st) == 0 && S_ISREG(st.st_mode));
}
static MP_DEFINE_CONST_FUN_OBJ_1(path_is_file_obj, path_is_file);

static mp_obj_t path_is_dir(mp_obj_t self_in) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    struct stat st;
    return mp_obj_new_bool(stat(mp_obj_str_get_str(self->path_str), &st) == 0 && S_ISDIR(st.st_mode));
}
static MP_DEFINE_CONST_FUN_OBJ_1(path_is_dir_obj, path_is_dir);

static mp_obj_t path_expanduser(mp_obj_t self_in) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_buf_t b;
    mpsh_buf_init(&b);
    mpsh_expand_tilde(mp_obj_str_get_str(self->path_str), &b);
    mp_obj_t res = mpsh_path_from_str(mp_obj_new_str(b.data ? b.data : "", b.len));
    mpsh_buf_free(&b);
    return res;
}
static MP_DEFINE_CONST_FUN_OBJ_1(path_expanduser_obj, path_expanduser);

static mp_obj_t path_resolve(mp_obj_t self_in) {
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    char *rp = realpath(mp_obj_str_get_str(self->path_str), NULL);
    if (!rp) {
        return self_in;
    }
    mp_obj_t res = mpsh_path_from_str(mp_obj_new_str_from_cstr(rp));
    free(rp);
    return res;
}
static MP_DEFINE_CONST_FUN_OBJ_1(path_resolve_obj, path_resolve);

static const mp_rom_map_elem_t path_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_exists), MP_ROM_PTR(&path_exists_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_file), MP_ROM_PTR(&path_is_file_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_dir), MP_ROM_PTR(&path_is_dir_obj) },
    { MP_ROM_QSTR(MP_QSTR_expanduser), MP_ROM_PTR(&path_expanduser_obj) },
    { MP_ROM_QSTR(MP_QSTR_resolve), MP_ROM_PTR(&path_resolve_obj) },
};
static MP_DEFINE_CONST_DICT(path_locals_dict, path_locals_table);

static void path_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    mpsh_path_obj_t *self = MP_OBJ_TO_PTR(self_in);
    const char *p = mp_obj_str_get_str(self->path_str);
    const char *slash = strrchr(p, '/');
    const char *base = slash ? (slash + 1) : p;
    if (strcmp(p, "/") == 0) {
        base = "";
    }
    if (attr == MP_QSTR_name) {
        dest[0] = mp_obj_new_str_from_cstr(base);
        return;
    }
    if (attr == MP_QSTR_stem) {
        const char *dot = strrchr(base, '.');
        if (dot && dot != base) {
            dest[0] = mp_obj_new_str(base, (size_t)(dot - base));
        } else {
            dest[0] = mp_obj_new_str_from_cstr(base);
        }
        return;
    }
    if (attr == MP_QSTR_suffix) {
        const char *dot = strrchr(base, '.');
        if (dot && dot != base) {
            dest[0] = mp_obj_new_str_from_cstr(dot);
        } else {
            dest[0] = MP_OBJ_NEW_QSTR(MP_QSTR_);
        }
        return;
    }
    if (attr == MP_QSTR_parent) {
        if (!slash) {
            dest[0] = mpsh_path_from_str(mp_obj_new_str_from_cstr("."));
        } else if (slash == p) {
            dest[0] = mpsh_path_from_str(mp_obj_new_str_from_cstr("/"));
        } else {
            dest[0] = mpsh_path_from_str(mp_obj_new_str(p, (size_t)(slash - p)));
        }
        return;
    }
    /* Delegate to locals_dict methods */
    dest[1] = MP_OBJ_SENTINEL;
}

MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_posix_path_type,
    MP_QSTR_PosixPath,
    MP_TYPE_FLAG_NONE,
    make_new, path_make_new,
    print, path_print,
    unary_op, path_unary_op,
    binary_op, path_binary_op,
    attr, path_attr,
    locals_dict, &path_locals_dict
);

/* ==========================================================================
 * XonshList (returned by g`...`, r`...`, `...`, m`...`)
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
    mp_obj_t list;
} mpsh_xonsh_list_obj_t;

static mp_obj_t mpsh_xonsh_list_wrap(mp_obj_t list_obj) {
    mpsh_xonsh_list_obj_t *o = mp_obj_malloc(mpsh_xonsh_list_obj_t, &mpsh_xonsh_list_type);
    o->list = list_obj;
    return MP_OBJ_FROM_PTR(o);
}

static void xlist_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_obj_print_helper(print, self->list, kind);
}

static mp_obj_t xlist_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    switch (op) {
        case MP_UNARY_OP_BOOL:
            return mp_obj_new_bool(len > 0);
        case MP_UNARY_OP_LEN:
            return MP_OBJ_NEW_SMALL_INT((mp_int_t)len);
        default:
            return MP_OBJ_NULL;
    }
}

static mp_obj_t xlist_binary_op(mp_binary_op_t op, mp_obj_t lhs_in, mp_obj_t rhs_in) {
    mpsh_xonsh_list_obj_t *lhs = MP_OBJ_TO_PTR(lhs_in);
    mp_obj_t rhs_list = rhs_in;
    if (mp_obj_is_type(rhs_in, &mpsh_xonsh_list_type)) {
        rhs_list = ((mpsh_xonsh_list_obj_t *)MP_OBJ_TO_PTR(rhs_in))->list;
    }
    if (op == MP_BINARY_OP_EQUAL) {
        if (mp_obj_is_type(rhs_list, &mp_type_list)) {
            return mp_obj_new_bool(mp_obj_equal(lhs->list, rhs_list));
        }
        return mp_const_false;
    }
    if (op == MP_BINARY_OP_CONTAINS) {
        return mp_binary_op(MP_BINARY_OP_CONTAINS, lhs->list, rhs_in);
    }
    if (op == MP_BINARY_OP_ADD && mp_obj_is_type(rhs_list, &mp_type_list)) {
        mp_obj_t sum = mp_binary_op(MP_BINARY_OP_ADD, lhs->list, rhs_list);
        return mpsh_xonsh_list_wrap(sum);
    }
    return MP_OBJ_NULL;
}

static mp_obj_t xlist_subscr(mp_obj_t self_in, mp_obj_t index, mp_obj_t value) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_obj_t res = mp_obj_subscr(self->list, index, value);
    if (value == MP_OBJ_SENTINEL && mp_obj_is_type(res, &mp_type_list)) {
        return mpsh_xonsh_list_wrap(res);
    }
    return res;
}

static mp_obj_t xlist_getiter(mp_obj_t self_in, mp_obj_iter_buf_t *iter_buf) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_getiter(self->list, iter_buf);
}

static mp_obj_t xlist_sorted(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    mp_obj_t copy = mp_obj_new_list(len, items);
    /* Call list.sort on copy with any keyword args */
    mp_obj_t sort_m[2 + 4];
    mp_load_method(copy, MP_QSTR_sort, sort_m);
    size_t n_kw = 0;
    if (kw_args) {
        for (size_t i = 0; i < kw_args->alloc && n_kw < 2; i++) {
            if (mp_map_slot_is_filled(kw_args, i)) {
                sort_m[2 + n_kw * 2] = kw_args->table[i].key;
                sort_m[2 + n_kw * 2 + 1] = kw_args->table[i].value;
                n_kw++;
            }
        }
    }
    (void)n_args;
    mp_call_method_n_kw(0, n_kw, sort_m);
    return mpsh_xonsh_list_wrap(copy);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(xlist_sorted_obj, 1, xlist_sorted);

static mp_obj_t xlist_unique(mp_obj_t self_in) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    mp_obj_t out = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < len; i++) {
        size_t olen = 0;
        mp_obj_t *oitems = NULL;
        mp_obj_list_get(out, &olen, &oitems);
        bool seen = false;
        for (size_t j = 0; j < olen; j++) {
            if (mp_obj_equal(items[i], oitems[j])) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            mp_obj_list_append(out, items[i]);
        }
    }
    return mpsh_xonsh_list_wrap(out);
}
static MP_DEFINE_CONST_FUN_OBJ_1(xlist_unique_obj, xlist_unique);

static mp_obj_t xlist_filter(mp_obj_t self_in, mp_obj_t fn) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    mp_obj_t out = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < len; i++) {
        if (mp_obj_is_true(mp_call_function_1(fn, items[i]))) {
            mp_obj_list_append(out, items[i]);
        }
    }
    return mpsh_xonsh_list_wrap(out);
}
static MP_DEFINE_CONST_FUN_OBJ_2(xlist_filter_obj, xlist_filter);

static mp_obj_t xlist_select(mp_obj_t self_in, mp_obj_t idx_in) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    mp_obj_t out = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < len; i++) {
        mp_obj_t v = mp_obj_subscr(items[i], idx_in, MP_OBJ_SENTINEL);
        if (v != mp_const_none) {
            mp_obj_list_append(out, v);
        }
    }
    return mpsh_xonsh_list_wrap(out);
}
static MP_DEFINE_CONST_FUN_OBJ_2(xlist_select_obj, xlist_select);

static mp_obj_t xlist_paths(mp_obj_t self_in) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    mp_obj_t out = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < len; i++) {
        mp_obj_list_append(out, mpsh_path_from_str(items[i]));
    }
    return mpsh_xonsh_list_wrap(out);
}
static MP_DEFINE_CONST_FUN_OBJ_1(xlist_paths_obj, xlist_paths);

static const char *item_to_cpath(mp_obj_t item) {
    if (mp_obj_is_type(item, &mpsh_posix_path_type)) {
        return mp_obj_str_get_str(((mpsh_path_obj_t *)MP_OBJ_TO_PTR(item))->path_str);
    }
    if (mp_obj_is_str(item)) {
        return mp_obj_str_get_str(item);
    }
    mp_raise_TypeError(MP_ERROR_TEXT("XonshList path method requires string or PosixPath items"));
}

static mp_obj_t xlist_stat_filter(mp_obj_t self_in, int mode) {
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    size_t len = 0;
    mp_obj_t *items = NULL;
    mp_obj_list_get(self->list, &len, &items);
    mp_obj_t out = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < len; i++) {
        const char *p = item_to_cpath(items[i]);
        const char *slash = strrchr(p, '/');
        const char *base = slash ? slash + 1 : p;
        bool keep = false;
        if (mode == 0) { /* exists */
            struct stat st;
            keep = (stat(p, &st) == 0);
        } else if (mode == 1) { /* files */
            struct stat st;
            keep = (stat(p, &st) == 0 && S_ISREG(st.st_mode));
        } else if (mode == 2) { /* dirs */
            struct stat st;
            keep = (stat(p, &st) == 0 && S_ISDIR(st.st_mode));
        } else if (mode == 3) { /* visible */
            keep = (base[0] != '.');
        } else if (mode == 4) { /* hidden */
            keep = (base[0] == '.' && strcmp(base, ".") != 0 && strcmp(base, "..") != 0);
        }
        if (keep) {
            mp_obj_list_append(out, items[i]);
        }
    }
    return mpsh_xonsh_list_wrap(out);
}

static mp_obj_t xlist_exists(mp_obj_t self_in) { return xlist_stat_filter(self_in, 0); }
static mp_obj_t xlist_files(mp_obj_t self_in)  { return xlist_stat_filter(self_in, 1); }
static mp_obj_t xlist_dirs(mp_obj_t self_in)   { return xlist_stat_filter(self_in, 2); }
static mp_obj_t xlist_visible(mp_obj_t self_in){ return xlist_stat_filter(self_in, 3); }
static mp_obj_t xlist_hidden(mp_obj_t self_in) { return xlist_stat_filter(self_in, 4); }

static MP_DEFINE_CONST_FUN_OBJ_1(xlist_exists_obj, xlist_exists);
static MP_DEFINE_CONST_FUN_OBJ_1(xlist_files_obj, xlist_files);
static MP_DEFINE_CONST_FUN_OBJ_1(xlist_dirs_obj, xlist_dirs);
static MP_DEFINE_CONST_FUN_OBJ_1(xlist_visible_obj, xlist_visible);
static MP_DEFINE_CONST_FUN_OBJ_1(xlist_hidden_obj, xlist_hidden);

static const mp_rom_map_elem_t xlist_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_sorted), MP_ROM_PTR(&xlist_sorted_obj) },
    { MP_ROM_QSTR(MP_QSTR_unique), MP_ROM_PTR(&xlist_unique_obj) },
    { MP_ROM_QSTR(MP_QSTR_filter), MP_ROM_PTR(&xlist_filter_obj) },
    { MP_ROM_QSTR(MP_QSTR_select), MP_ROM_PTR(&xlist_select_obj) },
    { MP_ROM_QSTR(MP_QSTR_paths), MP_ROM_PTR(&xlist_paths_obj) },
    { MP_ROM_QSTR(MP_QSTR_files), MP_ROM_PTR(&xlist_files_obj) },
    { MP_ROM_QSTR(MP_QSTR_dirs), MP_ROM_PTR(&xlist_dirs_obj) },
    { MP_ROM_QSTR(MP_QSTR_exists), MP_ROM_PTR(&xlist_exists_obj) },
    { MP_ROM_QSTR(MP_QSTR_visible), MP_ROM_PTR(&xlist_visible_obj) },
    { MP_ROM_QSTR(MP_QSTR_hidden), MP_ROM_PTR(&xlist_hidden_obj) },
};
static MP_DEFINE_CONST_DICT(xlist_locals_dict, xlist_locals_table);

static void xlist_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    /* First check XonshList methods, else forward list methods (append, extend, pop, etc.) */
    mp_map_elem_t *elem = mp_map_lookup((mp_map_t *)&xlist_locals_dict.map, MP_OBJ_NEW_QSTR(attr), MP_MAP_LOOKUP);
    if (elem) {
        mp_convert_member_lookup(self_in, &mpsh_xonsh_list_type, elem->value, dest);
        return;
    }
    mpsh_xonsh_list_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_load_method_maybe(self->list, attr, dest);
}

MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_xonsh_list_type,
    MP_QSTR_XonshList,
    MP_TYPE_FLAG_ITER_IS_GETITER | MP_TYPE_FLAG_EQ_CHECKS_OTHER_TYPE,
    print, xlist_print,
    unary_op, xlist_unary_op,
    binary_op, xlist_binary_op,
    subscr, xlist_subscr,
    iter, xlist_getiter,
    attr, xlist_attr,
    locals_dict, &xlist_locals_dict
);

/* ==========================================================================
 * @.env (Env + EnvSwap context manager)
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
    mp_obj_t dict;
} mpsh_env_obj_t;

typedef struct {
    mp_obj_base_t base;
    mp_obj_t env_obj;
    mp_obj_t updates_dict;
    mp_obj_t saved_dict;
} mpsh_env_swap_obj_t;

static const mp_obj_type_t mpsh_env_type;
static const mp_obj_type_t mpsh_env_swap_type;

static void env_maybe_sync_os(mpsh_env_obj_t *env, mp_obj_t key_obj, mp_obj_t val_obj, bool is_del) {
    /* Sync OS environ when $UPDATE_OS_ENVIRON is True, or always for PATH/PWD/HOME */
    size_t klen = 0;
    const char *kstr = mp_obj_str_get_data(key_obj, &klen);
    bool always_sync = (strcmp(kstr, "PWD") == 0 || strcmp(kstr, "OLDPWD") == 0 ||
                        strcmp(kstr, "HOME") == 0 || strcmp(kstr, "PATH") == 0);
    bool sync_enabled = always_sync;
    if (!sync_enabled) {
        mp_map_t *map = mp_obj_dict_get_map(env->dict);
        mp_map_elem_t *el = mp_map_lookup(map, MP_OBJ_NEW_QSTR(MP_QSTR_UPDATE_OS_ENVIRON), MP_MAP_LOOKUP);
        if (el && mp_obj_is_true(el->value)) {
            sync_enabled = true;
        }
    }
    if (!sync_enabled) {
        return;
    }
    if (is_del || is_delete_var(val_obj)) {
        mpsh_unsetenv(kstr);
    } else {
        mpsh_buf_t b;
        mpsh_buf_init(&b);
        mp_obj_to_str_buf(val_obj, &b, is_path_var_name(kstr, klen));
        mpsh_setenv(kstr, b.data ? b.data : "");
        mpsh_buf_free(&b);
    }
}

static void env_set_item_internal(mpsh_env_obj_t *env, mp_obj_t key, mp_obj_t val) {
    size_t klen = 0;
    const char *kstr = mp_obj_str_get_data(key, &klen);
    if (is_delete_var(val)) {
        mp_map_t *map = mp_obj_dict_get_map(env->dict);
        mp_map_lookup(map, key, MP_MAP_LOOKUP_REMOVE_IF_FOUND);
        env_maybe_sync_os(env, key, val, true);
        return;
    }
    /* Convert string assignment on *PATH / *DIRS into list automatically like Xonsh EnvPath */
    if (is_path_var_name(kstr, klen) && mp_obj_is_str(val)) {
        val = split_colon_to_list(mp_obj_str_get_str(val));
    }
    mp_obj_dict_store(env->dict, key, val);
    env_maybe_sync_os(env, key, val, false);
}

static mp_obj_t env_swap_enter(mp_obj_t self_in) {
    mpsh_env_swap_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(self->env_obj);
    mp_map_t *umap = mp_obj_dict_get_map(self->updates_dict);
    mp_map_t *emap = mp_obj_dict_get_map(env->dict);
    for (size_t i = 0; i < umap->alloc; i++) {
        if (mp_map_slot_is_filled(umap, i)) {
            mp_obj_t k = umap->table[i].key;
            mp_obj_t v = umap->table[i].value;
            mp_map_elem_t *old = mp_map_lookup(emap, k, MP_MAP_LOOKUP);
            if (old) {
                mp_obj_dict_store(self->saved_dict, k, old->value);
            } else {
                mp_obj_dict_store(self->saved_dict, k, mpsh_get_delete_var_sentinel());
            }
            env_set_item_internal(env, k, v);
        }
    }
    return self->env_obj;
}
static MP_DEFINE_CONST_FUN_OBJ_1(env_swap_enter_obj, env_swap_enter);

static mp_obj_t env_swap_exit(size_t n_args, const mp_obj_t *args) {
    (void)n_args;
    mpsh_env_swap_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(self->env_obj);
    mp_map_t *smap = mp_obj_dict_get_map(self->saved_dict);
    for (size_t i = 0; i < smap->alloc; i++) {
        if (mp_map_slot_is_filled(smap, i)) {
            env_set_item_internal(env, smap->table[i].key, smap->table[i].value);
        }
    }
    return mp_const_false;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(env_swap_exit_obj, 4, 4, env_swap_exit);

static const mp_rom_map_elem_t env_swap_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___enter__), MP_ROM_PTR(&env_swap_enter_obj) },
    { MP_ROM_QSTR(MP_QSTR___exit__), MP_ROM_PTR(&env_swap_exit_obj) },
};
static MP_DEFINE_CONST_DICT(env_swap_locals_dict, env_swap_locals_table);

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_env_swap_type,
    MP_QSTR_EnvSwap,
    MP_TYPE_FLAG_NONE,
    locals_dict, &env_swap_locals_dict
);

static mp_obj_t env_swap_method(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    mpsh_env_swap_obj_t *sw = mp_obj_malloc(mpsh_env_swap_obj_t, &mpsh_env_swap_type);
    sw->env_obj = pos_args[0];
    sw->updates_dict = mp_obj_new_dict(0);
    sw->saved_dict = mp_obj_new_dict(0);
    if (n_args > 1 && mp_obj_is_dict_or_ordereddict(pos_args[1])) {
        mp_map_t *m = mp_obj_dict_get_map(pos_args[1]);
        for (size_t i = 0; i < m->alloc; i++) {
            if (mp_map_slot_is_filled(m, i)) {
                mp_obj_dict_store(sw->updates_dict, m->table[i].key, m->table[i].value);
            }
        }
    }
    if (kw_args) {
        for (size_t i = 0; i < kw_args->alloc; i++) {
            if (mp_map_slot_is_filled(kw_args, i)) {
                mp_obj_t k = kw_args->table[i].key;
                if (mp_obj_is_qstr(k)) {
                    k = mp_obj_new_str_from_cstr(qstr_str(MP_OBJ_QSTR_VALUE(k)));
                }
                mp_obj_dict_store(sw->updates_dict, k, kw_args->table[i].value);
            }
        }
    }
    return MP_OBJ_FROM_PTR(sw);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(env_swap_method_obj, 1, env_swap_method);

static mp_obj_t env_detype_method(mp_obj_t self_in) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_obj_t out = mp_obj_new_dict(0);
    mp_map_t *map = mp_obj_dict_get_map(self->dict);
    mpsh_buf_t b;
    mpsh_buf_init(&b);
    for (size_t i = 0; i < map->alloc; i++) {
        if (mp_map_slot_is_filled(map, i)) {
            mp_obj_t k = map->table[i].key;
            mp_obj_t v = map->table[i].value;
            if (is_delete_var(v)) {
                continue;
            }
            size_t klen = 0;
            const char *kstr = mp_obj_str_get_data(k, &klen);
            mpsh_buf_clear(&b);
            mp_obj_to_str_buf(v, &b, is_path_var_name(kstr, klen));
            mp_obj_dict_store(out, k, mp_obj_new_str(b.data ? b.data : "", b.len));
        }
    }
    mpsh_buf_free(&b);
    return out;
}
static MP_DEFINE_CONST_FUN_OBJ_1(env_detype_method_obj, env_detype_method);

static mp_obj_t env_get_method(size_t n_args, const mp_obj_t *args) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mp_map_t *map = mp_obj_dict_get_map(self->dict);
    mp_map_elem_t *el = mp_map_lookup(map, args[1], MP_MAP_LOOKUP);
    if (!el || is_delete_var(el->value)) {
        return (n_args > 2) ? args[2] : mp_const_none;
    }
    return el->value;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(env_get_method_obj, 2, 3, env_get_method);

static mp_obj_t env_pop_method(size_t n_args, const mp_obj_t *args) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mp_map_t *map = mp_obj_dict_get_map(self->dict);
    mp_map_elem_t *el = mp_map_lookup(map, args[1], MP_MAP_LOOKUP_REMOVE_IF_FOUND);
    if (!el || is_delete_var(el->value)) {
        if (n_args > 2) {
            return args[2];
        }
        nlr_raise(mp_obj_new_exception_arg1(&mp_type_KeyError, args[1]));
    }
    env_maybe_sync_os(self, args[1], mp_const_none, true);
    return el->value;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(env_pop_method_obj, 2, 3, env_pop_method);

static mp_obj_t env_update_method(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
    if (n_args > 1 && mp_obj_is_dict_or_ordereddict(pos_args[1])) {
        mp_map_t *m = mp_obj_dict_get_map(pos_args[1]);
        for (size_t i = 0; i < m->alloc; i++) {
            if (mp_map_slot_is_filled(m, i)) {
                env_set_item_internal(self, m->table[i].key, m->table[i].value);
            }
        }
    }
    if (kw_args) {
        for (size_t i = 0; i < kw_args->alloc; i++) {
            if (mp_map_slot_is_filled(kw_args, i)) {
                mp_obj_t k = kw_args->table[i].key;
                if (mp_obj_is_qstr(k)) {
                    k = mp_obj_new_str_from_cstr(qstr_str(MP_OBJ_QSTR_VALUE(k)));
                }
                env_set_item_internal(self, k, kw_args->table[i].value);
            }
        }
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(env_update_method_obj, 1, env_update_method);

static void env_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_print_str(print, "Env(");
    mp_obj_print_helper(print, self->dict, kind);
    mp_print_str(print, ")");
}

static mp_obj_t env_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (op == MP_UNARY_OP_LEN) {
        return mp_unary_op(MP_UNARY_OP_LEN, self->dict);
    }
    if (op == MP_UNARY_OP_BOOL) {
        return mp_const_true;
    }
    return MP_OBJ_NULL;
}

static mp_obj_t env_binary_op(mp_binary_op_t op, mp_obj_t lhs_in, mp_obj_t rhs_in) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(lhs_in);
    if (op == MP_BINARY_OP_CONTAINS) {
        mp_map_t *map = mp_obj_dict_get_map(self->dict);
        mp_map_elem_t *el = mp_map_lookup(map, rhs_in, MP_MAP_LOOKUP);
        return mp_obj_new_bool(el != NULL && !is_delete_var(el->value));
    }
    return MP_OBJ_NULL;
}

static mp_obj_t env_subscr(mp_obj_t self_in, mp_obj_t index, mp_obj_t value) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (value == MP_OBJ_NULL) {
        /* del env[k] */
        mp_map_t *map = mp_obj_dict_get_map(self->dict);
        mp_map_elem_t *el = mp_map_lookup(map, index, MP_MAP_LOOKUP_REMOVE_IF_FOUND);
        if (!el) {
            nlr_raise(mp_obj_new_exception_arg1(&mp_type_KeyError, index));
        }
        env_maybe_sync_os(self, index, mp_const_none, true);
        return mp_const_none;
    } else if (value == MP_OBJ_SENTINEL) {
        /* env[k] */
        mp_map_t *map = mp_obj_dict_get_map(self->dict);
        mp_map_elem_t *el = mp_map_lookup(map, index, MP_MAP_LOOKUP);
        if (!el || is_delete_var(el->value)) {
            nlr_raise(mp_obj_new_exception_arg1(&mp_type_KeyError, index));
        }
        return el->value;
    } else {
        /* env[k] = value */
        env_set_item_internal(self, index, value);
        return mp_const_none;
    }
}

static mp_obj_t env_getiter(mp_obj_t self_in, mp_obj_iter_buf_t *iter_buf) {
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_getiter(self->dict, iter_buf);
}

static const mp_rom_map_elem_t env_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_swap), MP_ROM_PTR(&env_swap_method_obj) },
    { MP_ROM_QSTR(MP_QSTR_detype), MP_ROM_PTR(&env_detype_method_obj) },
    { MP_ROM_QSTR(MP_QSTR_get), MP_ROM_PTR(&env_get_method_obj) },
    { MP_ROM_QSTR(MP_QSTR_pop), MP_ROM_PTR(&env_pop_method_obj) },
    { MP_ROM_QSTR(MP_QSTR_update), MP_ROM_PTR(&env_update_method_obj) },
    { MP_ROM_QSTR(MP_QSTR_DELETE_VAR), MP_ROM_PTR(&mpsh_delete_var_singleton) },
};
static MP_DEFINE_CONST_DICT(env_locals_dict, env_locals_table);

static void env_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    mp_map_elem_t *elem = mp_map_lookup((mp_map_t *)&env_locals_dict.map, MP_OBJ_NEW_QSTR(attr), MP_MAP_LOOKUP);
    if (elem) {
        mp_convert_member_lookup(self_in, &mpsh_env_type, elem->value, dest);
        return;
    }
    /* Forward keys(), values(), items(), clear() to underlying dict */
    mpsh_env_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_load_method_maybe(self->dict, attr, dest);
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_env_type,
    MP_QSTR_Env,
    MP_TYPE_FLAG_ITER_IS_GETITER,
    print, env_print,
    unary_op, env_unary_op,
    binary_op, env_binary_op,
    subscr, env_subscr,
    iter, env_getiter,
    attr, env_attr,
    locals_dict, &env_locals_dict
);

/* ==========================================================================
 * Aliases (aliases['ll'] = 'ls -la', @aliases.register)
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
    mp_obj_t dict;
} mpsh_aliases_obj_t;

typedef struct {
    mp_obj_base_t base;
    mp_obj_t aliases_obj;
    mp_obj_t custom_name;
} mpsh_alias_reg_deco_t;

static const mp_obj_type_t mpsh_aliases_type;

static mp_obj_t alias_reg_deco_call(mp_obj_t self_in, size_t n_args, size_t n_kw, const mp_obj_t *args) {
    mp_arg_check_num(n_args, n_kw, 1, 1, false);
    mpsh_alias_reg_deco_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_aliases_obj_t *al = MP_OBJ_TO_PTR(self->aliases_obj);
    mp_obj_dict_store(al->dict, self->custom_name, args[0]);
    return args[0];
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_alias_reg_deco_type,
    MP_QSTR_register,
    MP_TYPE_FLAG_NONE,
    call, alias_reg_deco_call
);

static mp_obj_t aliases_register(size_t n_args, const mp_obj_t *args) {
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(args[0]);
    mp_obj_t target = args[1];
    if (mp_obj_is_str(target)) {
        /* @aliases.register("myname") */
        mpsh_alias_reg_deco_t *d = mp_obj_malloc(mpsh_alias_reg_deco_t, &mpsh_alias_reg_deco_type);
        d->aliases_obj = args[0];
        d->custom_name = target;
        return MP_OBJ_FROM_PTR(d);
    }
    /* @aliases.register on def _foo(...) -> registers as 'foo' (matching Xonsh!) */
    mp_obj_t name_attr = mp_load_attr(target, MP_QSTR___name__);
    const char *fname = mp_obj_str_get_str(name_attr);
    if (fname[0] == '_' && fname[1] != '\0') {
        fname++;
    }
    mp_obj_dict_store(self->dict, mp_obj_new_str_from_cstr(fname), target);
    return target;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(aliases_register_obj, 2, 2, aliases_register);

static void aliases_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_print_str(print, "Aliases(");
    mp_obj_print_helper(print, self->dict, kind);
    mp_print_str(print, ")");
}

static mp_obj_t aliases_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (op == MP_UNARY_OP_LEN) {
        return mp_unary_op(MP_UNARY_OP_LEN, self->dict);
    }
    if (op == MP_UNARY_OP_BOOL) {
        return mp_unary_op(MP_UNARY_OP_BOOL, self->dict);
    }
    return MP_OBJ_NULL;
}

static mp_obj_t aliases_binary_op(mp_binary_op_t op, mp_obj_t lhs_in, mp_obj_t rhs_in) {
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(lhs_in);
    if (op == MP_BINARY_OP_CONTAINS) {
        return mp_binary_op(MP_BINARY_OP_CONTAINS, self->dict, rhs_in);
    }
    return MP_OBJ_NULL;
}

static mp_obj_t aliases_subscr(mp_obj_t self_in, mp_obj_t index, mp_obj_t value) {
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_obj_subscr(self->dict, index, value);
}

static mp_obj_t aliases_getiter(mp_obj_t self_in, mp_obj_iter_buf_t *iter_buf) {
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(self_in);
    return mp_getiter(self->dict, iter_buf);
}

static const mp_rom_map_elem_t aliases_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_register), MP_ROM_PTR(&aliases_register_obj) },
};
static MP_DEFINE_CONST_DICT(aliases_locals_dict, aliases_locals_table);

static void aliases_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    mp_map_elem_t *elem = mp_map_lookup((mp_map_t *)&aliases_locals_dict.map, MP_OBJ_NEW_QSTR(attr), MP_MAP_LOOKUP);
    if (elem) {
        mp_convert_member_lookup(self_in, &mpsh_aliases_type, elem->value, dest);
        return;
    }
    mpsh_aliases_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mp_load_method_maybe(self->dict, attr, dest);
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_aliases_type,
    MP_QSTR_Aliases,
    MP_TYPE_FLAG_ITER_IS_GETITER,
    print, aliases_print,
    unary_op, aliases_unary_op,
    binary_op, aliases_binary_op,
    subscr, aliases_subscr,
    iter, aliases_getiter,
    attr, aliases_attr,
    locals_dict, &aliases_locals_dict
);

/* ==========================================================================
 * @.imp (Inline dynamic importer: @.imp.os, @.imp.json, @.imp.re, etc.)
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
} mpsh_imp_obj_t;

static void imp_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    (void)self_in;
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    mp_obj_t args[1] = { MP_OBJ_NEW_QSTR(attr) };
    dest[0] = mp_builtin___import__(1, args);
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_imp_type,
    MP_QSTR_XonshImporter,
    MP_TYPE_FLAG_NONE,
    attr, imp_attr
);

static const mpsh_imp_obj_t mpsh_imp_singleton = {
    .base = { &mpsh_imp_type }
};

/* ==========================================================================
 * CommandPipeline (returned by !(cmd), ![cmd], and stored in @.lastcmd)
 * ========================================================================== */

static void drain_fd_nonblock(int *fd_ptr, mpsh_buf_t *buf) {
    if (*fd_ptr < 0) {
        return;
    }
#ifdef _WIN32
    HANDLE h = (HANDLE)_get_osfhandle(*fd_ptr);
    if (h == INVALID_HANDLE_VALUE) {
        close(*fd_ptr);
        *fd_ptr = -1;
        return;
    }
    char tmp[4096];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) {
            /* Broken pipe / EOF */
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        }
        if (avail == 0) {
            break;
        }
        DWORD to_read = avail < sizeof(tmp) ? avail : (DWORD)sizeof(tmp);
        int n = _read(*fd_ptr, tmp, to_read);
        if (n > 0) {
            mpsh_buf_append(buf, tmp, (size_t)n);
        } else {
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        }
    }
#else
    char tmp[4096];
    for (;;) {
        ssize_t n = read(*fd_ptr, tmp, sizeof(tmp));
        if (n > 0) {
            mpsh_buf_append(buf, tmp, (size_t)n);
        } else if (n == 0) {
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        } else {
            if (errno == EINTR) {
                continue;
            }
#ifdef EWOULDBLOCK
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
#else
            if (errno == EAGAIN) {
                break;
            }
#endif
            close(*fd_ptr);
            *fd_ptr = -1;
            break;
        }
    }
#endif
}

void mpsh_cmd_pipeline_wait(mpsh_cmd_pipeline_obj_t *self) {
    if (self->ended) {
        return;
    }
#ifdef _WIN32
    while (self->out_fd >= 0 || self->err_fd >= 0) {
        size_t before = self->raw_out_buf.len + self->raw_err_buf.len;
        drain_fd_nonblock(&self->out_fd, &self->raw_out_buf);
        drain_fd_nonblock(&self->err_fd, &self->raw_err_buf);
        if (self->out_fd < 0 && self->err_fd < 0) {
            break;
        }
        if (self->raw_out_buf.len + self->raw_err_buf.len == before) {
            if (self->last_pid > 0) {
                HANDLE hProc = (HANDLE)(intptr_t)self->last_pid;
                if (WaitForSingleObject(hProc, 10) == WAIT_OBJECT_0) {
                    drain_fd_nonblock(&self->out_fd, &self->raw_out_buf);
                    drain_fd_nonblock(&self->err_fd, &self->raw_err_buf);
                    if (self->out_fd >= 0) { close(self->out_fd); self->out_fd = -1; }
                    if (self->err_fd >= 0) { close(self->err_fd); self->err_fd = -1; }
                    break;
                }
            } else {
                Sleep(5);
            }
        }
    }
    if (self->last_pid > 0) {
        HANDLE hProc = (HANDLE)(intptr_t)self->last_pid;
        WaitForSingleObject(hProc, INFINITE);
        DWORD code = 0;
        if (GetExitCodeProcess(hProc, &code)) {
            self->returncode = (int)code;
        }
        CloseHandle(hProc);
        self->last_pid = 0;
    }
    self->ended = true;
#else
    /* Drain stdout/stderr pipes using poll until EOF and waitpid completes */
    while (self->out_fd >= 0 || self->err_fd >= 0) {
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        if (self->out_fd >= 0) {
            pfds[nfds].fd = self->out_fd;
            pfds[nfds].events = POLLIN | POLLHUP;
            nfds++;
        }
        if (self->err_fd >= 0) {
            pfds[nfds].fd = self->err_fd;
            pfds[nfds].events = POLLIN | POLLHUP;
            nfds++;
        }
        int pr = poll(pfds, nfds, 50);
        if (pr < 0 && errno == EINTR) {
            mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
            continue;
        }
        drain_fd_nonblock(&self->out_fd, &self->raw_out_buf);
        drain_fd_nonblock(&self->err_fd, &self->raw_err_buf);
    }

    if (self->last_pid > 0) {
        int status = 0;
        pid_t w;
        do {
            w = waitpid(self->last_pid, &status, 0);
        } while (w < 0 && errno == EINTR);
        if (w == self->last_pid) {
            if (WIFEXITED(status)) {
                self->returncode = WEXITSTATUS(status);
            } else if (WIFSIGNALED(status)) {
                self->returncode = 128 + WTERMSIG(status);
            }
        }
        /* Reap any other pipeline sibling processes in pgid */
        if (self->pgid > 0) {
            while (waitpid(-self->pgid, NULL, WNOHANG) > 0) {
            }
        }
    }
    self->ended = true;
#endif
}

/* Construct a MicroPython str from raw subprocess bytes, replacing malformed UTF-8 with U+FFFD */
static mp_obj_t mpsh_new_str_utf8_safe(const char *s, size_t len) {
    if (!s || len == 0) {
        return MP_OBJ_NEW_QSTR(MP_QSTR_);
    }
    bool all_valid = true;
    for (size_t i = 0; i < len;) {
        unsigned char c0 = (unsigned char)s[i];
        if (c0 < 0x80) {
            i++;
            continue;
        }
        size_t n = 1;
        uint32_t cp = mpsh_utf8_decode(s + i, len - i, &n);
        if (n < 2 || (cp >= 0xd800 && cp <= 0xdfff)) {
            all_valid = false;
            break;
        }
        i += n;
    }
    if (all_valid) {
        return mp_obj_new_str(s, len);
    }
    mpsh_buf_t clean;
    mpsh_buf_init(&clean);
    mpsh_buf_reserve(&clean, len + 16);
    for (size_t i = 0; i < len;) {
        unsigned char c0 = (unsigned char)s[i];
        if (c0 < 0x80) {
            mpsh_buf_push(&clean, (char)c0);
            i++;
            continue;
        }
        size_t n = 1;
        uint32_t cp = mpsh_utf8_decode(s + i, len - i, &n);
        if (n >= 2 && !(cp >= 0xd800 && cp <= 0xdfff)) {
            mpsh_buf_append(&clean, s + i, n);
            i += n;
        } else {
            mpsh_buf_append(&clean, "\xef\xbf\xbd", 3);
            i++;
        }
    }
    mp_obj_t res = mp_obj_new_str(clean.data ? clean.data : "", clean.len);
    mpsh_buf_free(&clean);
    return res;
}

/* Format stdout matching Xonsh's CommandPipeline.get_formatted_lines:
 * - Normalize \r\n -> \n and standalone \r -> \n
 * - If single line, strip trailing \n
 * - If multiple lines, preserve trailing \n
 */
static mp_obj_t format_xonsh_lines_str(const char *raw, size_t len) {
    if (!raw || len == 0) {
        return MP_OBJ_NEW_QSTR(MP_QSTR_);
    }
    mpsh_buf_t norm;
    mpsh_buf_init(&norm);
    size_t newlines = 0;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] == '\r') {
            if (i + 1 < len && raw[i + 1] == '\n') {
                i++;
            }
            mpsh_buf_push(&norm, '\n');
            newlines++;
        } else {
            if (raw[i] == '\n') {
                newlines++;
            }
            mpsh_buf_push(&norm, raw[i]);
        }
    }
    /* Count logical lines: if 1 line (either 0 newlines, or 1 newline at very end), strip trailing \n */
    size_t out_len = norm.len;
    bool single_line = (newlines == 0) || (newlines == 1 && out_len > 0 && norm.data[out_len - 1] == '\n');
    if (single_line && out_len > 0 && norm.data[out_len - 1] == '\n') {
        out_len--;
    }
    mp_obj_t res = mpsh_new_str_utf8_safe(norm.data ? norm.data : "", out_len);
    mpsh_buf_free(&norm);
    return res;
}

mp_obj_t mpsh_format_captured_stdout(const char *raw, size_t len, const char *decorator) {
    if (decorator && strcmp(decorator, "lines") == 0) {
        mp_obj_t list = mp_obj_new_list(0, NULL);
        if (!raw || len == 0) {
            return list;
        }
        size_t start = 0;
        for (size_t i = 0; i < len; i++) {
            if (raw[i] == '\n') {
                size_t slen = i - start;
                if (slen > 0 && raw[start + slen - 1] == '\r') {
                    slen--;
                }
                mp_obj_list_append(list, mpsh_new_str_utf8_safe(raw + start, slen));
                start = i + 1;
            }
        }
        if (start < len) {
            size_t slen = len - start;
            if (slen > 0 && raw[start + slen - 1] == '\r') {
                slen--;
            }
            mp_obj_list_append(list, mpsh_new_str_utf8_safe(raw + start, slen));
        }
        return list;
    }
    mp_obj_t s = format_xonsh_lines_str(raw, len);
    if (decorator && strcmp(decorator, "json") == 0) {
        mp_obj_t mod_args[1] = { MP_OBJ_NEW_QSTR(MP_QSTR_json) };
        mp_obj_t json_mod = mp_builtin___import__(1, mod_args);
        mp_obj_t loads_fn = mp_load_attr(json_mod, MP_QSTR_loads);
        return mp_call_function_1(loads_fn, s);
    }
    return s;
}

mp_obj_t mpsh_cmd_pipeline_new(pid_t pgid, pid_t last_pid, int out_fd, int err_fd,
                               bool ended, int returncode,
                               const char *out_data, size_t out_len,
                               const char *err_data, size_t err_len,
                               mp_obj_t args_list, bool captured) {
    mpsh_cmd_pipeline_obj_t *o = mp_obj_malloc_with_finaliser(mpsh_cmd_pipeline_obj_t, &mpsh_cmd_pipeline_type);
    o->pgid = pgid;
    o->last_pid = last_pid;
    o->out_fd = out_fd;
    o->err_fd = err_fd;
    o->ended = ended;
    o->returncode = returncode;
    mpsh_buf_init(&o->raw_out_buf);
    mpsh_buf_init(&o->raw_err_buf);
    if (out_data && out_len > 0) {
        mpsh_buf_append(&o->raw_out_buf, out_data, out_len);
    }
    if (err_data && err_len > 0) {
        mpsh_buf_append(&o->raw_err_buf, err_data, err_len);
    }
    o->args_list = args_list ? args_list : mp_obj_new_list(0, NULL);
    o->captured = captured;
    return MP_OBJ_FROM_PTR(o);
}

static mp_obj_t cmd_pipeline_del(mp_obj_t self_in) {
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->out_fd >= 0) {
        close(self->out_fd);
        self->out_fd = -1;
    }
    if (self->err_fd >= 0) {
        close(self->err_fd);
        self->err_fd = -1;
    }
#ifndef _WIN32
    if (!self->ended && self->last_pid > 0) {
        waitpid(self->last_pid, NULL, WNOHANG);
        if (self->pgid > 0) {
            while (waitpid(-self->pgid, NULL, WNOHANG) > 0) {
            }
        }
    }
#endif
    mpsh_buf_free(&self->raw_out_buf);
    mpsh_buf_free(&self->raw_err_buf);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(cmd_pipeline_del_obj, cmd_pipeline_del);

static mp_obj_t cmd_pipeline_end(mp_obj_t self_in) {
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_cmd_pipeline_wait(self);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(cmd_pipeline_end_obj, cmd_pipeline_end);

static void cmd_pipeline_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_cmd_pipeline_wait(self);
    if (kind == PRINT_STR) {
        mp_obj_t out_s = format_xonsh_lines_str(self->raw_out_buf.data, self->raw_out_buf.len);
        mp_obj_print_helper(print, out_s, PRINT_STR);
    } else {
        mp_printf(print, "CommandPipeline(returncode=%d, args=", self->returncode);
        mp_obj_print_helper(print, self->args_list, PRINT_REPR);
        mp_print_str(print, ")");
    }
}

static mp_obj_t cmd_pipeline_unary_op(mp_unary_op_t op, mp_obj_t self_in) {
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_cmd_pipeline_wait(self);
    switch (op) {
        case MP_UNARY_OP_BOOL:
            return mp_obj_new_bool(self->returncode == 0);
        case MP_UNARY_OP_INT_MAYBE:
            return MP_OBJ_NEW_SMALL_INT(self->returncode);
        case MP_UNARY_OP_HASH:
            return MP_OBJ_NEW_SMALL_INT(self->returncode);
        default:
            return MP_OBJ_NULL;
    }
}

static mp_obj_t cmd_pipeline_binary_op(mp_binary_op_t op, mp_obj_t lhs_in, mp_obj_t rhs_in) {
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(lhs_in);
    if (op == MP_BINARY_OP_EQUAL) {
        mpsh_cmd_pipeline_wait(self);
        if (mp_obj_is_int(rhs_in)) {
            return mp_obj_new_bool(self->returncode == mp_obj_get_int(rhs_in));
        }
        if (mp_obj_is_str(rhs_in)) {
            mp_obj_t out_s = format_xonsh_lines_str(self->raw_out_buf.data, self->raw_out_buf.len);
            return mp_obj_new_bool(mp_obj_equal(out_s, rhs_in));
        }
        if (mp_obj_is_type(rhs_in, &mpsh_cmd_pipeline_type)) {
            return mp_obj_new_bool(lhs_in == rhs_in);
        }
        return mp_const_false;
    }
    return MP_OBJ_NULL;
}

static mp_obj_t cmd_pipeline_getiter(mp_obj_t self_in, mp_obj_iter_buf_t *iter_buf) {
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(self_in);
    mpsh_cmd_pipeline_wait(self);
    /* Iterate over lines of stdout (preserving \n per line like Xonsh iter(CommandPipeline)) */
    mp_obj_t lines = mp_obj_new_list(0, NULL);
    const char *raw = self->raw_out_buf.data;
    size_t len = self->raw_out_buf.len;
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] == '\n') {
            size_t slen = i - start;
            if (slen > 0 && raw[start + slen - 1] == '\r') {
                mpsh_buf_t tmp;
                mpsh_buf_init(&tmp);
                mpsh_buf_append(&tmp, raw + start, slen - 1);
                mpsh_buf_push(&tmp, '\n');
                mp_obj_list_append(lines, mpsh_new_str_utf8_safe(tmp.data, tmp.len));
                mpsh_buf_free(&tmp);
            } else {
                mp_obj_list_append(lines, mpsh_new_str_utf8_safe(raw + start, slen + 1));
            }
            start = i + 1;
        }
    }
    if (start < len) {
        mp_obj_list_append(lines, mpsh_new_str_utf8_safe(raw + start, len - start));
    }
    /* Note: strip trailing \n when single line or match xonsh line iteration; wait: in xonsh
     * `for line in !(ls):` yields lines with trailing \n (like file iteration) or stripped?
     * Wait: Xonsh's CommandPipeline.__iter__ yields lines with \n (like file.readlines) except
     * let's check: most scripts do `line.strip()`. Yielding lines as above matches standard file iter! */
    return mp_getiter(lines, iter_buf);
}

static const mp_rom_map_elem_t cmd_pipeline_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&cmd_pipeline_del_obj) },
    { MP_ROM_QSTR(MP_QSTR_end), MP_ROM_PTR(&cmd_pipeline_end_obj) },
};
static MP_DEFINE_CONST_DICT(cmd_pipeline_locals_dict, cmd_pipeline_locals_table);

static void cmd_pipeline_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    if (dest[0] != MP_OBJ_NULL) {
        return;
    }
    mpsh_cmd_pipeline_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (attr == MP_QSTR_output) {
        /* Non-blocking lazy output */
        drain_fd_nonblock(&self->out_fd, &self->raw_out_buf);
        dest[0] = format_xonsh_lines_str(self->raw_out_buf.data, self->raw_out_buf.len);
        return;
    }
    if (attr == MP_QSTR_out) {
        mpsh_cmd_pipeline_wait(self);
        dest[0] = format_xonsh_lines_str(self->raw_out_buf.data, self->raw_out_buf.len);
        return;
    }
    if (attr == MP_QSTR_err || attr == MP_QSTR_errors) {
        mpsh_cmd_pipeline_wait(self);
        dest[0] = mpsh_new_str_utf8_safe(self->raw_err_buf.data ? self->raw_err_buf.data : "", self->raw_err_buf.len);
        return;
    }
    if (attr == MP_QSTR_raw_out) {
        mpsh_cmd_pipeline_wait(self);
        dest[0] = mp_obj_new_bytes((const byte *)(self->raw_out_buf.data ? self->raw_out_buf.data : ""), self->raw_out_buf.len);
        return;
    }
    if (attr == MP_QSTR_raw_err) {
        mpsh_cmd_pipeline_wait(self);
        dest[0] = mp_obj_new_bytes((const byte *)(self->raw_err_buf.data ? self->raw_err_buf.data : ""), self->raw_err_buf.len);
        return;
    }
    if (attr == MP_QSTR_rtn || attr == MP_QSTR_returncode) {
        mpsh_cmd_pipeline_wait(self);
        dest[0] = MP_OBJ_NEW_SMALL_INT(self->returncode);
        return;
    }
    if (attr == MP_QSTR_pid) {
#ifdef _WIN32
        if (self->last_pid > 0 && !self->ended) {
            DWORD pid = GetProcessId((HANDLE)(intptr_t)self->last_pid);
            dest[0] = (pid > 0) ? mp_obj_new_int_from_uint(pid) : mp_const_none;
        } else {
            dest[0] = (self->pgid > 0) ? mp_obj_new_int((mp_int_t)self->pgid) : mp_const_none;
        }
#else
        dest[0] = (self->last_pid > 0) ? mp_obj_new_int((mp_int_t)self->last_pid) : mp_const_none;
#endif
        return;
    }
    if (attr == MP_QSTR_args) {
        dest[0] = self->args_list;
        return;
    }
    dest[1] = MP_OBJ_SENTINEL;
}

MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_cmd_pipeline_type,
    MP_QSTR_CommandPipeline,
    MP_TYPE_FLAG_ITER_IS_GETITER | MP_TYPE_FLAG_EQ_CHECKS_OTHER_TYPE,
    print, cmd_pipeline_print,
    unary_op, cmd_pipeline_unary_op,
    binary_op, cmd_pipeline_binary_op,
    iter, cmd_pipeline_getiter,
    attr, cmd_pipeline_attr,
    locals_dict, &cmd_pipeline_locals_dict
);

/* ==========================================================================
 * XonshSession (__xonsh__ / @)
 * ========================================================================== */

typedef struct {
    mp_obj_base_t base;
    mp_obj_t env;
    mp_obj_t aliases;
    mp_obj_t lastcmd;
} mpsh_session_obj_t;

static void session_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind) {
    (void)self_in;
    (void)kind;
    mp_print_str(print, "<XonshSession @>");
}

static void session_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest) {
    mpsh_session_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (dest[0] == MP_OBJ_NULL) {
        /* Load */
        if (attr == MP_QSTR_env) {
            dest[0] = self->env;
        } else if (attr == MP_QSTR_aliases) {
            dest[0] = self->aliases;
        } else if (attr == MP_QSTR_imp) {
            dest[0] = MP_OBJ_FROM_PTR(&mpsh_imp_singleton);
        } else if (attr == MP_QSTR_lastcmd) {
            dest[0] = self->lastcmd;
        }
    } else if (dest[1] != MP_OBJ_NULL) {
        /* Store */
        if (attr == MP_QSTR_lastcmd) {
            self->lastcmd = dest[1];
            dest[0] = MP_OBJ_NULL;
        }
    }
}

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_session_type,
    MP_QSTR_XonshSession,
    MP_TYPE_FLAG_NONE,
    print, session_print,
    attr, session_attr
);

MP_REGISTER_ROOT_POINTER(mp_obj_t mpsh_session_root);

mp_obj_t mpsh_get_xonsh_obj(void) {
    return MP_STATE_PORT(mpsh_session_root);
}

mp_obj_t mpsh_get_env_obj(void) {
    mpsh_session_obj_t *s = MP_OBJ_TO_PTR(MP_STATE_PORT(mpsh_session_root));
    return s->env;
}

mp_obj_t mpsh_get_aliases_obj(void) {
    mpsh_session_obj_t *s = MP_OBJ_TO_PTR(MP_STATE_PORT(mpsh_session_root));
    return s->aliases;
}

void mpsh_rt_set_lastcmd(mp_obj_t pipeline_obj) {
    mpsh_session_obj_t *s = MP_OBJ_TO_PTR(MP_STATE_PORT(mpsh_session_root));
    s->lastcmd = pipeline_obj;
}

/* ==========================================================================
 * C-level Environment & Scope Lookup APIs
 * ========================================================================== */

bool mpsh_env_get_bool(qstr key, bool def_val) {
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    mp_map_t *map = mp_obj_dict_get_map(env->dict);
    mp_map_elem_t *el = mp_map_lookup(map, MP_OBJ_NEW_QSTR(key), MP_MAP_LOOKUP);
    if (!el || is_delete_var(el->value)) {
        return def_val;
    }
    return mp_obj_is_true(el->value);
}

bool mpsh_env_lookup_cstr(const char *key, size_t key_len, mpsh_buf_t *out) {
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    mp_map_t *map = mp_obj_dict_get_map(env->dict);
    mp_obj_t kobj = mp_obj_new_str(key, key_len);
    mp_map_elem_t *el = mp_map_lookup(map, kobj, MP_MAP_LOOKUP);
    if (!el || is_delete_var(el->value)) {
        return false;
    }
    mp_obj_to_str_buf(el->value, out, is_path_var_name(key, key_len));
    return true;
}

const char *mpsh_env_get_cstr(const char *key, char *scratch, size_t scratch_sz) {
    mpsh_buf_t b;
    mpsh_buf_init(&b);
    if (!mpsh_env_lookup_cstr(key, strlen(key), &b)) {
        mpsh_buf_free(&b);
        return NULL;
    }
    size_t n = b.len < scratch_sz - 1 ? b.len : scratch_sz - 1;
    if (b.data && n > 0) {
        memcpy(scratch, b.data, n);
    }
    scratch[n] = '\0';
    mpsh_buf_free(&b);
    return scratch;
}

void mpsh_env_set_cstr(const char *key, const char *val) {
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    env_set_item_internal(env, mp_obj_new_str_from_cstr(key), mp_obj_new_str_from_cstr(val));
}

void mpsh_env_unset_cstr(const char *key) {
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    env_set_item_internal(env, mp_obj_new_str_from_cstr(key), mpsh_get_delete_var_sentinel());
}

char **mpsh_env_build_envp(const mpsh_env_kv_t *overrides, size_t n_overrides) {
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    mp_map_t *map = mp_obj_dict_get_map(env->dict);
    size_t max_entries = map->used + n_overrides + 2;
    char **envp = calloc(max_entries, sizeof(char *));
    size_t count = 0;
    mpsh_buf_t b;
    mpsh_buf_init(&b);

    for (size_t i = 0; i < map->alloc; i++) {
        if (!mp_map_slot_is_filled(map, i)) {
            continue;
        }
        mp_obj_t k = map->table[i].key;
        mp_obj_t v = map->table[i].value;
        if (is_delete_var(v)) {
            continue;
        }
        size_t klen = 0;
        const char *kstr = mp_obj_str_get_data(k, &klen);

        /* Check if overridden or deleted in inline command overrides */
        bool skip = false;
        for (size_t j = 0; j < n_overrides; j++) {
            if (strlen(overrides[j].key) == klen && memcmp(overrides[j].key, kstr, klen) == 0) {
                skip = true;
                break;
            }
        }
        if (skip) {
            continue;
        }
        mpsh_buf_clear(&b);
        mpsh_buf_append(&b, kstr, klen);
        mpsh_buf_push(&b, '=');
        mp_obj_to_str_buf(v, &b, is_path_var_name(kstr, klen));
        envp[count++] = strdup(b.data ? b.data : "");
    }

    for (size_t j = 0; j < n_overrides; j++) {
        if (overrides[j].val == NULL) {
            continue; /* Unset / DELETE_VAR */
        }
        mpsh_buf_clear(&b);
        mpsh_buf_printf(&b, "%s=%s", overrides[j].key, overrides[j].val);
        envp[count++] = strdup(b.data ? b.data : "");
    }

    envp[count] = NULL;
    mpsh_buf_free(&b);
    return envp;
}

void mpsh_env_free_envp(char **envp) {
    if (!envp) {
        return;
    }
    for (size_t i = 0; envp[i]; i++) {
        free(envp[i]);
    }
    free(envp);
}

/* Nanosecond C-level Python scope lookup on MicroPython's globals/locals/builtins! */
bool mpsh_is_in_python_scope(const char *name, size_t len, bool *is_builtin_only) {
    if (is_builtin_only) {
        *is_builtin_only = false;
    }
    qstr q = qstr_find_strn(name, len);
    if (q == MP_QSTRnull) {
        return false;
    }
    mp_obj_t qobj = MP_OBJ_NEW_QSTR(q);

    mp_obj_dict_t *locals = mp_locals_get();
    mp_obj_dict_t *globals = mp_globals_get();
    if (locals && locals != globals) {
        if (mp_map_lookup(&locals->map, qobj, MP_MAP_LOOKUP) != NULL) {
            return true;
        }
    }
    if (globals) {
        if (mp_map_lookup(&globals->map, qobj, MP_MAP_LOOKUP) != NULL) {
            return true;
        }
    }
    if (mp_map_lookup((mp_map_t *)&mp_module_builtins_globals.map, qobj, MP_MAP_LOOKUP) != NULL) {
        if (is_builtin_only) {
            *is_builtin_only = true;
        }
        return true;
    }
    return false;
}

bool mpsh_is_alias(const char *name, size_t len) {
    mpsh_aliases_obj_t *al = MP_OBJ_TO_PTR(mpsh_get_aliases_obj());
    mp_map_t *map = mp_obj_dict_get_map(al->dict);
    mp_obj_t key = mp_obj_new_str(name, len);
    return mp_map_lookup(map, key, MP_MAP_LOOKUP) != NULL;
}

bool mpsh_is_shell_builtin(const char *name, size_t len) {
    static const char *const builtins[] = {
        "cd", "pushd", "popd", "dirs", "jobs", "fg", "bg", "kill",
        "export", "unset", "exit", "showcmd", "which", "history",
        "source-bash", "source_bash", "source", NULL
    };
    for (size_t i = 0; builtins[i]; i++) {
        if (strlen(builtins[i]) == len && memcmp(builtins[i], name, len) == 0) {
            return true;
        }
    }
    return false;
}

static bool check_exec_candidate(const char *cand, char *out_path, size_t out_sz) {
#ifdef _WIN32
    static const char *const exts[] = { "", ".exe", ".cmd", ".bat", ".com", NULL };
    char buf[PATH_MAX];
    for (size_t i = 0; exts[i]; i++) {
        snprintf(buf, sizeof(buf), "%s%s", cand, exts[i]);
        struct stat st;
        if (stat(buf, &st) == 0 && !S_ISDIR(st.st_mode)) {
            /* On Windows stat succeeds on non-exe files too; require extension if no dot in basename */
            const char *sl = strrchr(buf, '/');
            const char *bsl = strrchr(buf, '\\');
            const char *base = (bsl && (!sl || bsl > sl)) ? (bsl + 1) : (sl ? sl + 1 : buf);
            if (strchr(base, '.') != NULL) {
                if (out_path && out_sz > 0) snprintf(out_path, out_sz, "%s", buf);
                return true;
            }
        }
    }
    return false;
#else
    struct stat st;
    if (stat(cand, &st) == 0 && !S_ISDIR(st.st_mode) && access(cand, X_OK) == 0) {
        if (out_path && out_sz > 0) {
            snprintf(out_path, out_sz, "%s", cand);
        }
        return true;
    }
    return false;
#endif
}

bool mpsh_resolve_executable(const char *name, char *out_path, size_t out_sz) {
    if (!name || !*name) {
        return false;
    }
    if (strchr(name, '/') || strchr(name, '\\')) {
        return check_exec_candidate(name, out_path, out_sz);
    }
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    mp_map_t *map = mp_obj_dict_get_map(env->dict);
    mp_map_elem_t *el = mp_map_lookup(map, MP_OBJ_NEW_QSTR(MP_QSTR_PATH), MP_MAP_LOOKUP);
    if (!el || is_delete_var(el->value)) {
        return false;
    }
    char candidate[PATH_MAX];
    if (mp_obj_is_type(el->value, &mp_type_list) || mp_obj_is_type(el->value, &mp_type_tuple)) {
        size_t len = 0;
        mp_obj_t *items = NULL;
        mp_obj_get_array(el->value, &len, &items);
        for (size_t i = 0; i < len; i++) {
            if (!mp_obj_is_str(items[i])) {
                continue;
            }
            const char *dir = mp_obj_str_get_str(items[i]);
            mpsh_buf_t exp_dir;
            mpsh_buf_init(&exp_dir);
            mpsh_expand_tilde(dir, &exp_dir);
            snprintf(candidate, sizeof(candidate), "%s/%s",
                     (exp_dir.data && exp_dir.len > 0) ? exp_dir.data : ".", name);
            mpsh_buf_free(&exp_dir);
            if (check_exec_candidate(candidate, out_path, out_sz)) {
                return true;
            }
        }
    } else if (mp_obj_is_str(el->value)) {
        const char *p = mp_obj_str_get_str(el->value);
        while (*p) {
            const char *sep = strchr(p, MPSH_PATH_SEP);
            size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
            if (dlen < sizeof(candidate) - strlen(name) - 2) {
                memcpy(candidate, p, dlen);
                candidate[dlen] = '/';
                strcpy(candidate + dlen + 1, name);
                if (check_exec_candidate(candidate, out_path, out_sz)) {
                    return true;
                }
            }
            if (!sep) {
                break;
            }
            p = sep + 1;
        }
    }
    return false;
}

/* ==========================================================================
 * Tilde & Globbing Engine (g`...`, r`...`, `...`, m`...`, bare wildcards)
 * ========================================================================== */

void mpsh_expand_tilde(const char *in, mpsh_buf_t *out) {
    if (!in || in[0] != '~') {
        mpsh_buf_puts(out, in ? in : "");
        return;
    }
    const char *slash = strchr(in, '/');
    size_t ulen = slash ? (size_t)(slash - (in + 1)) : strlen(in + 1);
    if (ulen == 0) {
        char home_buf[PATH_MAX];
        const char *home = mpsh_env_get_cstr("HOME", home_buf, sizeof(home_buf));
        if (!home) {
            home = mpsh_os_home();
        }
        if (home) {
            mpsh_buf_puts(out, home);
            if (slash) {
                mpsh_buf_puts(out, slash);
            }
            return;
        }
    } else {
#ifndef _WIN32
        char uname[256];
        if (ulen < sizeof(uname)) {
            memcpy(uname, in + 1, ulen);
            uname[ulen] = '\0';
            struct passwd *pw = getpwnam(uname);
            if (pw && pw->pw_dir) {
                mpsh_buf_puts(out, pw->pw_dir);
                if (slash) {
                    mpsh_buf_puts(out, slash);
                }
                return;
            }
        }
#endif
    }
    mpsh_buf_puts(out, in);
}

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} str_vec_t;

static void svec_push(str_vec_t *v, const char *s) {
    if (v->len + 1 > v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->items = realloc(v->items, v->cap * sizeof(char *));
    }
    v->items[v->len++] = strdup(s);
}

static void svec_free(str_vec_t *v) {
    for (size_t i = 0; i < v->len; i++) {
        free(v->items[i]);
    }
    free(v->items);
    v->items = NULL;
    v->len = v->cap = 0;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

#ifndef _WIN32
/* Convert Python regex shorthand (\w, \d, \s) to POSIX ERE classes & anchor ^...$ */
static void build_anchored_ere(const char *pat, mpsh_buf_t *ere) {
    mpsh_buf_push(ere, '^');
    mpsh_buf_push(ere, '(');
    bool in_class = false;
    for (size_t i = 0; pat[i]; i++) {
        if (pat[i] == '[' && !in_class) {
            in_class = true;
            mpsh_buf_push(ere, '[');
            continue;
        }
        if (pat[i] == ']' && in_class) {
            in_class = false;
            mpsh_buf_push(ere, ']');
            continue;
        }
        if (pat[i] == '\\' && pat[i + 1]) {
            char nxt = pat[i + 1];
            if (nxt == 'w') {
                mpsh_buf_puts(ere, in_class ? "[:alnum:]_" : "[[:alnum:]_]");
                i++;
                continue;
            }
            if (nxt == 'W') {
                if (!in_class) {
                    mpsh_buf_puts(ere, "[^[:alnum:]_]");
                    i++;
                    continue;
                }
            }
            if (nxt == 'd') {
                mpsh_buf_puts(ere, in_class ? "[:digit:]" : "[[:digit:]]");
                i++;
                continue;
            }
            if (nxt == 'D') {
                if (!in_class) {
                    mpsh_buf_puts(ere, "[^[:digit:]]");
                    i++;
                    continue;
                }
            }
            if (nxt == 's') {
                mpsh_buf_puts(ere, in_class ? "[:space:]" : "[[:space:]]");
                i++;
                continue;
            }
            mpsh_buf_push(ere, '\\');
            mpsh_buf_push(ere, nxt);
            i++;
            continue;
        }
        mpsh_buf_push(ere, pat[i]);
    }
    mpsh_buf_push(ere, ')');
    mpsh_buf_push(ere, '$');
}
#endif

static bool has_glob_meta(const char *s) {
    for (; *s; s++) {
        if (*s == '*' || *s == '?' || *s == '[') {
            return true;
        }
    }
    return false;
}

static void join_rel(const char *dir_prefix, const char *name, mpsh_buf_t *out) {
    mpsh_buf_clear(out);
    if (!dir_prefix || dir_prefix[0] == '\0') {
        mpsh_buf_puts(out, name);
    } else if (strcmp(dir_prefix, "/") == 0) {
        mpsh_buf_printf(out, "/%s", name);
    } else {
        mpsh_buf_printf(out, "%s/%s", dir_prefix, name);
    }
}

static void glob_walk_segments(const char *dir_fs, const char *dir_disp,
                               char **segs, size_t n_segs, size_t idx,
                               bool is_regex, bool dotglob, str_vec_t *out) {
    if (idx >= n_segs) {
        if (dir_disp && dir_disp[0]) {
            svec_push(out, dir_disp);
        }
        return;
    }
    const char *seg = segs[idx];
    if (seg[0] == '\0') {
        /* Trailing slash -> require directory */
        struct stat st;
        if (stat(dir_fs[0] ? dir_fs : ".", &st) == 0 && S_ISDIR(st.st_mode)) {
            mpsh_buf_t b;
            mpsh_buf_init(&b);
            mpsh_buf_printf(&b, "%s/", dir_disp);
            svec_push(out, b.data);
            mpsh_buf_free(&b);
        }
        return;
    }

    /* Recursive ** for normal glob */
    if (!is_regex && strcmp(seg, "**") == 0) {
        /* Zero intermediate directories */
        glob_walk_segments(dir_fs, dir_disp, segs, n_segs, idx + 1, false, dotglob, out);
        /* One or more intermediate directories */
        DIR *d = opendir(dir_fs[0] ? dir_fs : ".");
        if (!d) {
            return;
        }
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            if (!dotglob && de->d_name[0] == '.') {
                continue;
            }
            mpsh_buf_t sub_fs, sub_disp;
            mpsh_buf_init(&sub_fs);
            mpsh_buf_init(&sub_disp);
            join_rel(dir_fs, de->d_name, &sub_fs);
            join_rel(dir_disp, de->d_name, &sub_disp);
            struct stat st;
            if (stat(sub_fs.data, &st) == 0 && S_ISDIR(st.st_mode)) {
                glob_walk_segments(sub_fs.data, sub_disp.data, segs, n_segs, idx, false, dotglob, out);
            }
            mpsh_buf_free(&sub_fs);
            mpsh_buf_free(&sub_disp);
        }
        closedir(d);
        return;
    }

    /* Literal segment optimization for normal glob (also handles '.' and '..') */
    if (!is_regex && !has_glob_meta(seg)) {
        mpsh_buf_t sub_fs, sub_disp;
        mpsh_buf_init(&sub_fs);
        mpsh_buf_init(&sub_disp);
        join_rel(dir_fs, seg, &sub_fs);
        join_rel(dir_disp, seg, &sub_disp);
        struct stat st;
        if (lstat(sub_fs.data, &st) == 0) {
            if (idx + 1 == n_segs || S_ISDIR(st.st_mode)) {
                glob_walk_segments(sub_fs.data, sub_disp.data, segs, n_segs, idx + 1, false, dotglob, out);
            }
        }
        mpsh_buf_free(&sub_fs);
        mpsh_buf_free(&sub_disp);
        return;
    }

#ifdef _WIN32
    mp_obj_t win_rx = MP_OBJ_NULL;
    if (is_regex) {
        mpsh_buf_t pat_b;
        mpsh_buf_init(&pat_b);
        mpsh_buf_printf(&pat_b, "^(%s)$", seg);
        mp_obj_t mod_args[1] = { MP_OBJ_NEW_QSTR(MP_QSTR_re) };
        mp_obj_t re_mod = mp_builtin___import__(1, mod_args);
        mp_obj_t comp_fn = mp_load_attr(re_mod, MP_QSTR_compile);
        win_rx = mp_call_function_1(comp_fn, mp_obj_new_str_from_cstr(pat_b.data ? pat_b.data : "^()$"));
        mpsh_buf_free(&pat_b);
    }
#else
    regex_t rx;
    if (is_regex) {
        mpsh_buf_t ere;
        mpsh_buf_init(&ere);
        build_anchored_ere(seg, &ere);
        int rc = regcomp(&rx, ere.data, REG_EXTENDED | REG_NOSUB);
        mpsh_buf_free(&ere);
        if (rc != 0) {
            mp_raise_ValueError(MP_ERROR_TEXT("invalid regex glob segment"));
        }
    }
#endif

    bool allow_dot = dotglob || (seg[0] == '.') || (is_regex && seg[0] == '\\' && seg[1] == '.');
    DIR *d = opendir(dir_fs[0] ? dir_fs : ".");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            if (!allow_dot && de->d_name[0] == '.') {
                continue;
            }
            bool matched = false;
            if (is_regex) {
#ifdef _WIN32
                mp_obj_t mm[3];
                mp_load_method(win_rx, MP_QSTR_match, mm);
                mm[2] = mp_obj_new_str_from_cstr(de->d_name);
                matched = (mp_call_method_n_kw(1, 0, mm) != mp_const_none);
#else
                matched = (regexec(&rx, de->d_name, 0, NULL, 0) == 0);
#endif
            } else {
                matched = mpsh_fnmatch(seg, de->d_name);
            }
            if (matched) {
                mpsh_buf_t sub_fs, sub_disp;
                mpsh_buf_init(&sub_fs);
                mpsh_buf_init(&sub_disp);
                join_rel(dir_fs, de->d_name, &sub_fs);
                join_rel(dir_disp, de->d_name, &sub_disp);
                if (idx + 1 == n_segs) {
                    svec_push(out, sub_disp.data);
                } else {
                    struct stat st;
                    if (stat(sub_fs.data, &st) == 0 && S_ISDIR(st.st_mode)) {
                        glob_walk_segments(sub_fs.data, sub_disp.data, segs, n_segs, idx + 1, is_regex, dotglob, out);
                    }
                }
                mpsh_buf_free(&sub_fs);
                mpsh_buf_free(&sub_disp);
            }
        }
        closedir(d);
    }
#ifndef _WIN32
    if (is_regex) {
        regfree(&rx);
    }
#endif
}

static void walk_all_paths_for_mglob(const char *dir_fs, const char *dir_disp, bool dotglob, str_vec_t *all) {
    DIR *d = opendir(dir_fs[0] ? dir_fs : ".");
    if (!d) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        if (!dotglob && de->d_name[0] == '.') {
            continue;
        }
        mpsh_buf_t sub_fs, sub_disp;
        mpsh_buf_init(&sub_fs);
        mpsh_buf_init(&sub_disp);
        join_rel(dir_fs, de->d_name, &sub_fs);
        join_rel(dir_disp, de->d_name, &sub_disp);
        svec_push(all, sub_disp.data);
        struct stat st;
        if (lstat(sub_fs.data, &st) == 0 && S_ISDIR(st.st_mode)) {
            walk_all_paths_for_mglob(sub_fs.data, sub_disp.data, dotglob, all);
        }
        mpsh_buf_free(&sub_fs);
        mpsh_buf_free(&sub_disp);
    }
    closedir(d);
}

static void run_glob_to_vec(const char *pattern, bool is_regex, str_vec_t *vec) {
    mpsh_buf_t exp;
    mpsh_buf_init(&exp);
    mpsh_expand_tilde(pattern, &exp);
    const char *pat = exp.data ? exp.data : "";

    bool dotglob = mpsh_env_get_bool(MP_QSTR_DOTGLOB, false);
    bool glob_sorted = is_regex ? true : mpsh_env_get_bool(MP_QSTR_GLOB_SORTED, true);

    const char *start_fs = "";
    const char *start_disp = "";
    const char *rest = pat;
    if (pat[0] == '/') {
        start_fs = "/";
        start_disp = "/";
        while (*rest == '/') {
            rest++;
        }
    }

    /* Split rest on '/' */
    str_vec_t segs = {0};
    if (*rest == '\0' && pat[0] == '/') {
        svec_push(&vec[0], "/");
        mpsh_buf_free(&exp);
        return;
    }
    const char *p = rest;
    while (1) {
        const char *sl = strchr(p, '/');
        if (!sl) {
            svec_push(&segs, p);
            break;
        }
        char *part = strndup(p, (size_t)(sl - p));
        svec_push(&segs, part);
        free(part);
        p = sl + 1;
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            svec_push(&segs, "");
            break;
        }
    }

    glob_walk_segments(start_fs, start_disp, segs.items, segs.len, 0, is_regex, dotglob, vec);
    svec_free(&segs);
    mpsh_buf_free(&exp);

    if (glob_sorted && vec->len > 1) {
        qsort(vec->items, vec->len, sizeof(char *), cmp_cstr_ptr);
    }
    /* Deduplicate if ** produced overlapping hits */
    if (vec->len > 1 && glob_sorted) {
        size_t w = 1;
        for (size_t r = 1; r < vec->len; r++) {
            if (strcmp(vec->items[r], vec->items[w - 1]) == 0) {
                free(vec->items[r]);
            } else {
                vec->items[w++] = vec->items[r];
            }
        }
        vec->len = w;
    }
}

bool mpsh_glob_expand_word(const char *pattern, char ***out_items, size_t *out_count) {
    if (!has_glob_meta(pattern)) {
        return false;
    }
    str_vec_t vec = {0};
    run_glob_to_vec(pattern, false, &vec);
    if (vec.len == 0) {
        svec_free(&vec);
        return false;
    }
    *out_items = vec.items;
    *out_count = vec.len;
    return true;
}

mp_obj_t mpsh_glob_eval(const char *kind, const char *pattern) {
    bool make_paths = (strchr(kind, 'p') != NULL);
    bool is_match = (strchr(kind, 'm') != NULL);
    bool is_glob = (strchr(kind, 'g') != NULL);
    bool is_regex = !is_glob && !is_match; /* default / 'r' */

    if (is_match) {
        bool dotglob = mpsh_env_get_bool(MP_QSTR_DOTGLOB, false);
        const char *start_fs = (pattern[0] == '/') ? "/" : "";
        const char *start_disp = (pattern[0] == '/') ? "/" : "";
        str_vec_t all = {0};
        walk_all_paths_for_mglob(start_fs, start_disp, dotglob, &all);
        if (all.len > 1) {
            qsort(all.items, all.len, sizeof(char *), cmp_cstr_ptr);
        }
#ifdef _WIN32
        mpsh_buf_t pat_b;
        mpsh_buf_init(&pat_b);
        size_t n_user_groups = 0;
        for (size_t k = 0; pattern[k]; k++) {
            if (pattern[k] == '\\' && pattern[k + 1]) { k++; continue; }
            if (pattern[k] == '(') n_user_groups++;
        }
        mpsh_buf_printf(&pat_b, "^(%s)$", pattern);
        mp_obj_t mod_args[1] = { MP_OBJ_NEW_QSTR(MP_QSTR_re) };
        mp_obj_t re_mod = mp_builtin___import__(1, mod_args);
        mp_obj_t comp_fn = mp_load_attr(re_mod, MP_QSTR_compile);
        mp_obj_t win_rx = mp_call_function_1(comp_fn, mp_obj_new_str_from_cstr(pat_b.data ? pat_b.data : "^()$"));
        mpsh_buf_free(&pat_b);
        mp_obj_t list = mp_obj_new_list(0, NULL);
        for (size_t i = 0; i < all.len; i++) {
            mp_obj_t mm[3];
            mp_load_method(win_rx, MP_QSTR_match, mm);
            mm[2] = mp_obj_new_str_from_cstr(all.items[i]);
            mp_obj_t mobj = mp_call_method_n_kw(1, 0, mm);
            if (mobj != mp_const_none) {
                if (n_user_groups == 0) {
                    mp_obj_t s = mp_obj_new_str_from_cstr(all.items[i]);
                    mp_obj_list_append(list, make_paths ? mpsh_path_from_str(s) : s);
                } else if (n_user_groups == 1) {
                    mp_obj_t gm[3];
                    mp_load_method(mobj, MP_QSTR_group, gm);
                    gm[2] = MP_OBJ_NEW_SMALL_INT(2);
                    mp_obj_t s = mp_call_method_n_kw(1, 0, gm);
                    mp_obj_list_append(list, (make_paths && s != mp_const_none) ? mpsh_path_from_str(s) : s);
                } else {
                    mp_obj_t *tup = m_new(mp_obj_t, n_user_groups);
                    for (size_t g = 0; g < n_user_groups; g++) {
                        mp_obj_t gm[3];
                        mp_load_method(mobj, MP_QSTR_group, gm);
                        gm[2] = MP_OBJ_NEW_SMALL_INT((mp_int_t)(g + 2));
                        tup[g] = mp_call_method_n_kw(1, 0, gm);
                    }
                    mp_obj_list_append(list, mp_obj_new_tuple(n_user_groups, tup));
                }
            }
        }
        svec_free(&all);
        return mpsh_xonsh_list_wrap(list);
#else
        mpsh_buf_t ere;
        mpsh_buf_init(&ere);
        build_anchored_ere(pattern, &ere);
        regex_t rx;
        int rc = regcomp(&rx, ere.data, REG_EXTENDED);
        mpsh_buf_free(&ere);
        if (rc != 0) {
            svec_free(&all);
            mp_raise_ValueError(MP_ERROR_TEXT("invalid match glob regex"));
        }
        /* Note: build_anchored_ere wraps outer (...) as group 1; user groups start at 2 */
        size_t n_user_groups = (rx.re_nsub >= 1) ? (rx.re_nsub - 1) : 0;
        size_t nmatch = rx.re_nsub + 1;
        regmatch_t *pm = calloc(nmatch, sizeof(regmatch_t));
        mp_obj_t list = mp_obj_new_list(0, NULL);
        for (size_t i = 0; i < all.len; i++) {
            if (regexec(&rx, all.items[i], nmatch, pm, 0) == 0) {
                if (n_user_groups == 0) {
                    mp_obj_t s = mp_obj_new_str_from_cstr(all.items[i]);
                    mp_obj_list_append(list, make_paths ? mpsh_path_from_str(s) : s);
                } else if (n_user_groups == 1) {
                    regmatch_t m = pm[2];
                    mp_obj_t s = (m.rm_so >= 0)
                        ? mp_obj_new_str(all.items[i] + m.rm_so, (size_t)(m.rm_eo - m.rm_so))
                        : mp_const_none;
                    mp_obj_list_append(list, (make_paths && s != mp_const_none) ? mpsh_path_from_str(s) : s);
                } else {
                    mp_obj_t *tup = m_new(mp_obj_t, n_user_groups);
                    for (size_t g = 0; g < n_user_groups; g++) {
                        regmatch_t m = pm[g + 2];
                        tup[g] = (m.rm_so >= 0)
                            ? mp_obj_new_str(all.items[i] + m.rm_so, (size_t)(m.rm_eo - m.rm_so))
                            : mp_const_none;
                    }
                    mp_obj_list_append(list, mp_obj_new_tuple(n_user_groups, tup));
                }
            }
        }
        free(pm);
        regfree(&rx);
        svec_free(&all);
        return mpsh_xonsh_list_wrap(list);
#endif
    }

    str_vec_t vec = {0};
    run_glob_to_vec(pattern, is_regex, &vec);
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < vec.len; i++) {
        mp_obj_t s = mp_obj_new_str_from_cstr(vec.items[i]);
        mp_obj_list_append(list, make_paths ? mpsh_path_from_str(s) : s);
    }
    svec_free(&vec);
    return mpsh_xonsh_list_wrap(list);
}

/* ==========================================================================
 * Transpiler Target Builtin Functions Registered in MicroPython Globals
 * ========================================================================== */

/* Wrapper box for @(expr) inside subprocess token specs so strings with spaces
 * aren't re-split, lists/iterables splice cleanly, and callables can act as aliases! */
typedef struct {
    mp_obj_base_t base;
    mp_obj_t val;
} mpsh_at_box_t;

static MP_DEFINE_CONST_OBJ_TYPE(
    mpsh_at_box_type,
    MP_QSTR___sh_at,
    MP_TYPE_FLAG_NONE
);

static mp_obj_t builtin_sh_at(mp_obj_t val) {
    mpsh_at_box_t *box = mp_obj_malloc(mpsh_at_box_t, &mpsh_at_box_type);
    box->val = val;
    return MP_OBJ_FROM_PTR(box);
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_at_obj, builtin_sh_at);

/* Check if an mp_obj_t is an @(expr) box and unwrap it */
bool mpsh_unwrap_at_box(mp_obj_t obj, mp_obj_t *out_val) {
    if (mp_obj_is_type(obj, &mpsh_at_box_type)) {
        *out_val = ((mpsh_at_box_t *)MP_OBJ_TO_PTR(obj))->val;
        return true;
    }
    return false;
}

static mp_obj_t builtin_sh_cap(size_t n_args, const mp_obj_t *args) {
    mp_obj_t res = mpsh_exec_subproc_spec(args[0], MPSH_SUBPROC_CAPTURE_STR);
    if (n_args > 1 && args[1] != mp_const_none && mp_obj_is_str(args[1])) {
        const char *dec = mp_obj_str_get_str(args[1]);
        size_t slen = 0;
        const char *s = mp_obj_str_get_data(res, &slen);
        return mpsh_format_captured_stdout(s, slen, dec);
    }
    return res;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(builtin_sh_cap_obj, 1, 2, builtin_sh_cap);

static mp_obj_t builtin_sh_bang(mp_obj_t spec) {
    return mpsh_exec_subproc_spec(spec, MPSH_SUBPROC_CAPTURE_OBJ);
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_bang_obj, builtin_sh_bang);

static mp_obj_t builtin_sh_hcap(mp_obj_t spec) {
    return mpsh_exec_subproc_spec(spec, MPSH_SUBPROC_HIDDEN_OBJ);
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_hcap_obj, builtin_sh_hcap);

static mp_obj_t builtin_sh_uncap(mp_obj_t spec) {
    return mpsh_exec_subproc_spec(spec, MPSH_SUBPROC_UNCAPTURED);
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_uncap_obj, builtin_sh_uncap);

static mp_obj_t builtin_sh_inj(mp_obj_t spec) {
    return mpsh_exec_subproc_spec(spec, MPSH_SUBPROC_INJECT);
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_inj_obj, builtin_sh_inj);

static int g_last_sh_exec_rc = 0;

void mpsh_reset_sh_exec_rc(void) {
    g_last_sh_exec_rc = 0;
}

int mpsh_get_sh_exec_rc(void) {
    return g_last_sh_exec_rc;
}

static mp_obj_t builtin_sh_exec(mp_obj_t spec) {
    mp_obj_t res = mpsh_exec_subproc_spec(spec, MPSH_SUBPROC_STATEMENT);
    mpsh_session_obj_t *sess = MP_OBJ_TO_PTR(MP_STATE_PORT(mpsh_session_root));
    if (sess && sess->lastcmd != mp_const_none && mp_obj_is_type(sess->lastcmd, &mpsh_cmd_pipeline_type)) {
        mpsh_cmd_pipeline_obj_t *cp = MP_OBJ_TO_PTR(sess->lastcmd);
        g_last_sh_exec_rc = cp->returncode;
    }
    return res;
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_exec_obj, builtin_sh_exec);

static mp_obj_t builtin_sh_glob(mp_obj_t kind_in, mp_obj_t pat_in) {
    return mpsh_glob_eval(mp_obj_str_get_str(kind_in), mp_obj_str_get_str(pat_in));
}
static MP_DEFINE_CONST_FUN_OBJ_2(builtin_sh_glob_obj, builtin_sh_glob);

static mp_obj_t builtin_sh_path(mp_obj_t s_in) {
    return mpsh_path_from_str(s_in);
}
static MP_DEFINE_CONST_FUN_OBJ_1(builtin_sh_path_obj, builtin_sh_path);

static mp_obj_t builtin_sh_help(mp_obj_t target, mp_obj_t label) {
    const char *lbl = mp_obj_str_get_str(label);
    printf("Type:        %s\n", mp_obj_get_type_str(target));
    printf("Name:        %s\n", lbl);
    printf("String form: ");
    mp_obj_print_helper(&mp_plat_print, target, PRINT_REPR);
    printf("\n");
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(builtin_sh_help_obj, builtin_sh_help);

static mp_obj_t builtin_sh_setenv(mp_obj_t key, mp_obj_t val) {
    mpsh_env_obj_t *env = MP_OBJ_TO_PTR(mpsh_get_env_obj());
    env_set_item_internal(env, key, val);
    return val;
}
static MP_DEFINE_CONST_FUN_OBJ_2(builtin_sh_setenv_obj, builtin_sh_setenv);

static mp_obj_t builtin_sh_envstr(mp_obj_t key_in, mp_obj_t def_in) {
    size_t klen = 0;
    const char *kstr = mp_obj_str_get_data(key_in, &klen);
    mpsh_buf_t b;
    mpsh_buf_init(&b);
    if (!mpsh_env_lookup_cstr(kstr, klen, &b)) {
        mpsh_buf_free(&b);
        return def_in;
    }
    mp_obj_t res = mp_obj_new_str(b.data ? b.data : "", b.len);
    mpsh_buf_free(&b);
    return res;
}
static MP_DEFINE_CONST_FUN_OBJ_2(builtin_sh_envstr_obj, builtin_sh_envstr);

/* ==========================================================================
 * Runtime Initialization
 * ========================================================================== */

void mpsh_rt_init(int argc, char **argv, int arg_start) {
    /* Create @.env populated from OS environ */
    mpsh_env_obj_t *env = mp_obj_malloc(mpsh_env_obj_t, &mpsh_env_type);
    env->dict = mp_obj_new_dict(0);
    if (environ) {
        for (char **e = environ; *e; e++) {
            const char *eq = strchr(*e, '=');
            if (!eq) {
                continue;
            }
            size_t klen = (size_t)(eq - *e);
            const char *vstr = eq + 1;
            mp_obj_t kobj = mp_obj_new_str(*e, klen);
            mp_obj_t vobj = is_path_var_name(*e, klen)
                ? split_colon_to_list(vstr)
                : mp_obj_new_str_from_cstr(vstr);
            mp_obj_dict_store(env->dict, kobj, vobj);
        }
    }

    /* Ensure $PWD is accurate */
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
        mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_PWD), mp_obj_new_str_from_cstr(cwd));
    }

    /* Default Xonsh control variables */
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_DOTGLOB), mp_const_false);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_GLOB_SORTED), mp_const_true);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_AUTO_PUSHD), mp_const_false);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_UPDATE_OS_ENVIRON), mp_const_false);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_RAISE_SUBPROC_ERROR), mp_const_false);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_XONSH_SUBPROC_RAISE_ERROR), mp_const_false);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_XONSH_CAPTURE_ALWAYS), mp_const_false);
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_XONSH_SUBPROC_TRACE), mp_const_false);

    /* Populate $ARGS and $ARG0, $ARG1, ... */
    mp_obj_t args_list = mp_obj_new_list(0, NULL);
    for (int i = arg_start; i < argc; i++) {
        mp_obj_t s = mp_obj_new_str_from_cstr(argv[i]);
        mp_obj_list_append(args_list, s);
        char arg_key[32];
        snprintf(arg_key, sizeof(arg_key), "ARG%d", i - arg_start);
        mp_obj_dict_store(env->dict, mp_obj_new_str_from_cstr(arg_key), s);
    }
    mp_obj_dict_store(env->dict, MP_OBJ_NEW_QSTR(MP_QSTR_ARGS), args_list);

    /* Create Aliases */
    mpsh_aliases_obj_t *aliases = mp_obj_malloc(mpsh_aliases_obj_t, &mpsh_aliases_type);
    aliases->dict = mp_obj_new_dict(0);

    /* Create XonshSession (@ / __xonsh__) */
    mpsh_session_obj_t *session = mp_obj_malloc(mpsh_session_obj_t, &mpsh_session_type);
    session->env = MP_OBJ_FROM_PTR(env);
    session->aliases = MP_OBJ_FROM_PTR(aliases);
    session->lastcmd = mp_const_none;
    MP_STATE_PORT(mpsh_session_root) = MP_OBJ_FROM_PTR(session);

    /* Register globals in MicroPython VM */
    mp_store_global(MP_QSTR___xonsh__, MP_OBJ_FROM_PTR(session));
    mp_store_global(MP_QSTR_aliases, MP_OBJ_FROM_PTR(aliases));
    mp_store_global(MP_QSTR___sh_at, MP_OBJ_FROM_PTR(&builtin_sh_at_obj));
    mp_store_global(MP_QSTR___sh_cap, MP_OBJ_FROM_PTR(&builtin_sh_cap_obj));
    mp_store_global(MP_QSTR___sh_bang, MP_OBJ_FROM_PTR(&builtin_sh_bang_obj));
    mp_store_global(MP_QSTR___sh_hcap, MP_OBJ_FROM_PTR(&builtin_sh_hcap_obj));
    mp_store_global(MP_QSTR___sh_uncap, MP_OBJ_FROM_PTR(&builtin_sh_uncap_obj));
    mp_store_global(MP_QSTR___sh_inj, MP_OBJ_FROM_PTR(&builtin_sh_inj_obj));
    mp_store_global(MP_QSTR___sh_exec, MP_OBJ_FROM_PTR(&builtin_sh_exec_obj));
    mp_store_global(MP_QSTR___sh_glob, MP_OBJ_FROM_PTR(&builtin_sh_glob_obj));
    mp_store_global(MP_QSTR___sh_path, MP_OBJ_FROM_PTR(&builtin_sh_path_obj));
    mp_store_global(MP_QSTR___sh_help, MP_OBJ_FROM_PTR(&builtin_sh_help_obj));
    mp_store_global(MP_QSTR___sh_setenv, MP_OBJ_FROM_PTR(&builtin_sh_setenv_obj));
    mp_store_global(MP_QSTR___sh_envstr, MP_OBJ_FROM_PTR(&builtin_sh_envstr_obj));
}
