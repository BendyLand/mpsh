#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef _WIN32
#include <poll.h>
#endif

#include "py/mpstate.h"
#include "py/repl.h"
#include "py/mphal.h"
#include "shared/readline/readline.h"
#include "mpsh.h"

enum {
    ESEQ_NONE = 0,
    ESEQ_ESC,
    ESEQ_ESC_BRACKET,
    ESEQ_ESC_BRACKET_PARAM,
    ESEQ_ESC_O,
};

typedef struct {
    vstr_t *line;
    size_t orig_line_len;
    int escape_seq;
    int hist_cur;
    size_t cursor_pos;
    size_t cursor_col;          /* Current visual terminal column relative to prompt end */
    byte utf8_buf[4];           /* Pending multi-byte UTF-8 sequence accumulator */
    size_t utf8_len;
    size_t utf8_expect;
    char escape_param_buf[16];
    size_t escape_param_len;
    char last_nl;
    const char *prompt;
    char *saved_draft;          /* Preserves typed input while scrolling Up/Down through history */
    bool is_continuation;       /* True on secondary multi-line continuation lines */
    const char *block_so_far;   /* Preceding lines of active multi-line block */
    bool line_auto_dedented;    /* Guards against auto-dedenting the same line twice */
} mpsh_rl_state_t;

static mpsh_rl_state_t rl;

void readline_init0(void) {
    memset(MP_STATE_PORT(readline_hist), 0, MICROPY_READLINE_HISTORY_SIZE * sizeof(const char *));
}

static char *gc_strdup_maybe(const char *str) {
    size_t len = strlen(str);
    char *s2 = m_new_maybe(char, len + 1);
    if (!s2) {
        return NULL;
    }
    memcpy(s2, str, len + 1);
    return s2;
}

static void move_cursor_back(size_t n) {
    if (n == 0) {
        return;
    }
    if (n <= 4) {
        mp_hal_stdout_tx_strn("\b\b\b\b", n);
    } else {
        char seq[16];
        int len = snprintf(seq, sizeof(seq), "\x1b[%uD", (unsigned)n);
        if (len > 0) {
            mp_hal_stdout_tx_strn(seq, (size_t)len);
        }
    }
}

static void erase_from_cursor(void) {
    mp_hal_stdout_tx_strn("\x1b[K", 3);
}

/* Redraw current line after replacing/modifying starting at `from_pos`, ending cursor at `new_cursor_pos` */
static void redraw_line_region(size_t old_cursor_pos, size_t from_pos, size_t new_cursor_pos) {
    (void)old_cursor_pos;
    size_t from_col = mpsh_utf8_cols(rl.line->buf + rl.orig_line_len, from_pos - rl.orig_line_len);
    if (rl.cursor_col > from_col) {
        move_cursor_back(rl.cursor_col - from_col);
    } else if (from_col > rl.cursor_col) {
        /* Advance forward visually by reprinting up to from_pos from start */
        move_cursor_back(rl.cursor_col);
        mp_hal_stdout_tx_strn(rl.line->buf + rl.orig_line_len, from_pos - rl.orig_line_len);
    }
    erase_from_cursor();
    if (rl.line->len > from_pos) {
        mp_hal_stdout_tx_strn(rl.line->buf + from_pos, rl.line->len - from_pos);
    }
    size_t end_col = mpsh_utf8_cols(rl.line->buf + rl.orig_line_len, rl.line->len - rl.orig_line_len);
    size_t new_col = mpsh_utf8_cols(rl.line->buf + rl.orig_line_len, new_cursor_pos - rl.orig_line_len);
    if (end_col > new_col) {
        move_cursor_back(end_col - new_col);
    }
    rl.cursor_pos = new_cursor_pos;
    rl.cursor_col = new_col;
}

/* Full prompt + current line redraw (used after printing completion grid or Ctrl-L) */
static void redraw_full_prompt_and_line(void) {
    if (rl.prompt) {
        mp_hal_stdout_tx_str(rl.prompt);
    }
    size_t cur_len = rl.line->len - rl.orig_line_len;
    if (cur_len > 0) {
        mp_hal_stdout_tx_strn(rl.line->buf + rl.orig_line_len, cur_len);
    }
    erase_from_cursor();
    size_t end_col = mpsh_utf8_cols(rl.line->buf + rl.orig_line_len, cur_len);
    rl.cursor_col = mpsh_utf8_cols(rl.line->buf + rl.orig_line_len, rl.cursor_pos - rl.orig_line_len);
    if (end_col > rl.cursor_col) {
        move_cursor_back(end_col - rl.cursor_col);
    }
}

