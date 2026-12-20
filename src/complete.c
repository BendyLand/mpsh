#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "py/objmodule.h"
#include "mpsh.h"

/* ==========================================================================
 * Completion List Management, Deduplication & Sorting
 * ========================================================================== */

static void comp_init(mpsh_completions_t *c, size_t replace_start) {
    c->replace_start = replace_start;
    c->items = NULL;
    c->count = 0;
    c->cap = 0;
}

void mpsh_completions_free(mpsh_completions_t *c) {
    for (size_t i = 0; i < c->count; i++) {
        free(c->items[i].replacement);
        free(c->items[i].display);
    }
    free(c->items);
    c->items = NULL;
    c->count = c->cap = 0;
}

static void comp_add(mpsh_completions_t *c, const char *replacement, const char *display,
                     bool is_dir, char append_char) {
    if (c->count + 1 > c->cap) {
        c->cap = c->cap ? c->cap * 2 : 32;
        c->items = realloc(c->items, c->cap * sizeof(mpsh_comp_item_t));
    }
    c->items[c->count].replacement = strdup(replacement);
    c->items[c->count].display = strdup(display ? display : replacement);
    c->items[c->count].is_dir = is_dir;
    c->items[c->count].append_char = append_char;
    c->count++;
}

static int cmp_comp_item(const void *a, const void *b) {
    const mpsh_comp_item_t *ia = a;
    const mpsh_comp_item_t *ib = b;
    int d = strcmp(ia->display, ib->display);
    if (d != 0) {
        return d;
    }
    return strcmp(ia->replacement, ib->replacement);
}

static void comp_sort_and_dedup(mpsh_completions_t *c) {
    if (c->count <= 1) {
        return;
    }
    qsort(c->items, c->count, sizeof(mpsh_comp_item_t), cmp_comp_item);
    size_t w = 1;
    for (size_t r = 1; r < c->count; r++) {
        if (strcmp(c->items[r].replacement, c->items[w - 1].replacement) == 0) {
            /* Keep directory flag if either had it */
            if (c->items[r].is_dir) {
                c->items[w - 1].is_dir = true;
            }
            free(c->items[r].replacement);
            free(c->items[r].display);
        } else {
            c->items[w++] = c->items[r];
        }
    }
    c->count = w;
}

static inline bool is_id_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static inline bool is_id_cont(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool starts_with(const char *str, const char *prefix, size_t prefix_len) {
    return strncmp(str, prefix, prefix_len) == 0;
}

/* ==========================================================================
 * File & Directory Path Completer (supports ~/, ~user/, $VAR/, quotes, spaces, dirs_only)
 * ========================================================================== */

static bool str_needs_quoting(const char *s) {
    for (; *s; s++) {
        if (*s == ' ' || *s == '\t' || *s == ';' || *s == '&' || *s == '|' ||
            *s == '(' || *s == ')' || *s == '\'' || *s == '"') {
            return true;
        }
    }
    return false;
}

static void format_completed_path(const char *user_dir_prefix, const char *entry_name,
                                  bool is_dir, char quote_char, mpsh_buf_t *out_rep, char *out_append) {
    mpsh_buf_clear(out_rep);
    mpsh_buf_t raw_full;
    mpsh_buf_init(&raw_full);
    mpsh_buf_puts(&raw_full, user_dir_prefix);
    mpsh_buf_puts(&raw_full, entry_name);
    if (is_dir) {
        mpsh_buf_push(&raw_full, '/');
    }

    const char *full = raw_full.data ? raw_full.data : "";
    if (quote_char != '\0') {
        /* User already typed an opening quote (' or ") */
        mpsh_buf_push(out_rep, quote_char);
        for (size_t i = 0; full[i]; i++) {
            if (full[i] == quote_char || (quote_char == '"' && full[i] == '\\')) {
                mpsh_buf_push(out_rep, '\\');
            }
            mpsh_buf_push(out_rep, full[i]);
        }
        if (is_dir) {
            *out_append = '\0';
        } else {
            mpsh_buf_push(out_rep, quote_char);
            *out_append = ' ';
        }
    } else if (str_needs_quoting(entry_name)) {
        /* Wrap path in double quotes so it works in both pure shell and hybrid Python! */
        mpsh_buf_push(out_rep, '"');
        for (size_t i = 0; full[i]; i++) {
            if (full[i] == '"' || full[i] == '\\') {
                mpsh_buf_push(out_rep, '\\');
            }
            mpsh_buf_push(out_rep, full[i]);
        }
        if (is_dir) {
            *out_append = '\0';
        } else {
            mpsh_buf_push(out_rep, '"');
            *out_append = ' ';
        }
    } else {
        mpsh_buf_puts(out_rep, full);
        *out_append = is_dir ? '\0' : ' ';
    }
    mpsh_buf_free(&raw_full);
}

static void complete_paths_in_dir(const char *fs_dir, const char *user_dir_prefix,
                                  const char *base_prefix, size_t base_prefix_len,
                                  bool dirs_only, bool exec_only, char quote_char,
                                  mpsh_completions_t *out) {
    DIR *d = opendir((fs_dir && fs_dir[0]) ? fs_dir : ".");
    if (!d) {
        return;
    }
    bool show_hidden = (base_prefix_len > 0 && base_prefix[0] == '.') ||
                       mpsh_env_get_bool(MP_QSTR_DOTGLOB, false);

    mpsh_buf_t rep, disp;
    mpsh_buf_init(&rep);
    mpsh_buf_init(&disp);

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        if (!show_hidden && name[0] == '.') {
            continue;
        }
        if (!starts_with(name, base_prefix, base_prefix_len)) {
            continue;
        }

        char full_fs[PATH_MAX];
        if (!fs_dir || fs_dir[0] == '\0' || strcmp(fs_dir, ".") == 0) {
            snprintf(full_fs, sizeof(full_fs), "%s", name);
        } else if (strcmp(fs_dir, "/") == 0) {
            snprintf(full_fs, sizeof(full_fs), "/%s", name);
        } else {
            snprintf(full_fs, sizeof(full_fs), "%s/%s", fs_dir, name);
        }

        struct stat st;
        if (stat(full_fs, &st) != 0) {
            /* Broken symlink: still allow via lstat unless dirs_only / exec_only */
            if (dirs_only || exec_only || lstat(full_fs, &st) != 0) {
                continue;
            }
        }
        bool is_dir = S_ISDIR(st.st_mode);
        if (dirs_only && !is_dir) {
            continue;
        }
        if (exec_only && !is_dir && access(full_fs, X_OK) != 0) {
            continue;
        }

        char append_ch = ' ';
        format_completed_path(user_dir_prefix, name, is_dir, quote_char, &rep, &append_ch);

        mpsh_buf_clear(&disp);
        mpsh_buf_puts(&disp, name);
        if (is_dir) {
            mpsh_buf_push(&disp, '/');
        }
        comp_add(out, rep.data ? rep.data : "", disp.data ? disp.data : "", is_dir, append_ch);
    }

    mpsh_buf_free(&rep);
    mpsh_buf_free(&disp);
    closedir(d);
}