static bool is_word_char(char c) {
    unsigned char uc = (unsigned char)c;
    return isalnum(uc) || uc == '_' || uc >= 0x80;
}

static size_t count_word_move(bool forward) {
    const char *buf = vstr_str(rl.line);
    size_t pos = rl.cursor_pos;
    bool in_word = false;

    for (;;) {
        if (!forward && pos <= rl.orig_line_len) {
            break;
        }
        if (forward && pos >= vstr_len(rl.line)) {
            break;
        }
        char ch = forward ? buf[pos] : buf[pos - 1];
        if (is_word_char(ch)) {
            in_word = true;
        } else if (in_word) {
            break;
        }
        pos = forward ? (pos + 1) : (pos - 1);
    }
    return forward ? (pos - rl.cursor_pos) : (rl.cursor_pos - pos);
}

/* Replace rl.line[abs_start .. abs_end) with rep[0 .. rep_len) */
static void replace_buffer_range(size_t abs_start, size_t abs_end, const char *rep, size_t rep_len) {
    if (abs_end > abs_start) {
        vstr_cut_out_bytes(rl.line, abs_start, abs_end - abs_start);
    }
    for (size_t i = 0; i < rep_len; i++) {
        vstr_ins_byte(rl.line, abs_start + i, (byte)rep[i]);
    }
}

/* Render multi-column candidate grid respecting terminal width */
static void print_completion_grid(const mpsh_completions_t *comps) {
    size_t term_cols = mpsh_get_term_cols();

    size_t max_show = comps->count;
    bool truncated = false;
    if (max_show > 120) {
        max_show = 120;
        truncated = true;
    }

    size_t max_w = 0;
    for (size_t i = 0; i < max_show; i++) {
        size_t w = strlen(comps->items[i].display);
        if (w > max_w) {
            max_w = w;
        }
    }
    size_t col_w = max_w + 2;
    size_t ncols = term_cols / col_w;
    if (ncols == 0) {
        ncols = 1;
    }
    size_t nrows = (max_show + ncols - 1) / ncols;

    mp_hal_stdout_tx_str("\r\n");
    for (size_t r = 0; r < nrows; r++) {
        for (size_t c = 0; c < ncols; c++) {
            size_t idx = c * nrows + r;
            if (idx >= max_show) {
                continue;
            }
            const mpsh_comp_item_t *it = &comps->items[idx];
            size_t dlen = strlen(it->display);
            if (it->is_dir) {
                mp_hal_stdout_tx_str("\x1b[1;34m");
                mp_hal_stdout_tx_strn(it->display, dlen);
                mp_hal_stdout_tx_str("\x1b[0m");
            } else {
                mp_hal_stdout_tx_strn(it->display, dlen);
            }
            if (c + 1 < ncols && (c + 1) * nrows + r < max_show) {
                size_t pad = (col_w > dlen) ? (col_w - dlen) : 1;
                for (size_t p = 0; p < pad; p++) {
                    mp_hal_stdout_tx_strn(" ", 1);
                }
            }
        }
        mp_hal_stdout_tx_str("\r\n");
    }
    if (truncated) {
        char msg[64];
        int n = snprintf(msg, sizeof(msg), "... (%u more matches)\r\n",
                         (unsigned)(comps->count - max_show));
        if (n > 0) {
            mp_hal_stdout_tx_strn(msg, (size_t)n);
        }
    }
}