static void complete_filepath_token(const char *raw_tok, size_t raw_len,
                                    bool dirs_only, bool exec_only, bool check_cdpath,
                                    mpsh_completions_t *out) {
    char quote_char = '\0';
    const char *tok = raw_tok;
    size_t tlen = raw_len;
    if (tlen > 0 && (tok[0] == '\'' || tok[0] == '"')) {
        quote_char = tok[0];
        tok++;
        tlen--;
    }

    /* Unescape any `\ ` in unquoted input token */
    mpsh_buf_t clean;
    mpsh_buf_init(&clean);
    for (size_t i = 0; i < tlen; i++) {
        if (quote_char == '\0' && tok[i] == '\\' && i + 1 < tlen) {
            i++;
        }
        mpsh_buf_push(&clean, tok[i]);
    }
    const char *ctok = clean.data ? clean.data : "";
    size_t clen = clean.len;

    /* Handle `~user` prefix before first `/` (`~b<Tab>` -> `~blandlogic/`) */
    if (clen >= 1 && ctok[0] == '~' && memchr(ctok, '/', clen) == NULL) {
        if (clen == 1) {
            /* Bare `~` + Tab -> `~/`! */
            comp_add(out, "~/", "~/", true, '\0');
            mpsh_buf_free(&clean);
            return;
        }
#ifndef _WIN32
        const char *upref = ctok + 1;
        size_t ulen = clen - 1;
        setpwent();
        struct passwd *pw;
        while ((pw = getpwent()) != NULL) {
            if (pw->pw_name && starts_with(pw->pw_name, upref, ulen)) {
                mpsh_buf_t urep;
                mpsh_buf_init(&urep);
                mpsh_buf_printf(&urep, "~%s/", pw->pw_name);
                comp_add(out, urep.data, urep.data, true, '\0');
                mpsh_buf_free(&urep);
            }
        }
        endpwent();
#endif
        mpsh_buf_free(&clean);
        return;
    }

    /* Split ctok into `user_dir_prefix` (everything up to and including last '/') and `base_prefix` */
    const char *last_slash = NULL;
    for (size_t i = 0; i < clen; i++) {
        if (ctok[i] == '/') {
            last_slash = ctok + i;
        }
    }

    char *user_dir_prefix = NULL;
    const char *base_prefix = ctok;
    size_t base_prefix_len = clen;
    if (last_slash) {
        size_t dplen = (size_t)(last_slash - ctok) + 1;
        user_dir_prefix = strndup(ctok, dplen);
        base_prefix = last_slash + 1;
        base_prefix_len = clen - dplen;
    } else {
        user_dir_prefix = strdup("");
    }

    /* Resolve `user_dir_prefix` to filesystem directory `fs_dir` (expanding `~` and leading `$VAR`) */
    mpsh_buf_t fs_dir;
    mpsh_buf_init(&fs_dir);
    if (user_dir_prefix[0] == '~') {
        mpsh_expand_tilde(user_dir_prefix, &fs_dir);
    } else if (user_dir_prefix[0] == '$') {
        const char *sl = strchr(user_dir_prefix, '/');
        size_t vlen = sl ? (size_t)(sl - (user_dir_prefix + 1)) : strlen(user_dir_prefix + 1);
        if (mpsh_env_lookup_cstr(user_dir_prefix + 1, vlen, &fs_dir) && sl) {
            mpsh_buf_puts(&fs_dir, sl);
        } else {
            mpsh_buf_puts(&fs_dir, user_dir_prefix);
        }
    } else {
        mpsh_buf_puts(&fs_dir, user_dir_prefix);
    }
    /* Strip trailing slash from fs_dir except root "/" */
    while (fs_dir.len > 1 && fs_dir.data[fs_dir.len - 1] == '/') {
        fs_dir.data[--fs_dir.len] = '\0';
    }

    complete_paths_in_dir(fs_dir.data ? fs_dir.data : "", user_dir_prefix,
                          base_prefix, base_prefix_len,
                          dirs_only, exec_only, quote_char, out);

    /* If completing `cd` with a relative bare prefix and $CDPATH is set, include $CDPATH matches */
    if (check_cdpath && last_slash == NULL && quote_char == '\0') {
        mpsh_buf_t cdpath_val;
        mpsh_buf_init(&cdpath_val);
        if (mpsh_env_lookup_cstr("CDPATH", 6, &cdpath_val) && cdpath_val.len > 0) {
            const char *p = cdpath_val.data;
            while (*p) {
                const char *sep = strchr(p, MPSH_PATH_SEP);
                size_t elen = sep ? (size_t)(sep - p) : strlen(p);
                if (elen > 0) {
                    char *raw_entry = strndup(p, elen);
                    mpsh_buf_t exp_entry;
                    mpsh_buf_init(&exp_entry);
                    mpsh_expand_tilde(raw_entry, &exp_entry);
                    free(raw_entry);
                    complete_paths_in_dir(exp_entry.data ? exp_entry.data : "", "",
                                          base_prefix, base_prefix_len,
                                          true, false, '\0', out);
                    mpsh_buf_free(&exp_entry);
                }
                if (!sep) break;
                p = sep + 1;
            }
        }
        mpsh_buf_free(&cdpath_val);
    }

    mpsh_buf_free(&fs_dir);
    free(user_dir_prefix);
    mpsh_buf_free(&clean);
}