static void handle_tab_completion(void) {
    const char *cur_line = vstr_str(rl.line) + rl.orig_line_len;
    size_t cursor_in_line = rl.cursor_pos - rl.orig_line_len;
    bool is_cont = rl.is_continuation;

    mpsh_completions_t comps;
    mpsh_complete_line(cur_line, cursor_in_line, is_cont, &comps);

    if (comps.count == 0) {
        mpsh_completions_free(&comps);
        return;
    }

    size_t abs_rep_start = rl.orig_line_len + comps.replace_start;
    size_t old_cursor = rl.cursor_pos;

    if (comps.count == 1) {
        const mpsh_comp_item_t *it = &comps.items[0];
        mpsh_buf_t ins;
        mpsh_buf_init(&ins);
        mpsh_buf_puts(&ins, it->replacement);
        /* Append trailing space if requested and not already followed by that char */
        if (it->append_char != '\0') {
            bool already_has = (old_cursor < rl.line->len && rl.line->buf[old_cursor] == it->append_char);
            if (!already_has) {
                mpsh_buf_push(&ins, it->append_char);
            }
        }
        const char *s = ins.data ? ins.data : "";
        replace_buffer_range(abs_rep_start, old_cursor, s, ins.len);
        redraw_line_region(old_cursor, abs_rep_start, abs_rep_start + ins.len);
        mpsh_buf_free(&ins);
        mpsh_completions_free(&comps);
        return;
    }

    /* Multiple matches: compute Longest Common Prefix across all replacements */
    const char *first = comps.items[0].replacement;
    size_t lcp_len = strlen(first);
    for (size_t i = 1; i < comps.count && lcp_len > 0; i++) {
        const char *other = comps.items[i].replacement;
        size_t j = 0;
        while (j < lcp_len && other[j] && first[j] == other[j]) {
            j++;
        }
        lcp_len = j;
    }

    size_t orig_tok_len = cursor_in_line - comps.replace_start;
    if (lcp_len > orig_tok_len) {
        replace_buffer_range(abs_rep_start, old_cursor, first, lcp_len);
        rl.cursor_pos = abs_rep_start + lcp_len;
        rl.cursor_col = mpsh_utf8_cols(rl.line->buf + rl.orig_line_len, rl.cursor_pos - rl.orig_line_len);
    }

    /* Move cursor to end of current text before printing newline + grid */
    if (rl.line->len > old_cursor && lcp_len <= orig_tok_len) {
        mp_hal_stdout_tx_strn(rl.line->buf + old_cursor, rl.line->len - old_cursor);
    }
    print_completion_grid(&comps);
    redraw_full_prompt_and_line();
    mpsh_completions_free(&comps);
}

static bool process_nl(int c) {
    if ((c == '\r' || c == '\n') && (rl.last_nl == 0 || rl.last_nl == c)) {
        rl.last_nl = (char)c;
        return true;
    }
    rl.last_nl = 0;
    return false;
}

static void apply_history_entry(const char *text) {
    size_t old_cursor = rl.cursor_pos;
    vstr_cut_tail_bytes(rl.line, rl.line->len - rl.orig_line_len);
    if (text) {
        vstr_add_str(rl.line, text);
    }
    redraw_line_region(old_cursor, rl.orig_line_len, rl.line->len);
}