/* ==========================================================================
 * Environment Variable, Command, Python Scope & Attribute Completers
 * ========================================================================== */

static void complete_env_vars(const char *prefix, size_t prefix_len,
                              const char *wrap_open, const char *wrap_close,
                              mpsh_completions_t *out) {
    mp_obj_t env_obj = mpsh_get_env_obj();
    mp_obj_t keys_m[2];
    mp_load_method(env_obj, MP_QSTR_keys, keys_m);
    mp_obj_t keys_iter_src = mp_call_method_n_kw(0, 0, keys_m);

    mp_obj_iter_buf_t iter_buf;
    mp_obj_t iter = mp_getiter(keys_iter_src, &iter_buf);
    mp_obj_t item;
    mpsh_buf_t rep, disp;
    mpsh_buf_init(&rep);
    mpsh_buf_init(&disp);

    while ((item = mp_iternext(iter)) != MP_OBJ_STOP_ITERATION) {
        if (!mp_obj_is_str(item)) continue;
        const char *k = mp_obj_str_get_str(item);
        if (starts_with(k, prefix, prefix_len)) {
            mpsh_buf_clear(&rep);
            mpsh_buf_printf(&rep, "%s%s%s", wrap_open, k, wrap_close);
            mpsh_buf_clear(&disp);
            mpsh_buf_printf(&disp, "$%s", k);
            comp_add(out, rep.data, disp.data, false, '\0');
        }
    }
    mpsh_buf_free(&rep);
    mpsh_buf_free(&disp);
}

static void complete_python_names(const char *prefix, size_t prefix_len, mpsh_completions_t *out) {
    bool show_dunder = (prefix_len >= 2 && prefix[0] == '_' && prefix[1] == '_');

    /* 1. Python keywords */
    static const char *const py_kws[] = {
        "False", "None", "True", "and", "as", "assert", "async", "await",
        "break", "class", "continue", "def", "del", "elif", "else", "except",
        "finally", "for", "from", "global", "if", "import", "in", "is",
        "lambda", "nonlocal", "not", "or", "pass", "raise", "return",
        "try", "while", "with", "yield", NULL
    };
    for (size_t i = 0; py_kws[i]; i++) {
        if (starts_with(py_kws[i], prefix, prefix_len)) {
            comp_add(out, py_kws[i], py_kws[i], false, ' ');
        }
    }

    /* 2. Locals, Globals, and Python Builtins */
    mp_map_t *maps[3] = {
        mp_locals_get() ? &mp_locals_get()->map : NULL,
        mp_globals_get() ? &mp_globals_get()->map : NULL,
        (mp_map_t *)&mp_module_builtins_globals.map
    };
    for (int m = 0; m < 3; m++) {
        if (!maps[m]) continue;
        if (m == 1 && maps[1] == maps[0]) continue;
        for (size_t i = 0; i < maps[m]->alloc; i++) {
            if (!mp_map_slot_is_filled(maps[m], i)) continue;
            mp_obj_t k = maps[m]->table[i].key;
            if (!mp_obj_is_qstr(k)) continue;
            const char *name = qstr_str(MP_OBJ_QSTR_VALUE(k));
            if (!show_dunder && starts_with(name, "__", 2)) {
                continue;
            }
            if (starts_with(name, prefix, prefix_len)) {
                comp_add(out, name, name, false, '\0');
            }
        }
    }
}

static void complete_shell_commands(const char *prefix, size_t prefix_len,
                                    bool include_python, mpsh_completions_t *out) {
    /* 1. Shell builtins */
    static const char *const builtins[] = {
        "cd", "pushd", "popd", "dirs", "jobs", "fg", "bg",
        "export", "unset", "exit", "showcmd", "which", "history",
        "source-bash", "source_bash", "source", NULL
    };
    for (size_t i = 0; builtins[i]; i++) {
        if (starts_with(builtins[i], prefix, prefix_len)) {
            comp_add(out, builtins[i], builtins[i], false, ' ');
        }
    }

    /* 2. Aliases (including all source-bash aliases & functions!) */
    mp_obj_t aliases_obj = mpsh_get_aliases_obj();
    mp_obj_t keys_m[2];
    mp_load_method(aliases_obj, MP_QSTR_keys, keys_m);
    mp_obj_t keys_src = mp_call_method_n_kw(0, 0, keys_m);
    mp_obj_iter_buf_t iter_buf;
    mp_obj_t iter = mp_getiter(keys_src, &iter_buf);
    mp_obj_t item;
    while ((item = mp_iternext(iter)) != MP_OBJ_STOP_ITERATION) {
        if (!mp_obj_is_str(item)) continue;
        const char *aname = mp_obj_str_get_str(item);
        if (starts_with(aname, prefix, prefix_len)) {
            comp_add(out, aname, aname, false, ' ');
        }
    }

    /* 3. Executables across all directories in $PATH */
    mp_obj_t env_obj = mpsh_get_env_obj();
    mp_obj_t get_m[4];
    mp_load_method(env_obj, MP_QSTR_get, get_m);
    get_m[2] = MP_OBJ_NEW_QSTR(MP_QSTR_PATH);
    get_m[3] = mp_const_none;
    mp_obj_t path_val = mp_call_method_n_kw(2, 0, get_m);
    if (mp_obj_is_type(path_val, &mp_type_list) || mp_obj_is_type(path_val, &mp_type_tuple)) {
        size_t plen = 0;
        mp_obj_t *pitems = NULL;
        mp_obj_get_array(path_val, &plen, &pitems);
        for (size_t i = 0; i < plen; i++) {
            if (!mp_obj_is_str(pitems[i])) continue;
            mpsh_buf_t dpath;
            mpsh_buf_init(&dpath);
            mpsh_expand_tilde(mp_obj_str_get_str(pitems[i]), &dpath);
            DIR *d = opendir((dpath.data && dpath.len > 0) ? dpath.data : ".");
            if (d) {
                struct dirent *de;
                while ((de = readdir(d)) != NULL) {
                    const char *ename = de->d_name;
                    if (ename[0] == '.' || !starts_with(ename, prefix, prefix_len)) {
                        continue;
                    }
                    char full[PATH_MAX];
                    snprintf(full, sizeof(full), "%s/%s",
                             (dpath.data && dpath.len > 0) ? dpath.data : ".", ename);
                    struct stat st;
                    if (stat(full, &st) == 0 && !S_ISDIR(st.st_mode) && access(full, X_OK) == 0) {
                        comp_add(out, ename, ename, false, ' ');
                    }
                }
                closedir(d);
            }
            mpsh_buf_free(&dpath);
        }
    }

    /* 4. Python globals / builtins / keywords if at top-level hybrid statement start */
    if (include_python) {
        complete_python_names(prefix, prefix_len, out);
    }
}