int readline_process_char(int c) {
    size_t old_cursor = rl.cursor_pos;

    /* Accumulate multi-byte UTF-8 codepoint bytes before inserting & redrawing atomically */
    if (rl.escape_seq == ESEQ_NONE && rl.utf8_expect > 0) {
        if ((c & 0xc0) == 0x80) {
            rl.utf8_buf[rl.utf8_len++] = (byte)c;
            if (rl.utf8_len == rl.utf8_expect) {
                size_t n = rl.utf8_len;
                for (size_t i = 0; i < n; i++) {
                    vstr_ins_byte(rl.line, old_cursor + i, rl.utf8_buf[i]);
                }
                rl.utf8_len = 0;
                rl.utf8_expect = 0;
                redraw_line_region(old_cursor, old_cursor, old_cursor + n);
            }
            return -1;
        }
        /* Incomplete UTF-8 prefix interrupted by non-continuation byte: flush raw bytes first */
        size_t n = rl.utf8_len;
        for (size_t i = 0; i < n; i++) {
            vstr_ins_byte(rl.line, old_cursor + i, rl.utf8_buf[i]);
        }
        rl.utf8_len = 0;
        rl.utf8_expect = 0;
        redraw_line_region(old_cursor, old_cursor, old_cursor + n);
        old_cursor = rl.cursor_pos;
    }

    if (rl.escape_seq == ESEQ_NONE) {
        if (CHAR_CTRL_A <= c && c <= CHAR_CTRL_E && vstr_len(rl.line) == rl.orig_line_len) {
            return c;
        }
        if (c == CHAR_CTRL_A) {
            move_cursor_back(rl.cursor_col);
            rl.cursor_pos = rl.orig_line_len;
            rl.cursor_col = 0;
            return -1;
        }
        if (c == CHAR_CTRL_B) {
            if (rl.cursor_pos > rl.orig_line_len) {
                size_t step = mpsh_utf8_prev_char_len(rl.line->buf, rl.cursor_pos, rl.orig_line_len);
                size_t cols = mpsh_utf8_cols(rl.line->buf + rl.cursor_pos - step, step);
                move_cursor_back(cols);
                rl.cursor_pos -= step;
                rl.cursor_col -= cols;
            }
            return -1;
        }
        if (c == CHAR_CTRL_C) {
            return c;
        }
        if (c == CHAR_CTRL_D) {
            if (rl.cursor_pos < rl.line->len) {
                size_t step = mpsh_utf8_next_char_len(rl.line->buf, rl.cursor_pos, rl.line->len);
                vstr_cut_out_bytes(rl.line, rl.cursor_pos, step);
                redraw_line_region(old_cursor, rl.cursor_pos, rl.cursor_pos);
            }
            return -1;
        }
        if (c == CHAR_CTRL_E) {
            if (rl.cursor_pos < rl.line->len) {
                mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                rl.cursor_pos = rl.line->len;
            }
            return -1;
        }
        if (c == CHAR_CTRL_F) {
            if (rl.cursor_pos < rl.line->len) {
                size_t step = mpsh_utf8_next_char_len(rl.line->buf, rl.cursor_pos, rl.line->len);
                mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, step);
                rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, step);
                rl.cursor_pos += step;
            }
            return -1;
        }
        if (c == CHAR_CTRL_K) {
            if (rl.cursor_pos < rl.line->len) {
                vstr_cut_tail_bytes(rl.line, rl.line->len - rl.cursor_pos);
                erase_from_cursor();
            }
            return -1;
        }
        if (c == 12) { /* Ctrl-L: clear screen and redraw */
            mp_hal_stdout_tx_str("\x1b[H\x1b[2J");
            redraw_full_prompt_and_line();
            return -1;
        }
        if (c == CHAR_CTRL_N) {
            goto hist_down;
        }
        if (c == CHAR_CTRL_P) {
            goto hist_up;
        }
        if (c == CHAR_CTRL_U) {
            if (rl.cursor_pos > rl.orig_line_len) {
                size_t n = rl.cursor_pos - rl.orig_line_len;
                vstr_cut_out_bytes(rl.line, rl.orig_line_len, n);
                redraw_line_region(old_cursor, rl.orig_line_len, rl.orig_line_len);
            }
            return -1;
        }
        if (c == CHAR_CTRL_W) {
            goto backward_kill_word;
        }
        if (process_nl(c)) {
            /* On a continuation line outside multi-line strings, pressing Enter on a
             * whitespace-only (auto-indented) line clears the spaces and finishes the block! */
            if (rl.is_continuation && rl.line->len > rl.orig_line_len) {
                bool all_ws = true;
                for (size_t i = rl.orig_line_len; i < rl.line->len; i++) {
                    if (rl.line->buf[i] != ' ' && rl.line->buf[i] != '\t') {
                        all_ws = false;
                        break;
                    }
                }
                if (all_ws) {
                    bool in_mstr = false;
                    mpsh_compute_next_indent(rl.block_so_far, &in_mstr);
                    if (!in_mstr) {
                        vstr_cut_tail_bytes(rl.line, rl.line->len - rl.orig_line_len);
                        redraw_line_region(old_cursor, rl.orig_line_len, rl.orig_line_len);
                    }
                }
            }
            mp_hal_stdout_tx_str("\r\n");
            free(rl.saved_draft);
            rl.saved_draft = NULL;
            readline_push_history(vstr_null_terminated_str(rl.line) + rl.orig_line_len);
            return 0;
        }
        if (c == 27) {
            rl.escape_seq = ESEQ_ESC;
            return -1;
        }
        if (c == 8 || c == 127) { /* Backspace (4-space tab-stop aware in leading indentation & UTF-8 aware!) */
            if (rl.cursor_pos > rl.orig_line_len) {
                size_t col = rl.cursor_pos - rl.orig_line_len;
                bool in_leading_spaces = true;
                for (size_t i = rl.orig_line_len; i < rl.cursor_pos; i++) {
                    if (rl.line->buf[i] != ' ') {
                        in_leading_spaces = false;
                        break;
                    }
                }
                size_t step;
                if (in_leading_spaces && (rl.is_continuation || col >= 4)) {
                    step = ((col - 1) % 4) + 1;
                } else {
                    step = mpsh_utf8_prev_char_len(rl.line->buf, rl.cursor_pos, rl.orig_line_len);
                }
                vstr_cut_out_bytes(rl.line, rl.cursor_pos - step, step);
                redraw_line_region(old_cursor, old_cursor - step, old_cursor - step);
            }
            return -1;
        }
        if (c == '\t') {
            handle_tab_completion();
            return -1;
        }
        if (32 <= c && c <= 255) {
            if (c >= 0x80) {
                size_t expect = 0;
                if ((c & 0xe0) == 0xc0) expect = 2;
                else if ((c & 0xf0) == 0xe0) expect = 3;
                else if ((c & 0xf8) == 0xf0) expect = 4;
                if (expect > 1) {
                    rl.utf8_buf[0] = (byte)c;
                    rl.utf8_len = 1;
                    rl.utf8_expect = expect;
                    return -1;
                }
            }
            vstr_ins_byte(rl.line, rl.cursor_pos, (byte)c);
            redraw_line_region(old_cursor, old_cursor, old_cursor + 1);

            /* Live auto-dedent on `else:`, `elif ...:`, `except ...:`, `finally:`, `case ...:`, or `)`/`]`/`}` */
            if (rl.is_continuation && !rl.line_auto_dedented && rl.cursor_pos == rl.line->len &&
                (c == ':' || c == ')' || c == ']' || c == '}')) {
                const char *cline = rl.line->buf + rl.orig_line_len;
                size_t clen = rl.line->len - rl.orig_line_len;
                size_t new_indent = 0;
                if (mpsh_compute_auto_dedent(rl.block_so_far, cline, clen, &new_indent)) {
                    size_t cur_indent = 0;
                    while (cur_indent < clen && cline[cur_indent] == ' ') {
                        cur_indent++;
                    }
                    if (cur_indent > new_indent) {
                        size_t diff = cur_indent - new_indent;
                        size_t cur_now = rl.cursor_pos;
                        vstr_cut_out_bytes(rl.line, rl.orig_line_len, diff);
                        rl.line_auto_dedented = true;
                        redraw_line_region(cur_now, rl.orig_line_len, cur_now - diff);
                    }
                }
            }
            return -1;
        }
        return -1;
    }

    if (rl.escape_seq == ESEQ_ESC) {
        rl.escape_seq = ESEQ_NONE;
        if (c == '[') {
            rl.escape_seq = ESEQ_ESC_BRACKET;
            rl.escape_param_len = 0;
            return -1;
        }
        if (c == 'O') {
            rl.escape_seq = ESEQ_ESC_O;
            return -1;
        }
        if (c == 'b' || c == 'B') {
backward_word:
            {
                size_t step = count_word_move(false);
                if (step > 0) {
                    size_t cols = mpsh_utf8_cols(rl.line->buf + rl.cursor_pos - step, step);
                    move_cursor_back(cols);
                    rl.cursor_pos -= step;
                    rl.cursor_col -= cols;
                }
            }
            return -1;
        }
        if (c == 'f' || c == 'F') {
forward_word:
            {
                size_t step = count_word_move(true);
                if (step > 0) {
                    mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, step);
                    rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, step);
                    rl.cursor_pos += step;
                }
            }
            return -1;
        }
        if (c == 'd' || c == 'D') {
            size_t step = count_word_move(true);
            if (step > 0) {
                vstr_cut_out_bytes(rl.line, rl.cursor_pos, step);
                redraw_line_region(old_cursor, rl.cursor_pos, rl.cursor_pos);
            }
            return -1;
        }
        if (c == 127 || c == 8) {
backward_kill_word:
            {
                size_t step = count_word_move(false);
                if (step > 0) {
                    vstr_cut_out_bytes(rl.line, rl.cursor_pos - step, step);
                    redraw_line_region(old_cursor, old_cursor - step, old_cursor - step);
                }
            }
            return -1;
        }
        return -1;
    }

    if (rl.escape_seq == ESEQ_ESC_BRACKET || rl.escape_seq == ESEQ_ESC_BRACKET_PARAM) {
        if ((c >= '0' && c <= '9') || c == ';') {
            if (rl.escape_param_len + 1 < sizeof(rl.escape_param_buf)) {
                rl.escape_param_buf[rl.escape_param_len++] = (char)c;
                rl.escape_param_buf[rl.escape_param_len] = '\0';
            }
            rl.escape_seq = ESEQ_ESC_BRACKET_PARAM;
            return -1;
        }
        rl.escape_seq = ESEQ_NONE;
        const char *pbuf = rl.escape_param_buf;
        size_t plen = rl.escape_param_len;

        /* Modified arrows: Ctrl-Left/Right (`1;5D`/`1;5C`) or Alt-Left/Right (`1;3D`/`1;3C`) */
        if (plen >= 3 && (strstr(pbuf, ";5") != NULL || strstr(pbuf, ";3") != NULL)) {
            if (c == 'D') goto backward_word;
            if (c == 'C') goto forward_word;
        }

        if (c == 'Z' && plen == 0) { /* Shift-Tab: dedent line by up to 4 spaces */
            size_t clen = rl.line->len - rl.orig_line_len;
            size_t lead = 0;
            while (lead < clen && rl.line->buf[rl.orig_line_len + lead] == ' ') {
                lead++;
            }
            if (lead > 0) {
                size_t rem = ((lead - 1) % 4) + 1;
                vstr_cut_out_bytes(rl.line, rl.orig_line_len, rem);
                size_t new_cur = (old_cursor >= rl.orig_line_len + rem)
                    ? (old_cursor - rem)
                    : rl.orig_line_len;
                redraw_line_region(old_cursor, rl.orig_line_len, new_cur);
            }
            return -1;
        }
        if (c == 'A') {
hist_up:
            if (rl.hist_cur + 1 < MICROPY_READLINE_HISTORY_SIZE &&
                MP_STATE_PORT(readline_hist)[rl.hist_cur + 1] != NULL) {
                if (rl.hist_cur == -1) {
                    free(rl.saved_draft);
                    rl.saved_draft = strndup(rl.line->buf + rl.orig_line_len,
                                             rl.line->len - rl.orig_line_len);
                }
                rl.hist_cur++;
                apply_history_entry(MP_STATE_PORT(readline_hist)[rl.hist_cur]);
            }
            return -1;
        }
        if (c == 'B') {
hist_down:
            if (rl.hist_cur >= 0) {
                rl.hist_cur--;
                if (rl.hist_cur >= 0) {
                    apply_history_entry(MP_STATE_PORT(readline_hist)[rl.hist_cur]);
                } else {
                    apply_history_entry(rl.saved_draft ? rl.saved_draft : "");
                }
            }
            return -1;
        }
        if (c == 'C') {
            if (rl.cursor_pos < rl.line->len) {
                size_t step = mpsh_utf8_next_char_len(rl.line->buf, rl.cursor_pos, rl.line->len);
                mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, step);
                rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, step);
                rl.cursor_pos += step;
            }
            return -1;
        }
        if (c == 'D') {
            if (rl.cursor_pos > rl.orig_line_len) {
                size_t step = mpsh_utf8_prev_char_len(rl.line->buf, rl.cursor_pos, rl.orig_line_len);
                size_t cols = mpsh_utf8_cols(rl.line->buf + rl.cursor_pos - step, step);
                move_cursor_back(cols);
                rl.cursor_pos -= step;
                rl.cursor_col -= cols;
            }
            return -1;
        }
        if (c == 'H') {
            move_cursor_back(rl.cursor_col);
            rl.cursor_pos = rl.orig_line_len;
            rl.cursor_col = 0;
            return -1;
        }
        if (c == 'F') {
            if (rl.cursor_pos < rl.line->len) {
                mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                rl.cursor_pos = rl.line->len;
            }
            return -1;
        }
        if (c == '~' && plen == 1) {
            if (pbuf[0] == '1' || pbuf[0] == '7') {
                move_cursor_back(rl.cursor_col);
                rl.cursor_pos = rl.orig_line_len;
                rl.cursor_col = 0;
            } else if (pbuf[0] == '4' || pbuf[0] == '8') {
                if (rl.cursor_pos < rl.line->len) {
                    mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                    rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                    rl.cursor_pos = rl.line->len;
                }
            } else if (pbuf[0] == '3') { /* Delete key */
                if (rl.cursor_pos < rl.line->len) {
                    size_t step = mpsh_utf8_next_char_len(rl.line->buf, rl.cursor_pos, rl.line->len);
                    vstr_cut_out_bytes(rl.line, rl.cursor_pos, step);
                    redraw_line_region(old_cursor, rl.cursor_pos, rl.cursor_pos);
                }
            }
        }
        return -1;
    }

    if (rl.escape_seq == ESEQ_ESC_O) {
        rl.escape_seq = ESEQ_NONE;
        if (c == 'H') {
            move_cursor_back(rl.cursor_col);
            rl.cursor_pos = rl.orig_line_len;
            rl.cursor_col = 0;
        } else if (c == 'F') {
            if (rl.cursor_pos < rl.line->len) {
                mp_hal_stdout_tx_strn(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                rl.cursor_col += mpsh_utf8_cols(rl.line->buf + rl.cursor_pos, rl.line->len - rl.cursor_pos);
                rl.cursor_pos = rl.line->len;
            }
        }
        return -1;
    }

    rl.escape_seq = ESEQ_NONE;
    return -1;
}