/* Safely resolve dotted base expression like `@`, `@.env`, `os`, `os.path` to mp_obj_t without side effects */
static mp_obj_t resolve_dotted_base_obj(const char *expr, size_t expr_len) {
    if (expr_len == 0) {
        return MP_OBJ_NULL;
    }
    mp_obj_t cur = MP_OBJ_NULL;
    size_t pos = 0;

    if (expr[0] == '@') {
        cur = mpsh_get_xonsh_obj();
        pos = 1;
        if (pos < expr_len && expr[pos] == '.') {
            pos++;
        } else if (pos < expr_len) {
            return MP_OBJ_NULL;
        }
    } else {
        size_t id_end = 0;
        while (id_end < expr_len && is_id_cont(expr[id_end])) {
            id_end++;
        }
        if (id_end == 0) {
            return MP_OBJ_NULL;
        }
        qstr q = qstr_find_strn(expr, id_end);
        if (q == MP_QSTRnull) {
            return MP_OBJ_NULL;
        }
        mp_obj_t qobj = MP_OBJ_NEW_QSTR(q);
        mp_map_elem_t *el = NULL;
        if (mp_locals_get()) {
            el = mp_map_lookup(&mp_locals_get()->map, qobj, MP_MAP_LOOKUP);
        }
        if (!el && mp_globals_get()) {
            el = mp_map_lookup(&mp_globals_get()->map, qobj, MP_MAP_LOOKUP);
        }
        if (!el) {
            el = mp_map_lookup((mp_map_t *)&mp_module_builtins_globals.map, qobj, MP_MAP_LOOKUP);
        }
        if (!el) {
            return MP_OBJ_NULL;
        }
        cur = el->value;
        pos = id_end;
        if (pos < expr_len) {
            if (expr[pos] != '.') return MP_OBJ_NULL;
            pos++;
        }
    }

    while (pos < expr_len && cur != MP_OBJ_NULL) {
        size_t as = pos;
        while (pos < expr_len && is_id_cont(expr[pos])) {
            pos++;
        }
        if (pos == as) {
            return MP_OBJ_NULL;
        }
        qstr aq = qstr_find_strn(expr + as, pos - as);
        if (aq == MP_QSTRnull) {
            return MP_OBJ_NULL;
        }
        nlr_buf_t nlr;
        if (nlr_push(&nlr) == 0) {
            cur = mp_load_attr(cur, aq);
            nlr_pop();
        } else {
            return MP_OBJ_NULL;
        }
        if (pos < expr_len) {
            if (expr[pos] != '.') return MP_OBJ_NULL;
            pos++;
        }
    }
    return cur;
}

static bool try_complete_python_attr(const char *tok, size_t tok_len, mpsh_completions_t *out) {
    /* Never treat `./` or `../` as Python attribute lookup */
    if (tok_len == 0 || tok[0] == '.' || tok[0] == '/' || tok[0] == '~') {
        return false;
    }
    const char *last_dot = NULL;
    for (size_t i = 0; i < tok_len; i++) {
        if (tok[i] == '/') return false;
        if (tok[i] == '.') last_dot = tok + i;
    }
    if (!last_dot) {
        return false;
    }

    size_t base_len = (size_t)(last_dot - tok);
    const char *attr_pref = last_dot + 1;
    size_t attr_pref_len = tok_len - base_len - 1;
    for (size_t i = 0; i < attr_pref_len; i++) {
        if (!is_id_cont(attr_pref[i])) return false;
    }

    mp_obj_t obj = resolve_dotted_base_obj(tok, base_len);
    if (obj == MP_OBJ_NULL) {
        return false;
    }

    bool show_dunder = (attr_pref_len >= 2 && attr_pref[0] == '_' && attr_pref[1] == '_');
    mpsh_buf_t rep;
    mpsh_buf_init(&rep);

    /* Add dynamic properties on mpsh custom types that don't live in locals_dict */
    if (obj == mpsh_get_xonsh_obj()) {
        static const char *const sess_attrs[] = { "env", "aliases", "imp", "lastcmd", NULL };
        for (size_t i = 0; sess_attrs[i]; i++) {
            if (starts_with(sess_attrs[i], attr_pref, attr_pref_len)) {
                mpsh_buf_clear(&rep);
                mpsh_buf_append(&rep, tok, base_len + 1);
                mpsh_buf_puts(&rep, sess_attrs[i]);
                comp_add(out, rep.data, sess_attrs[i], false, '\0');
            }
        }
    } else if (obj == mpsh_get_env_obj()) {
        static const char *const env_attrs[] = { "keys", "values", "items", "clear", NULL };
        for (size_t i = 0; env_attrs[i]; i++) {
            if (starts_with(env_attrs[i], attr_pref, attr_pref_len)) {
                mpsh_buf_clear(&rep);
                mpsh_buf_append(&rep, tok, base_len + 1);
                mpsh_buf_puts(&rep, env_attrs[i]);
                comp_add(out, rep.data, env_attrs[i], false, '\0');
            }
        }
    } else if (mp_obj_is_type(obj, &mpsh_posix_path_type)) {
        static const char *const p_attrs[] = { "name", "stem", "suffix", "parent", NULL };
        for (size_t i = 0; p_attrs[i]; i++) {
            if (starts_with(p_attrs[i], attr_pref, attr_pref_len)) {
                mpsh_buf_clear(&rep);
                mpsh_buf_append(&rep, tok, base_len + 1);
                mpsh_buf_puts(&rep, p_attrs[i]);
                comp_add(out, rep.data, p_attrs[i], false, '\0');
            }
        }
    } else if (mp_obj_is_type(obj, &mpsh_cmd_pipeline_type)) {
        static const char *const cp_attrs[] = {
            "out", "output", "err", "errors", "raw_out", "raw_err", "rtn", "returncode", "pid", "args", NULL
        };
        for (size_t i = 0; cp_attrs[i]; i++) {
            if (starts_with(cp_attrs[i], attr_pref, attr_pref_len)) {
                mpsh_buf_clear(&rep);
                mpsh_buf_append(&rep, tok, base_len + 1);
                mpsh_buf_puts(&rep, cp_attrs[i]);
                comp_add(out, rep.data, cp_attrs[i], false, '\0');
            }
        }
    }

    /* Enumerate dir(obj) safely */
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        mp_obj_t dir_list = mp_call_function_1(MP_OBJ_FROM_PTR(&mp_builtin_dir_obj), obj);
        size_t dlen = 0;
        mp_obj_t *ditems = NULL;
        mp_obj_get_array(dir_list, &dlen, &ditems);
        for (size_t i = 0; i < dlen; i++) {
            const char *aname = NULL;
            if (mp_obj_is_qstr(ditems[i])) {
                aname = qstr_str(MP_OBJ_QSTR_VALUE(ditems[i]));
            } else if (mp_obj_is_str(ditems[i])) {
                aname = mp_obj_str_get_str(ditems[i]);
            }
            if (!aname) continue;
            if (!show_dunder && starts_with(aname, "__", 2)) continue;
            if (starts_with(aname, attr_pref, attr_pref_len)) {
                mpsh_buf_clear(&rep);
                mpsh_buf_append(&rep, tok, base_len + 1);
                mpsh_buf_puts(&rep, aname);
                comp_add(out, rep.data, aname, false, '\0');
            }
        }
        nlr_pop();
    }

    mpsh_buf_free(&rep);
    return true;
}

static void complete_import_modules(const char *prefix, size_t prefix_len, mpsh_completions_t *out) {
    /* Builtin compiled-in MicroPython modules */
    const mp_map_t *maps[2] = {
        &mp_builtin_module_map,
        #if MICROPY_HAVE_REGISTERED_EXTENSIBLE_MODULES
        &mp_builtin_extensible_module_map,
        #else
        NULL,
        #endif
    };
    for (int m = 0; m < 2; m++) {
        const mp_map_t *bmap = maps[m];
        if (!bmap) continue;
        for (size_t i = 0; i < bmap->alloc; i++) {
            if (!mp_map_slot_is_filled(bmap, i)) continue;
            mp_obj_t k = bmap->table[i].key;
            if (!mp_obj_is_qstr(k)) continue;
            const char *mname = qstr_str(MP_OBJ_QSTR_VALUE(k));
            if (mname[0] == '_' && (prefix_len == 0 || prefix[0] != '_')) continue;
            if (starts_with(mname, prefix, prefix_len)) {
                comp_add(out, mname, mname, false, ' ');
            }
        }
    }
    /* Local .py files in current directory */
    DIR *d = opendir(".");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            size_t nl = strlen(de->d_name);
            if (nl > 3 && strcmp(de->d_name + nl - 3, ".py") == 0 && de->d_name[0] != '.') {
                char *stem = strndup(de->d_name, nl - 3);
                if (starts_with(stem, prefix, prefix_len)) {
                    comp_add(out, stem, stem, false, ' ');
                }
                free(stem);
            }
        }
        closedir(d);
    }
}