void readline_note_newline(const char *prompt) {
    rl.orig_line_len = rl.line->len;
    rl.cursor_pos = rl.orig_line_len;
    rl.cursor_col = 0;
    rl.utf8_len = 0;
    rl.utf8_expect = 0;
    rl.prompt = prompt;
    mp_hal_stdout_tx_str(prompt);
}

void readline_init(vstr_t *line, const char *prompt) {
    rl.line = line;
    rl.orig_line_len = line->len;
    rl.escape_seq = ESEQ_NONE;
    rl.escape_param_len = 0;
    rl.hist_cur = -1;
    rl.cursor_pos = rl.orig_line_len;
    rl.cursor_col = 0;
    rl.utf8_len = 0;
    rl.utf8_expect = 0;
    rl.prompt = prompt;
    rl.is_continuation = false;
    rl.block_so_far = NULL;
    rl.line_auto_dedented = false;
    free(rl.saved_draft);
    rl.saved_draft = NULL;
    mp_hal_stdout_tx_str(prompt);
}

int mpsh_readline_ex(vstr_t *line, const char *prompt, size_t initial_indent,
                     const char *block_so_far, bool is_continuation) {
    readline_init(line, prompt);
    rl.is_continuation = is_continuation;
    rl.block_so_far = block_so_far;
    if (initial_indent > 0) {
        for (size_t i = 0; i < initial_indent; i++) {
            vstr_add_byte(line, ' ');
        }
        mp_hal_stdout_tx_strn(line->buf + rl.orig_line_len, initial_indent);
        rl.cursor_pos = line->len;
        rl.cursor_col = initial_indent;
    }
    for (;;) {
#ifndef _WIN32
        #if MICROPY_PY_OS_DUPTERM
        bool use_poll = (MP_STATE_VM(dupterm_objs[0]) == MP_OBJ_NULL);
        #else
        bool use_poll = true;
        #endif
        if (use_poll) {
            for (;;) {
                mpsh_jobs_reap_async();
                struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
                int timeout_ms = mpsh_jobs_has_active() ? 100 : -1;
                int pr = poll(&pfd, 1, timeout_ms);
                if (pr > 0) {
                    break;
                }
                if (pr < 0 && errno != EINTR) {
                    break;
                }
            }
        }
#endif
        int c = mp_hal_stdin_rx_chr();
        int r = readline_process_char(c);
        if (r >= 0) {
            free(rl.saved_draft);
            rl.saved_draft = NULL;
            return r;
        }
    }
}

int readline(vstr_t *line, const char *prompt) {
    return mpsh_readline_ex(line, prompt, 0, NULL, false);
}

void readline_push_history(const char *line) {
    /* Skip empty or whitespace-only lines so blank continuation terminators don't clutter history */
    bool has_non_ws = false;
    for (size_t i = 0; line[i]; i++) {
        if (line[i] != ' ' && line[i] != '\t') {
            has_non_ws = true;
            break;
        }
    }
    if (has_non_ws &&
        (MP_STATE_PORT(readline_hist)[0] == NULL ||
         strcmp(MP_STATE_PORT(readline_hist)[0], line) != 0)) {
        char * dup = gc_strdup_maybe(line);
        if (dup != NULL) {
            for (int i = MICROPY_READLINE_HISTORY_SIZE - 1; i > 0; i--) {
                MP_STATE_PORT(readline_hist)[i] = MP_STATE_PORT(readline_hist)[i - 1];
            }
            MP_STATE_PORT(readline_hist)[0] = dup;
        }
    }
}

MP_REGISTER_ROOT_POINTER(const char *readline_hist[MICROPY_READLINE_HISTORY_SIZE]);