/* ==========================================================================
 * Context Analyzer & Top-Level Dispatcher
 * ========================================================================== */

static bool is_token_boundary(const char *line, size_t pos, char in_quote) {
    if (in_quote != '\0') {
        return false;
    }
    char c = line[pos];
    /* Escaped space `\ ` is NOT a token boundary */
    if ((c == ' ' || c == '\t') && pos > 0 && line[pos - 1] == '\\') {
        return false;
    }
    return (c == ' ' || c == '\t' || c == ';' || c == '|' || c == '&' ||
            c == '(' || c == ')' || c == '[' || c == ']' || c == ',' ||
            c == '<' || c == '>' || c == '=' || c == ':');
}

void mpsh_complete_line(const char *line, size_t cursor_pos, bool is_continuation, mpsh_completions_t *out) {
    comp_init(out, cursor_pos);

    /* Check if line up to cursor is only whitespace */
    bool only_ws = true;
    for (size_t i = 0; i < cursor_pos; i++) {
        if (line[i] != ' ' && line[i] != '\t') {
            only_ws = false;
            break;
        }
    }
    if (only_ws) {
        if (is_continuation) {
            /* Inside multi-line block, leading Tab snaps to next 4-space tab stop */
            size_t step = 4 - (cursor_pos % 4);
            char spaces[5] = "    ";
            spaces[step] = '\0';
            out->replace_start = cursor_pos;
            comp_add(out, spaces, spaces, false, '\0');
        }
        return;
    }

    /* Scan forward 0..cursor_pos tracking quotes and active subproc/python opener stack */
    char in_quote = '\0';
    size_t tok_start = 0;
    size_t stage_start = 0;
    bool in_py_call_parens = false;
    int paren_depth = 0;
    bool top_is_subproc_open = false;

    for (size_t i = 0; i < cursor_pos; i++) {
        char c = line[i];
        if (in_quote != '\0') {
            if (c == '\\' && i + 1 < cursor_pos) {
                i++;
                continue;
            }
            if (c == in_quote) {
                in_quote = '\0';
            }
            continue;
        }
        if (c == '\'' || c == '"') {
            in_quote = c;
            continue;
        }
        if (c == '\\' && i + 1 < cursor_pos) {
            i++;
            continue;
        }

        /* Track subprocess openers $(, !(, @$(, $[, ![ vs Python @( or func( */
        if ((c == '(' || c == '[') && i > 0 && (line[i - 1] == '$' || line[i - 1] == '!')) {
            paren_depth++;
            top_is_subproc_open = true;
            in_py_call_parens = false;
            stage_start = i + 1;
            tok_start = i + 1;
            continue;
        }
        if (c == '(' && i > 0 && line[i - 1] == '@') {
            paren_depth++;
            top_is_subproc_open = false;
            in_py_call_parens = true;
            tok_start = i + 1;
            continue;
        }
        if (c == '(') {
            paren_depth++;
            if (!top_is_subproc_open) {
                in_py_call_parens = true;
            }
            tok_start = i + 1;
            continue;
        }
        if (c == ')' || c == ']') {
            if (paren_depth > 0) paren_depth--;
            if (paren_depth == 0) {
                top_is_subproc_open = false;
                in_py_call_parens = false;
            }
            tok_start = i + 1;
            continue;
        }
        if (c == ';' || c == '|') {
            stage_start = i + 1;
            tok_start = i + 1;
            continue;
        }
        if (c == '&' && i + 1 < cursor_pos && line[i + 1] == '&') {
            stage_start = i + 2;
            tok_start = i + 2;
            i++;
            continue;
        }
        if (is_token_boundary(line, i, in_quote)) {
            tok_start = i + 1;
        }
    }

    out->replace_start = tok_start;
    const char *tok = line + tok_start;
    size_t tok_len = cursor_pos - tok_start;

    /* 1. Environment variable completion (`$VAR` or `${VAR`) when no `/` path follows yet */
    if (in_quote == '\0' && tok_len >= 2 && tok[0] == '$' && tok[1] == '{' &&
        memchr(tok + 2, '}', tok_len - 2) == NULL) {
        complete_env_vars(tok + 2, tok_len - 2, "${", "}", out);
        comp_sort_and_dedup(out);
        return;
    }
    if (in_quote == '\0' && tok_len >= 1 && tok[0] == '$' &&
        (tok_len == 1 || is_id_start(tok[1])) && memchr(tok, '/', tok_len) == NULL) {
        bool all_id = true;
        for (size_t k = 1; k < tok_len; k++) {
            if (!is_id_cont(tok[k])) {
                all_id = false;
                break;
            }
        }
        if (all_id) {
            complete_env_vars(tok + 1, tok_len - 1, "$", "", out);
            comp_sort_and_dedup(out);
            return;
        }
    }

    /* 2. Python / `@` dotted attribute completion (`@.env.<Tab>`, `os.path.<Tab>`, etc.) */
    if (in_quote == '\0' && try_complete_python_attr(tok, tok_len, out)) {
        comp_sort_and_dedup(out);
        return;
    }

    /* Extract first token `cmd0` of current stage [stage_start .. cursor_pos) */
    size_t cs = stage_start;
    while (cs < cursor_pos && (line[cs] == ' ' || line[cs] == '\t')) {
        cs++;
    }
    size_t ce = cs;
    while (ce < cursor_pos && line[ce] != ' ' && line[ce] != '\t' &&
           line[ce] != '(' && line[ce] != '=' && line[ce] != ';') {
        ce++;
    }
    size_t cmd0_len = ce - cs;
    const char *cmd0 = line + cs;
    bool at_cmd_pos = (tok_start <= cs) && !in_py_call_parens;

    /* 3. `import <Tab>` / `from <Tab>` */
    if (!at_cmd_pos && in_quote == '\0' &&
        ((cmd0_len == 6 && memcmp(cmd0, "import", 6) == 0) ||
         (cmd0_len == 4 && memcmp(cmd0, "from", 4) == 0))) {
        complete_import_modules(tok, tok_len, out);
        comp_sort_and_dedup(out);
        return;
    }

    /* 4. Inside Python call parens / @(expr) or after `=` Python assignment */
    bool after_eq = (tok_start > stage_start && line[tok_start - 1] == '=');
    if (!after_eq && tok_start > stage_start + 1) {
        size_t p = tok_start;
        while (p > stage_start && (line[p - 1] == ' ' || line[p - 1] == '\t')) p--;
        if (p > stage_start && line[p - 1] == '=') after_eq = true;
    }
    if ((in_py_call_parens || after_eq) && in_quote == '\0' &&
        memchr(tok, '/', tok_len) == NULL && !(tok_len > 0 && tok[0] == '~')) {
        complete_python_names(tok, tok_len, out);
        /* If after `=` in shell export `export FOO=/pa<Tab>` or similar, also include local files if no py match */
        if (out->count == 0 && tok_len > 0) {
            complete_filepath_token(tok, tok_len, false, false, false, out);
        }
        comp_sort_and_dedup(out);
        return;
    }

    /* 5. Command position */
    if (at_cmd_pos) {
        if (in_quote != '\0' || memchr(tok, '/', tok_len) != NULL ||
            (tok_len > 0 && (tok[0] == '.' || tok[0] == '~'))) {
            complete_filepath_token(tok, tok_len, false, true, false, out);
        } else {
            complete_shell_commands(tok, tok_len, !top_is_subproc_open, out);
        }
        comp_sort_and_dedup(out);
        return;
    }

    /* 6. Argument position — command-specific smart completions */
    if (in_quote == '\0' && (cmd0_len == 5 && memcmp(cmd0, "unset", 5) == 0)) {
        complete_env_vars(tok, tok_len, "", " ", out);
        comp_sort_and_dedup(out);
        return;
    }
    if (in_quote == '\0' && (cmd0_len == 6 && memcmp(cmd0, "export", 6) == 0) && !after_eq) {
        complete_env_vars(tok, tok_len, "", "=", out);
        comp_sort_and_dedup(out);
        return;
    }
    if (in_quote == '\0' && (cmd0_len == 5 && memcmp(cmd0, "which", 5) == 0)) {
        complete_shell_commands(tok, tok_len, false, out);
        comp_sort_and_dedup(out);
        return;
    }
    if (in_quote == '\0' && tok_len > 0 && tok[0] == '-' &&
        ((cmd0_len == 11 && memcmp(cmd0, "source-bash", 11) == 0) ||
         (cmd0_len == 11 && memcmp(cmd0, "source_bash", 11) == 0))) {
        static const char *const sb_flags[] = {
            "--reload", "--no-cache", "--no-aliases", "--no-funcs", "--all-funcs",
            "--no-env", "--no-overwrite-aliases", "--with-completions",
            "--suppress-output", "--help", NULL
        };
        for (size_t i = 0; sb_flags[i]; i++) {
            if (starts_with(sb_flags[i], tok, tok_len)) {
                comp_add(out, sb_flags[i], sb_flags[i], false, ' ');
            }
        }
        comp_sort_and_dedup(out);
        return;
    }

    bool is_cd_cmd = ((cmd0_len == 2 && memcmp(cmd0, "cd", 2) == 0) ||
                      (cmd0_len == 5 && memcmp(cmd0, "pushd", 5) == 0));
    complete_filepath_token(tok, tok_len, is_cd_cmd, false, is_cd_cmd, out);
    comp_sort_and_dedup(out);
}
