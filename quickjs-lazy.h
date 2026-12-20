/*
 * QuickJS Compile Optimization: Variable Hash Index, UTF-8 Line Index,
 * Spec-Compliant Lazy Pre-Parser & On-Demand Materializer
 *
 * Copyright (c) 2017-2026 Fabrice Bellard
 * Copyright (c) 2017-2026 Charlie Gordon
 * Copyright (c) 2026 shezw
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#if CONFIG_LAZY_COMPILE

/* ============================================================================
 * 1. O(1) Per-JSFunctionDef Variable Hash Index (eliminates O(V^2 + R*V))
 * ============================================================================ */

static inline uint32_t qjs_vh_hash(JSAtom a)
{
    uint32_t x = (uint32_t)a;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return x;
}

static void qjs_vh_free(JSContext *ctx, JSFunctionDef *fd)
{
    js_free(ctx, fd->var_hash_head);
    js_free(ctx, fd->var_hash_next);
    fd->var_hash_head = NULL;
    fd->var_hash_next = NULL;
    fd->var_hash_mask = 0;
    fd->var_hash_cap = 0;
}

static void qjs_vh_rebuild(JSContext *ctx, JSFunctionDef *fd, int min_buckets)
{
    int buckets = 64;
    while (buckets < min_buckets)
        buckets <<= 1;
    int cap = fd->var_size > 64 ? fd->var_size : 64;
    int *head = js_malloc(ctx, (size_t)buckets * sizeof(int));
    int *next = js_malloc(ctx, (size_t)cap * sizeof(int));
    if (!head || !next) {
        js_free(ctx, head);
        js_free(ctx, next);
        return;
    }
    memset(head, -1, (size_t)buckets * sizeof(int));
    int mask = buckets - 1;
    for (int i = 0; i < fd->var_count; ++i) {
        uint32_t h = qjs_vh_hash(fd->vars[i].var_name) & (uint32_t)mask;
        next[i] = head[h];
        head[h] = i;
    }
    js_free(ctx, fd->var_hash_head);
    js_free(ctx, fd->var_hash_next);
    fd->var_hash_head = head;
    fd->var_hash_next = next;
    fd->var_hash_mask = mask;
    fd->var_hash_cap = cap;
}

static inline void qjs_vh_on_add(JSContext *ctx, JSFunctionDef *fd, int idx, JSAtom name)
{
    if (name == JS_ATOM__with_)
        fd->has_with_var = TRUE;
    if (!fd->var_hash_head) {
        if (fd->var_count >= 32)
            qjs_vh_rebuild(ctx, fd, 64);
        return;
    }
    if (fd->var_count * 2 > (fd->var_hash_mask + 1)) {
        qjs_vh_rebuild(ctx, fd, (fd->var_hash_mask + 1) * 2);
        return;
    }
    if (idx >= fd->var_hash_cap) {
        int ncap = fd->var_size > fd->var_hash_cap * 2 ? fd->var_size : fd->var_hash_cap * 2;
        int *nn = js_realloc(ctx, fd->var_hash_next, (size_t)ncap * sizeof(int));
        if (!nn) {
            qjs_vh_free(ctx, fd);
            return;
        }
        fd->var_hash_next = nn;
        fd->var_hash_cap = ncap;
    }
    uint32_t h = qjs_vh_hash(name) & (uint32_t)fd->var_hash_mask;
    fd->var_hash_next[idx] = fd->var_hash_head[h];
    fd->var_hash_head[h] = idx;
}

static int qjs_vh_resolve_scoped_var(JSFunctionDef *fd, JSAtom var_name, int scope_level)
{
    uint32_t h = qjs_vh_hash(var_name) & (uint32_t)fd->var_hash_mask;
    int first_hit = -1, hit_count = 0;
    for (int i = fd->var_hash_head[h]; i >= 0; i = fd->var_hash_next[i]) {
        if (fd->vars[i].var_name == var_name && fd->vars[i].scope_level > 0) {
            first_hit = i;
            hit_count++;
        }
    }
    if (hit_count == 0)
        return -1;
    if (hit_count == 1) {
        int target = fd->vars[first_hit].scope_level;
        for (int sc = scope_level; sc > 0; sc = fd->scopes[sc].parent) {
            if (sc == target)
                return first_hit;
        }
        return -1;
    }
    for (int sc = scope_level; sc > 0; sc = fd->scopes[sc].parent) {
        for (int i = fd->var_hash_head[h]; i >= 0; i = fd->var_hash_next[i]) {
            if (fd->vars[i].var_name == var_name && fd->vars[i].scope_level == sc)
                return i;
        }
    }
    return -1;
}

/* ============================================================================
 * 2. O(log L) UTF-8-Aware Line/Column Offset Index
 * ============================================================================ */

static void qjs_build_line_starts(JSContext *ctx, const uint8_t *buf, size_t len,
                                  uint32_t **out_arr, int *out_cnt, int8_t *out_ready,
                                  uint8_t *out_all_ascii)
{
    int cap = 64, cnt = 0;
    uint32_t *arr = js_malloc(ctx, (size_t)cap * sizeof(uint32_t));
    if (!arr) {
        *out_ready = -1;
        return;
    }
    arr[cnt++] = 0;
    uint8_t ascii = 1;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = buf[i];
        if (c == '\n') {
            if (cnt == cap) {
                cap *= 2;
                uint32_t *n = js_realloc(ctx, arr, (size_t)cap * sizeof(uint32_t));
                if (!n) {
                    js_free(ctx, arr);
                    *out_ready = -1;
                    return;
                }
                arr = n;
            }
            arr[cnt++] = (uint32_t)(i + 1);
        } else if (c >= 0x80) {
            ascii = 0;
        }
    }
    *out_arr = arr;
    *out_cnt = cnt;
    *out_all_ascii = ascii;
    *out_ready = 1;
}

static int qjs_line_idx_lookup(const uint8_t *buf_start, const uint32_t *line_starts,
                               int line_starts_count, uint8_t all_ascii,
                               const uint8_t *prev_ptr, int prev_line, int prev_col,
                               const uint8_t *ptr, int *pcol_num)
{
    uint32_t off = (uint32_t)(ptr - buf_start);
    int lo = 0, hi = line_starts_count - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) >> 1;
        if (line_starts[mid] <= off)
            lo = mid;
        else
            hi = mid - 1;
    }
    uint32_t ls = line_starts[lo];
    int col_num;
    if (all_ascii) {
        col_num = (int)(off - ls);
    } else if (prev_ptr && lo == prev_line && ptr >= prev_ptr) {
        /* Incremental O(delta) UTF-8 column count on the same line (avoids O(col^2) on huge UTF-8 lines). */
        col_num = prev_col;
        for (const uint8_t *p = prev_ptr; p < ptr; ++p) {
            if (*p < 0x80 || *p >= 0xc0)
                col_num++;
        }
    } else {
        col_num = 0;
        for (const uint8_t *p = buf_start + ls; p < ptr; ++p) {
            if (*p < 0x80 || *p >= 0xc0)
                col_num++;
        }
    }
    *pcol_num = col_num;
    return lo;
}

static int qjs_line_idx_get(GetLineColCache *s, const uint8_t *ptr)
{
    if (s->line_starts_ready == 0 && s->buf_end > s->buf_start) {
        s->lookup_count++;
        /* Only pay the O(N) line-table scan when there are enough lookups or a backward jump */
        if (s->lookup_count < 16 && ptr >= s->ptr && (size_t)(ptr - s->ptr) < 65536)
            return 0;
        qjs_build_line_starts(s->ctx, s->buf_start, (size_t)(s->buf_end - s->buf_start),
                              &s->line_starts, &s->line_starts_count,
                              &s->line_starts_ready, &s->all_ascii);
    }
    if (s->line_starts_ready == 1 && ptr >= s->buf_start && ptr <= s->buf_end) {
        int col_num = 0;
        int line_num = qjs_line_idx_lookup(s->buf_start, s->line_starts, s->line_starts_count,
                                           s->all_ascii, s->ptr, s->line_num, s->col_num,
                                           ptr, &col_num);
        s->ptr = ptr;
        s->line_num = line_num;
        s->col_num = col_num;
        return 1;
    }
    return 0;
}

/* ============================================================================
 * 3. Shared Ref-Counted JSLazySource & Pre-Parser Scratch Pool
 * ============================================================================ */

static JSLazySource *qjs_lazy_source_new(JSContext *ctx, const char *input, size_t input_len,
                                         const char *filename, uint32_t base_line,
                                         uint32_t base_col, BOOL is_module,
                                         BOOL allow_html_comments)
{
    if (input_len > UINT32_MAX - 16u)
        return NULL;
    JSLazySource *src = js_malloc(ctx, sizeof(JSLazySource) + input_len + 1);
    if (!src)
        return NULL;
    src->ref_count = 1;
    src->len = (uint32_t)input_len;
    src->base_line = base_line;
    src->base_col = base_col;
    src->filename = JS_NewAtom(ctx, filename ? filename : "<input>");
    if (src->filename == JS_ATOM_NULL) {
        js_free(ctx, src);
        return NULL;
    }
    src->line_starts = NULL;
    src->line_starts_count = 0;
    src->line_starts_ready = 0;
    src->all_ascii = 1;
    src->strip_source = (ctx->rt->strip_flags & JS_STRIP_SOURCE) != 0;
    src->strip_debug = (ctx->rt->strip_flags & JS_STRIP_DEBUG) != 0;
    src->is_module = is_module ? 1 : 0;
    src->allow_html_comments = allow_html_comments ? 1 : 0;
    memcpy(src->buf, input, input_len);
    src->buf[input_len] = '\0';
    return src;
}

static void qjs_lazy_source_release(JSRuntime *rt, JSLazySource *src)
{
    if (!src)
        return;
    if (--src->ref_count == 0) {
        js_free_rt(rt, src->line_starts);
        JS_FreeAtomRT(rt, src->filename);
        js_free_rt(rt, src);
    }
}

static void qjs_lazy_source_line_col(JSContext *ctx, JSLazySource *src, uint32_t offset,
                                     uint32_t *out_line, uint32_t *out_col)
{
    if (src->line_starts_ready == 0 && src->len > 0) {
        qjs_build_line_starts(ctx, (const uint8_t *)src->buf, src->len,
                              &src->line_starts, &src->line_starts_count,
                              &src->line_starts_ready, &src->all_ascii);
    }
    if (src->line_starts_ready == 1) {
        int col = 0;
        int line = qjs_line_idx_lookup((const uint8_t *)src->buf, src->line_starts,
                                       src->line_starts_count, src->all_ascii,
                                       NULL, -1, 0,
                                       (const uint8_t *)src->buf + offset, &col);
        *out_line = (uint32_t)min_int64((int64_t)line + src->base_line, INT32_MAX - 1);
        *out_col = (uint32_t)min_int64((int64_t)col + (line ? 0 : src->base_col), INT32_MAX - 1);
    } else {
        int col = 0;
        int line = get_line_col(&col, (const uint8_t *)src->buf, offset);
        *out_line = (uint32_t)min_int64((int64_t)line + src->base_line, INT32_MAX - 1);
        *out_col = (uint32_t)min_int64((int64_t)col + (line ? 0 : src->base_col), INT32_MAX - 1);
    }
}

static void qjs_lazy_pool_free(JSContext *ctx, JSLazyPreparsePool *pool)
{
    if (!pool)
        return;
    js_free(ctx, pool->scope_tab);
    pool->scope_tab = NULL;
    pool->scope_cap = 0;
    pool->scope_gen = 0;
}

static void qjs_fd_free_lazy(JSContext *ctx, JSFunctionDef *fd)
{
    js_free(ctx, fd->lazy_ident_hashes);
    fd->lazy_ident_hashes = NULL;
    fd->lazy_ident_count = 0;
    js_free(ctx, fd->lazy_pvar_head);
    js_free(ctx, fd->lazy_pvar_entries);
    fd->lazy_pvar_head = NULL;
    fd->lazy_pvar_entries = NULL;
    fd->lazy_pvar_mask = 0;
    fd->lazy_pvar_count = 0;
}

/* ============================================================================
 * 4. Zero-Allocation Recursive-Descent Spec-Compliant Pre-Parser
 * ============================================================================ */

/* Character class table for fast ASCII lexing */
#define PP_CC_IDENT_START 1
#define PP_CC_IDENT_PART  2
#define PP_CC_DIGIT       4
#define PP_CC_HEX         8
#define PP_CC_WS         16

static const uint8_t pp_cc_tab[256] = {
    ['\t'] = PP_CC_WS, ['\v'] = PP_CC_WS, ['\f'] = PP_CC_WS, [' '] = PP_CC_WS,
    ['$'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['_'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['0'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['1'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['2'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['3'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['4'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['5'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['6'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['7'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['8'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['9'] = PP_CC_IDENT_PART | PP_CC_DIGIT | PP_CC_HEX,
    ['A'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['B'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['C'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['D'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['E'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['F'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['G'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['H'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['I'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['J'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['K'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['L'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['M'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['N'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['O'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['P'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['Q'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['R'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['S'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['T'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['U'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['V'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['W'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['X'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['Y'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['Z'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['a'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['b'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['c'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['d'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['e'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['f'] = PP_CC_IDENT_START | PP_CC_IDENT_PART | PP_CC_HEX,
    ['g'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['h'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['i'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['j'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['k'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['l'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['m'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['n'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['o'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['p'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['q'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['r'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['s'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['t'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['u'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['v'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['w'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['x'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['y'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
    ['z'] = PP_CC_IDENT_START | PP_CC_IDENT_PART,
};

typedef enum {
    PPT_EOF = 0,
    PPT_ERR = 1,
    PPT_NUMBER = 128,
    PPT_STRING,
    PPT_TEMPLATE,
    PPT_TEMPLATE_HEAD,
    PPT_REGEXP,
    PPT_IDENT,
    PPT_PRIVATE_NAME,
    /* Multi-char punctuators */
    PPT_MUL_ASSIGN, PPT_DIV_ASSIGN, PPT_MOD_ASSIGN, PPT_PLUS_ASSIGN, PPT_MINUS_ASSIGN,
    PPT_SHL_ASSIGN, PPT_SAR_ASSIGN, PPT_SHR_ASSIGN, PPT_AND_ASSIGN, PPT_XOR_ASSIGN, PPT_OR_ASSIGN,
    PPT_POW_ASSIGN, PPT_LAND_ASSIGN, PPT_LOR_ASSIGN, PPT_DOUBLE_QUESTION_ASSIGN,
    PPT_DEC, PPT_INC,
    PPT_SHL, PPT_SAR, PPT_SHR,
    PPT_LT_EQ, PPT_GT_EQ, PPT_EQ, PPT_STRICT_EQ, PPT_NEQ, PPT_STRICT_NEQ,
    PPT_LAND, PPT_LOR, PPT_POW, PPT_DOUBLE_QUESTION, PPT_QMARK_DOT,
    PPT_ELLIPSIS, PPT_ARROW,
    /* Reserved keywords */
    PPT_KW_FIRST,
    PPT_NULL = PPT_KW_FIRST, PPT_FALSE, PPT_TRUE,
    PPT_IF, PPT_ELSE, PPT_RETURN, PPT_VAR, PPT_THIS, PPT_DELETE, PPT_VOID,
    PPT_TYPEOF, PPT_NEW, PPT_IN, PPT_INSTANCEOF, PPT_DO, PPT_WHILE, PPT_FOR,
    PPT_BREAK, PPT_CONTINUE, PPT_SWITCH, PPT_CASE, PPT_DEFAULT, PPT_THROW,
    PPT_TRY, PPT_CATCH, PPT_FINALLY, PPT_FUNCTION, PPT_DEBUGGER, PPT_WITH,
    PPT_CLASS, PPT_CONST, PPT_ENUM, PPT_EXPORT, PPT_EXTENDS, PPT_IMPORT, PPT_SUPER,
    /* Strict-mode reserved words */
    PPT_KW_STRICT_FIRST,
    PPT_IMPLEMENTS = PPT_KW_STRICT_FIRST, PPT_INTERFACE, PPT_LET, PPT_PACKAGE,
    PPT_PRIVATE, PPT_PROTECTED, PPT_PUBLIC, PPT_STATIC, PPT_YIELD,
    /* Contextual keyword */
    PPT_AWAIT,
    PPT_KW_LAST = PPT_AWAIT
} PPTokKind;

typedef struct PPToken {
    uint16_t kind;
    uint8_t has_lf_before;
    uint8_t flags; /* bit 0: has_escape, bit 1: octal_or_89, bit 2: legacy_octal_num */
    const uint8_t *ptr;
    uint32_t len;
} PPToken;

#define PP_TF_ESCAPE     1u
#define PP_TF_OCTAL_STR  2u
#define PP_TF_OCTAL_NUM  4u

typedef struct PPPos {
    const uint8_t *p;
    PPToken tok;
} PPPos;

#define PP_MAX_LABELS      32
#define PP_MAX_DEPTH       160
#define PP_IDSET_INLINE_CAP 64
#define PP_MAX_CLASS_DEPTH 16
#define PP_MAX_PRIV_DECLS  128
#define PP_MAX_PRIV_REFS   128

/* LHS / assignment / delete validation bitmask */
#define PP_LHS_SIMPLE         1
#define PP_LHS_DESTR          2
#define PP_LHS_BARE_IDENT     4
#define PP_LHS_STRICT_BAD     8
#define PP_LHS_PRIVATE        16
#define PP_LHS_ASSIGN_DEFAULT 32

typedef struct PPLabel {
    uint64_t hash;
    uint8_t is_iter;
} PPLabel;

typedef struct PPPrivDecl {
    uint64_t hash;
    uint8_t kind; /* 1=field/method, 2=inst-get, 4=inst-set, 8=stat-get, 16=stat-set */
} PPPrivDecl;

typedef struct PPState {
    JSContext *ctx;
    const uint8_t *buf_start;
    const uint8_t *buf_end;
    const uint8_t *p;
    PPToken tok;
    JSLazyPreparsePool *pool;

    int depth;
    uint8_t strict;
    uint8_t in_gen;
    uint8_t in_async;
    uint8_t forbid_yield;
    uint8_t forbid_await;
    uint8_t is_module;
    uint8_t allow_html_comments;
    uint8_t allow_new_target;
    uint8_t allow_super;
    uint8_t allow_super_call;
    uint8_t allow_arguments;
    uint8_t in_static_init;
    uint8_t in_loop;
    uint8_t in_switch;
    uint8_t is_arrow_root;
    uint8_t track_idents;
    uint8_t failed;

    /* Collected flags for outer function / lazy metadata */
    uint8_t root_need_home_object;
    uint8_t has_eval_call;
    uint8_t uses_this;
    uint8_t uses_arguments;
    uint8_t uses_new_target;
    uint8_t uses_super;
    uint8_t uses_super_call;
    uint8_t arrow_depth; /* 0 = inside root function; >0 if root is arrow or nested arrows */

    /* Label stack */
    PPLabel labels[PP_MAX_LABELS];
    int label_count;
    int label_base;

    /* Scope stack for O(1) duplicate decl & param/catch/var-vs-lex collision checks */
    uint32_t cur_scope_id;
    uint32_t cur_func_scope_id;
    uint32_t cur_param_scope_id;
    uint32_t scope_stack[PP_MAX_DEPTH];
    uint8_t scope_is_simple_catch[PP_MAX_DEPTH];
    int scope_sp;
    int func_scope_sp;

    /* Class private-name scope stack */
    PPPrivDecl priv_decls[PP_MAX_PRIV_DECLS];
    uint64_t priv_refs[PP_MAX_PRIV_REFS];
    int class_decl_base[PP_MAX_CLASS_DEPTH];
    int class_ref_base[PP_MAX_CLASS_DEPTH];
    int class_depth;
    int priv_decl_cnt;
    int priv_ref_cnt;

    /* Optional referenced-identifier hash set (only used when track_idents != 0) */
    uint64_t *id_tab;
    uint32_t id_cap;
    uint32_t id_cnt;
    uint64_t id_inline[PP_IDSET_INLINE_CAP];
} PPState;

static inline uint64_t pp_fnv1a(const uint8_t *s, uint32_t len)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)s[i];
        h *= UINT64_C(1099511628211);
    }
    return h ? h : 1;
}

static inline uint64_t pp_fnv1a_atom(JSContext *ctx, JSAtom atom)
{
    const char *s = JS_AtomToCString(ctx, atom);
    if (!s)
        return 0;
    uint64_t h = pp_fnv1a((const uint8_t *)s, (uint32_t)strlen(s));
    JS_FreeCString(ctx, s);
    return h;
}

static inline void pp_record_ident_hash(PPState *ps, uint64_t h)
{
    if (!ps->track_idents)
        return;
    if (!ps->id_tab) {
        ps->id_tab = ps->id_inline;
        ps->id_cap = PP_IDSET_INLINE_CAP;
        memset(ps->id_inline, 0, sizeof(ps->id_inline));
    }
    if ((ps->id_cnt + 1) * 2 > ps->id_cap) {
        uint32_t ncap = ps->id_cap * 2;
        uint64_t *ntab = js_mallocz(ps->ctx, (size_t)ncap * sizeof(uint64_t));
        if (!ntab) {
            ps->failed = 1;
            return;
        }
        uint32_t nmask = ncap - 1;
        for (uint32_t i = 0; i < ps->id_cap; ++i) {
            uint64_t v = ps->id_tab[i];
            if (v) {
                uint32_t slot = (uint32_t)v & nmask;
                while (ntab[slot])
                    slot = (slot + 1) & nmask;
                ntab[slot] = v;
            }
        }
        if (ps->id_tab != ps->id_inline)
            js_free(ps->ctx, ps->id_tab);
        ps->id_tab = ntab;
        ps->id_cap = ncap;
    }
    uint32_t mask = ps->id_cap - 1;
    uint32_t slot = (uint32_t)h & mask;
    while (ps->id_tab[slot]) {
        if (ps->id_tab[slot] == h)
            return;
        slot = (slot + 1) & mask;
    }
    ps->id_tab[slot] = h;
    ps->id_cnt++;
}

static inline void pp_record_ident(PPState *ps, const uint8_t *ptr, uint32_t len)
{
    if (!ps->track_idents)
        return;
    pp_record_ident_hash(ps, pp_fnv1a(ptr, len));
}

/* Scope duplicate check table (reused across all functions via pool->scope_gen) */
static int pp_scope_insert(PPState *ps, uint32_t scope_id, uint64_t hash, uint8_t kind)
{
    /* kind: 1 = lex (let/const/class/param), 2 = var/func */
    JSLazyPreparsePool *pool = ps->pool;
    if (pool->scope_cap == 0) {
        uint32_t cap = 1024;
        pool->scope_tab = js_mallocz(ps->ctx, (size_t)cap * sizeof(JSLazyScopeEntry));
        if (!pool->scope_tab) {
            ps->failed = 1;
            return -1;
        }
        pool->scope_cap = cap;
        pool->scope_used = 0;
        pool->scope_gen = 1;
    }
    if ((pool->scope_used + 1) * 2 > pool->scope_cap) {
        /* Grow table and rehash active entries (those matching current gen) */
        uint32_t ncap = pool->scope_cap * 2;
        if (ncap > (1u << 18)) {
            ps->failed = 1;
            return -1;
        }
        JSLazyScopeEntry *ntab = js_mallocz(ps->ctx, (size_t)ncap * sizeof(JSLazyScopeEntry));
        if (!ntab) {
            ps->failed = 1;
            return -1;
        }
        uint32_t nmask = ncap - 1;
        uint32_t used = 0;
        for (uint32_t i = 0; i < pool->scope_cap; ++i) {
            JSLazyScopeEntry e = pool->scope_tab[i];
            if (e.gen == pool->scope_gen) {
                uint32_t slot = (uint32_t)(e.hash ^ ((uint64_t)e.scope_id * 0x9e3779b97f4a7c15ULL)) & nmask;
                while (ntab[slot].gen == pool->scope_gen)
                    slot = (slot + 1) & nmask;
                ntab[slot] = e;
                used++;
            }
        }
        js_free(ps->ctx, pool->scope_tab);
        pool->scope_tab = ntab;
        pool->scope_cap = ncap;
        pool->scope_used = used;
    }
    uint32_t mask = pool->scope_cap - 1;
    uint32_t slot = (uint32_t)(hash ^ ((uint64_t)scope_id * 0x9e3779b97f4a7c15ULL)) & mask;
    for (;;) {
        JSLazyScopeEntry *e = &pool->scope_tab[slot];
        if (e->gen != pool->scope_gen) {
            e->hash = hash;
            e->scope_id = scope_id;
            e->gen = pool->scope_gen;
            e->kind = kind;
            pool->scope_used++;
            return 0;
        }
        if (e->scope_id == scope_id && e->hash == hash) {
            if (!(kind == e->kind && (kind == 2 || kind == 3))) {
                /* Duplicate lexical declaration or lex/var collision -> let real parser report exact error */
                ps->failed = 1;
                return -1;
            }
            return 0;
        }
        slot = (slot + 1) & mask;
    }
}

static int pp_scope_has(const PPState *ps, uint32_t scope_id, uint64_t hash)
{
    const JSLazyPreparsePool *pool = ps->pool;
    if (!pool->scope_tab || pool->scope_cap == 0 || scope_id == 0)
        return 0;
    uint32_t mask = pool->scope_cap - 1;
    uint32_t slot = (uint32_t)(hash ^ ((uint64_t)scope_id * 0x9e3779b97f4a7c15ULL)) & mask;
    for (;;) {
        const JSLazyScopeEntry *e = &pool->scope_tab[slot];
        if (e->gen != pool->scope_gen)
            return 0;
        if (e->scope_id == scope_id && e->hash == hash)
            return 1;
        slot = (slot + 1) & mask;
    }
}

static inline uint32_t pp_new_scope(PPState *ps)
{
    JSLazyPreparsePool *pool = ps->pool;
    if (++pool->next_scope_id == 0)
        pool->next_scope_id = 1;
    return pool->next_scope_id;
}

static inline int pp_scope_push(PPState *ps, uint32_t scope_id, uint8_t is_simple_catch)
{
    if (ps->scope_sp >= PP_MAX_DEPTH) {
        ps->failed = 1;
        return -1;
    }
    ps->scope_stack[ps->scope_sp] = scope_id;
    ps->scope_is_simple_catch[ps->scope_sp] = is_simple_catch;
    ps->scope_sp++;
    return 0;
}

static inline void pp_scope_pop(PPState *ps)
{
    if (ps->scope_sp > 0)
        ps->scope_sp--;
}

/* Insert a `var` binding across all enclosing block scopes up to the current function body
 * (skipping Annex B simple-catch scopes) so any enclosing/sibling lexical collision is caught. */
static int pp_scope_insert_var(PPState *ps, uint64_t hash)
{
    for (int i = ps->func_scope_sp; i < ps->scope_sp; ++i) {
        if (ps->scope_is_simple_catch[i])
            continue;
        if (pp_scope_insert(ps, ps->scope_stack[i], hash, 2) < 0)
            return -1;
    }
    return 0;
}

/* Insert a lexical binding (`let`/`const`/`class`/block-function) into current scope,
 * checking function-body lexical collisions against parameter bindings as well. */
static int pp_scope_insert_lex(PPState *ps, uint64_t hash, int is_func_decl)
{
    uint8_t knd = is_func_decl ? (ps->strict ? 1 : 3) : 1;
    if (pp_scope_insert(ps, ps->cur_scope_id, hash, knd) < 0)
        return -1;
    if (!is_func_decl && ps->cur_scope_id == ps->cur_func_scope_id && ps->cur_param_scope_id != 0) {
        if (pp_scope_has(ps, ps->cur_param_scope_id, hash)) {
            ps->failed = 1;
            return -1;
        }
    }
    return 0;
}

/* Class private-name scope helpers */
static int pp_class_push(PPState *ps)
{
    if (ps->class_depth >= PP_MAX_CLASS_DEPTH) {
        ps->failed = 1;
        return -1;
    }
    ps->class_decl_base[ps->class_depth] = ps->priv_decl_cnt;
    ps->class_ref_base[ps->class_depth] = ps->priv_ref_cnt;
    ps->class_depth++;
    return 0;
}

static int pp_priv_declare(PPState *ps, const uint8_t *ptr, uint32_t len, uint8_t kind)
{
    if (ps->class_depth <= 0) {
        ps->failed = 1;
        return -1;
    }
    uint64_t h = pp_fnv1a(ptr, len);
    int base = ps->class_decl_base[ps->class_depth - 1];
    for (int i = base; i < ps->priv_decl_cnt; ++i) {
        if (ps->priv_decls[i].hash == h) {
            uint8_t old = ps->priv_decls[i].kind;
            if ((old == 2 && kind == 4) || (old == 4 && kind == 2) ||
                (old == 8 && kind == 16) || (old == 16 && kind == 8)) {
                ps->priv_decls[i].kind = (uint8_t)(old | kind);
                return 0;
            }
            ps->failed = 1;
            return -1;
        }
    }
    if (ps->priv_decl_cnt >= PP_MAX_PRIV_DECLS) {
        ps->failed = 1;
        return -1;
    }
    ps->priv_decls[ps->priv_decl_cnt].hash = h;
    ps->priv_decls[ps->priv_decl_cnt].kind = kind;
    ps->priv_decl_cnt++;
    return 0;
}

static int pp_priv_ref(PPState *ps, const uint8_t *ptr, uint32_t len)
{
    if (ps->class_depth <= 0) {
        /* Private reference outside any class parsed in this lazy body -> fall back safely
           (either resolves against an outer eagerly-parsed class or reports SyntaxError). */
        ps->failed = 1;
        return -1;
    }
    uint64_t h = pp_fnv1a(ptr, len);
    int base = ps->class_ref_base[ps->class_depth - 1];
    for (int i = base; i < ps->priv_ref_cnt; ++i) {
        if (ps->priv_refs[i] == h)
            return 0;
    }
    if (ps->priv_ref_cnt >= PP_MAX_PRIV_REFS) {
        ps->failed = 1;
        return -1;
    }
    ps->priv_refs[ps->priv_ref_cnt++] = h;
    return 0;
}

static int pp_class_pop(PPState *ps)
{
    if (ps->class_depth <= 0)
        return 0;
    ps->class_depth--;
    int dbase = ps->class_decl_base[ps->class_depth];
    int rbase = ps->class_ref_base[ps->class_depth];
    int dcnt = ps->priv_decl_cnt;
    int rcnt = ps->priv_ref_cnt;
    ps->priv_decl_cnt = dbase;

    int write_idx = rbase;
    int outer_rbase = (ps->class_depth > 0) ? ps->class_ref_base[ps->class_depth - 1] : 0;
    for (int ri = rbase; ri < rcnt; ++ri) {
        uint64_t h = ps->priv_refs[ri];
        int found = 0;
        for (int di = dbase; di < dcnt; ++di) {
            if (ps->priv_decls[di].hash == h) {
                found = 1;
                break;
            }
        }
        if (!found) {
            if (ps->class_depth == 0) {
                /* Unresolved private name escaping outermost class in lazy body */
                ps->priv_ref_cnt = rbase;
                ps->failed = 1;
                return -1;
            }
            /* Bubble up to enclosing class (deduplicated) */
            int dup = 0;
            for (int oi = outer_rbase; oi < write_idx; ++oi) {
                if (ps->priv_refs[oi] == h) { dup = 1; break; }
            }
            if (!dup)
                ps->priv_refs[write_idx++] = h;
        }
    }
    ps->priv_ref_cnt = write_idx;
    return 0;
}

static inline int pp_tok_is_strict_eval_or_args(const PPToken *t)
{
    return t->kind == PPT_IDENT &&
           ((t->len == 4 && memcmp(t->ptr, "eval", 4) == 0) ||
            (t->len == 9 && memcmp(t->ptr, "arguments", 9) == 0));
}

static inline uint16_t pp_match_keyword(const uint8_t *s, uint32_t len)
{
    switch (len) {
    case 2:
        if (s[0] == 'i') {
            if (s[1] == 'f') return PPT_IF;
            if (s[1] == 'n') return PPT_IN;
        } else if (s[0] == 'd' && s[1] == 'o') {
            return PPT_DO;
        }
        return PPT_IDENT;
    case 3:
        switch (s[0]) {
        case 'v': if (s[1] == 'a' && s[2] == 'r') return PPT_VAR; break;
        case 'f': if (s[1] == 'o' && s[2] == 'r') return PPT_FOR; break;
        case 'n': if (s[1] == 'e' && s[2] == 'w') return PPT_NEW; break;
        case 't': if (s[1] == 'r' && s[2] == 'y') return PPT_TRY; break;
        case 'l': if (s[1] == 'e' && s[2] == 't') return PPT_LET; break;
        }
        return PPT_IDENT;
    case 4:
        switch (s[0]) {
        case 't':
            if (memcmp(s, "this", 4) == 0) return PPT_THIS;
            if (memcmp(s, "true", 4) == 0) return PPT_TRUE;
            break;
        case 'e':
            if (memcmp(s, "else", 4) == 0) return PPT_ELSE;
            if (memcmp(s, "enum", 4) == 0) return PPT_ENUM;
            break;
        case 'n': if (memcmp(s, "null", 4) == 0) return PPT_NULL; break;
        case 'v': if (memcmp(s, "void", 4) == 0) return PPT_VOID; break;
        case 'c': if (memcmp(s, "case", 4) == 0) return PPT_CASE; break;
        case 'w': if (memcmp(s, "with", 4) == 0) return PPT_WITH; break;
        }
        return PPT_IDENT;
    case 5:
        switch (s[0]) {
        case 'c':
            if (memcmp(s, "const", 5) == 0) return PPT_CONST;
            if (memcmp(s, "class", 5) == 0) return PPT_CLASS;
            if (memcmp(s, "catch", 5) == 0) return PPT_CATCH;
            break;
        case 'f': if (memcmp(s, "false", 5) == 0) return PPT_FALSE; break;
        case 'w': if (memcmp(s, "while", 5) == 0) return PPT_WHILE; break;
        case 'b': if (memcmp(s, "break", 5) == 0) return PPT_BREAK; break;
        case 't': if (memcmp(s, "throw", 5) == 0) return PPT_THROW; break;
        case 's': if (memcmp(s, "super", 5) == 0) return PPT_SUPER; break;
        case 'y': if (memcmp(s, "yield", 5) == 0) return PPT_YIELD; break;
        case 'a': if (memcmp(s, "await", 5) == 0) return PPT_AWAIT; break;
        }
        return PPT_IDENT;
    case 6:
        switch (s[0]) {
        case 'r': if (memcmp(s, "return", 6) == 0) return PPT_RETURN; break;
        case 't': if (memcmp(s, "typeof", 6) == 0) return PPT_TYPEOF; break;
        case 'd': if (memcmp(s, "delete", 6) == 0) return PPT_DELETE; break;
        case 's':
            if (memcmp(s, "switch", 6) == 0) return PPT_SWITCH;
            if (memcmp(s, "static", 6) == 0) return PPT_STATIC;
            break;
        case 'e': if (memcmp(s, "export", 6) == 0) return PPT_EXPORT; break;
        case 'i': if (memcmp(s, "import", 6) == 0) return PPT_IMPORT; break;
        case 'p': if (memcmp(s, "public", 6) == 0) return PPT_PUBLIC; break;
        }
        return PPT_IDENT;
    case 7:
        switch (s[0]) {
        case 'd': if (memcmp(s, "default", 7) == 0) return PPT_DEFAULT; break;
        case 'f': if (memcmp(s, "finally", 7) == 0) return PPT_FINALLY; break;
        case 'e': if (memcmp(s, "extends", 7) == 0) return PPT_EXTENDS; break;
        case 'p':
            if (memcmp(s, "private", 7) == 0) return PPT_PRIVATE;
            if (memcmp(s, "package", 7) == 0) return PPT_PACKAGE;
            break;
        }
        return PPT_IDENT;
    case 8:
        switch (s[0]) {
        case 'f': if (memcmp(s, "function", 8) == 0) return PPT_FUNCTION; break;
        case 'c': if (memcmp(s, "continue", 8) == 0) return PPT_CONTINUE; break;
        case 'd': if (memcmp(s, "debugger", 8) == 0) return PPT_DEBUGGER; break;
        }
        return PPT_IDENT;
    case 9:
        if (s[0] == 'i' && memcmp(s, "interface", 9) == 0) return PPT_INTERFACE;
        if (s[0] == 'p' && memcmp(s, "protected", 9) == 0) return PPT_PROTECTED;
        return PPT_IDENT;
    case 10:
        if (s[0] == 'i') {
            if (memcmp(s, "instanceof", 10) == 0) return PPT_INSTANCEOF;
            if (memcmp(s, "implements", 10) == 0) return PPT_IMPLEMENTS;
        }
        return PPT_IDENT;
    default:
        return PPT_IDENT;
    }
}

static inline int pp_tok_is_str(const PPToken *t, const char *lit, uint32_t len)
{
    return t->kind == PPT_IDENT && !(t->flags & PP_TF_ESCAPE) && t->len == len && memcmp(t->ptr, lit, len) == 0;
}

static int pp_scan_unicode_escape(const uint8_t **pp, const uint8_t *end, uint32_t *out_cp)
{
    const uint8_t *p = *pp;
    if (p >= end || *p != 'u')
        return -1;
    p++;
    if (p < end && *p == '{') {
        p++;
        if (p >= end || !(pp_cc_tab[*p] & PP_CC_HEX))
            return -1;
        uint32_t cp = 0;
        while (p < end && *p != '}') {
            uint8_t c = *p++;
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return -1;
            cp = (cp << 4) | (uint32_t)d;
            if (cp > 0x10FFFF)
                return -1;
        }
        if (p >= end || *p != '}')
            return -1;
        p++;
        *pp = p;
        if (out_cp) *out_cp = cp;
        return 0;
    } else {
        if (p + 4 > end)
            return -1;
        uint32_t cp = 0;
        for (int i = 0; i < 4; ++i) {
            uint8_t c = p[i];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return -1;
            cp = (cp << 4) | (uint32_t)d;
        }
        *pp = p + 4;
        if (out_cp) *out_cp = cp;
        return 0;
    }
}

static int pp_next_token(PPState *ps)
{
    const uint8_t *p = ps->p;
    const uint8_t *end = ps->buf_end;
    uint8_t has_lf = 0;

    if (unlikely(ps->failed)) {
        ps->tok.kind = PPT_ERR;
        return -1;
    }

    /* Skip whitespace and comments */
    for (;;) {
        if (p >= end) {
            ps->p = p;
            ps->tok.kind = PPT_EOF;
            ps->tok.has_lf_before = has_lf;
            ps->tok.flags = 0;
            ps->tok.ptr = p;
            ps->tok.len = 0;
            return 0;
        }
        uint8_t c = *p;
        if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
            p++;
            continue;
        }
        if (c == '\n' || c == '\r') {
            has_lf = 1;
            p++;
            continue;
        }
        if (c == '/') {
            if (p + 1 < end && p[1] == '/') {
                p += 2;
                while (p < end) {
                    uint8_t ch = *p;
                    if (ch == '\n' || ch == '\r')
                        break;
                    if (ch >= 0x80) {
                        const uint8_t *pn;
                        uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                        if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                        if (cp == CP_LS || cp == CP_PS)
                            break;
                        p = pn;
                    } else {
                        p++;
                    }
                }
                continue;
            }
            if (p + 1 < end && p[1] == '*') {
                p += 2;
                int closed = 0;
                while (p < end) {
                    uint8_t ch = *p;
                    if (ch == '*' && p + 1 < end && p[1] == '/') {
                        p += 2;
                        closed = 1;
                        break;
                    }
                    if (ch == '\n' || ch == '\r') {
                        has_lf = 1;
                        p++;
                    } else if (ch >= 0x80) {
                        const uint8_t *pn;
                        uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                        if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                        if (cp == CP_LS || cp == CP_PS)
                            has_lf = 1;
                        p = pn;
                    } else {
                        p++;
                    }
                }
                if (!closed) {
                    ps->failed = 1;
                    return -1;
                }
                continue;
            }
            break;
        }
        if (c == '<' && ps->allow_html_comments && p + 3 < end &&
            p[1] == '!' && p[2] == '-' && p[3] == '-') {
            p += 4;
            while (p < end && *p != '\n' && *p != '\r') {
                if (*p >= 0x80) {
                    const uint8_t *pn;
                    uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                    if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                    if (cp == CP_LS || cp == CP_PS) break;
                    p = pn;
                } else {
                    p++;
                }
            }
            continue;
        }
        if (c == '-' && has_lf && ps->allow_html_comments && p + 2 < end &&
            p[1] == '-' && p[2] == '>') {
            p += 3;
            while (p < end && *p != '\n' && *p != '\r') {
                if (*p >= 0x80) {
                    const uint8_t *pn;
                    uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                    if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                    if (cp == CP_LS || cp == CP_PS) break;
                    p = pn;
                } else {
                    p++;
                }
            }
            continue;
        }
        if (unlikely(c >= 0x80)) {
            const uint8_t *pn;
            uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
            if (cp > 0x10FFFF) {
                ps->failed = 1;
                return -1;
            }
            if (cp == CP_LS || cp == CP_PS) {
                has_lf = 1;
                p = pn;
                continue;
            }
            if (lre_is_space_non_ascii(cp)) {
                p = pn;
                continue;
            }
        }
        break;
    }

    const uint8_t *start = p;
    uint8_t c = *p;
    ps->tok.has_lf_before = has_lf;
    ps->tok.flags = 0;
    ps->tok.ptr = start;

    /* Fast path: ASCII identifier / keyword */
    if (pp_cc_tab[c] & PP_CC_IDENT_START) {
        p++;
        while (p < end && (pp_cc_tab[*p] & PP_CC_IDENT_PART))
            p++;
        if (unlikely(p < end && (*p == '\\' || *p >= 0x80))) {
            /* Extended identifier with Unicode / escape */
            uint8_t esc = 0;
            uint8_t has_non_ascii = 0;
            while (p < end) {
                if (pp_cc_tab[*p] & PP_CC_IDENT_PART) {
                    p++;
                } else if (*p == '\\') {
                    p++;
                    uint32_t cp = 0;
                    if (pp_scan_unicode_escape(&p, end, &cp) < 0 || !lre_js_is_ident_next(cp)) {
                        ps->failed = 1;
                        return -1;
                    }
                    if (cp >= 0x80) has_non_ascii = 1;
                    esc = 1;
                } else if (*p >= 0x80) {
                    const uint8_t *pn;
                    uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                    if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                    if (!lre_js_is_ident_next(cp))
                        break;
                    has_non_ascii = 1;
                    p = pn;
                } else {
                    break;
                }
            }
            ps->p = p;
            ps->tok.len = (uint32_t)(p - start);
            if (esc && !has_non_ascii) {
                /* Pure-ASCII escaped identifier may decode to reserved keyword -> fall back safely */
                ps->failed = 1;
                return -1;
            }
            ps->tok.kind = PPT_IDENT;
            if (esc) ps->tok.flags |= PP_TF_ESCAPE;
            return 0;
        }
        ps->p = p;
        uint32_t len = (uint32_t)(p - start);
        ps->tok.len = len;
        ps->tok.kind = (len >= 2 && len <= 10) ? pp_match_keyword(start, len) : PPT_IDENT;
        return 0;
    }

    /* Fast path: Number literal */
    if ((c >= '0' && c <= '9') || (c == '.' && p + 1 < end && p[1] >= '0' && p[1] <= '9')) {
        uint8_t is_octal = 0;
        if (c == '0' && p + 1 < end) {
            uint8_t c1 = p[1];
            if (c1 == 'x' || c1 == 'X' || c1 == 'o' || c1 == 'O' || c1 == 'b' || c1 == 'B') {
                p += 2;
                int digits = 0;
                int prev_sep = 1;
                while (p < end) {
                    uint8_t d = *p;
                    if (d == '_') {
                        if (prev_sep) { ps->failed = 1; return -1; }
                        prev_sep = 1;
                        p++;
                        continue;
                    }
                    int ok = 0;
                    if (c1 == 'x' || c1 == 'X') ok = (pp_cc_tab[d] & PP_CC_HEX) != 0;
                    else if (c1 == 'o' || c1 == 'O') ok = (d >= '0' && d <= '7');
                    else ok = (d == '0' || d == '1');
                    if (!ok) break;
                    prev_sep = 0;
                    digits++;
                    p++;
                }
                if (digits == 0 || prev_sep) { ps->failed = 1; return -1; }
                if (p < end && *p == 'n') p++;
                if (p < end && ((pp_cc_tab[*p] & PP_CC_IDENT_PART) || *p >= 0x80 || *p == '\\')) {
                    ps->failed = 1;
                    return -1;
                }
                ps->p = p;
                ps->tok.kind = PPT_NUMBER;
                ps->tok.len = (uint32_t)(p - start);
                return 0;
            }
            if (c1 >= '0' && c1 <= '9') {
                is_octal = 1;
                p++;
                while (p < end && *p >= '0' && *p <= '9')
                    p++;
                if (p < end && (*p == '_' || *p == 'n')) { ps->failed = 1; return -1; }
                if (p < end && *p == '.') {
                    /* 08.5 or 07.5: only allowed in sloppy mode if not octal? Wait: 08.5 is invalid in strict mode */
                    if (ps->strict) { ps->failed = 1; return -1; }
                    p++;
                    while (p < end && ((*p >= '0' && *p <= '9') || *p == '_')) p++;
                }
                if (p < end && (*p == 'e' || *p == 'E')) {
                    if (ps->strict) { ps->failed = 1; return -1; }
                    p++;
                    if (p < end && (*p == '+' || *p == '-')) p++;
                    if (p >= end || *p < '0' || *p > '9') { ps->failed = 1; return -1; }
                    while (p < end && *p >= '0' && *p <= '9') p++;
                }
                if (p < end && ((pp_cc_tab[*p] & PP_CC_IDENT_PART) || *p >= 0x80 || *p == '\\')) {
                    ps->failed = 1;
                    return -1;
                }
                ps->p = p;
                ps->tok.kind = PPT_NUMBER;
                ps->tok.flags = is_octal ? PP_TF_OCTAL_NUM : 0;
                ps->tok.len = (uint32_t)(p - start);
                return 0;
            }
            if (c1 == '_') { ps->failed = 1; return -1; }
        }
        int is_float = 0;
        int prev_sep = 0;
        if (c != '.') {
            p++;
            while (p < end) {
                uint8_t d = *p;
                if (d >= '0' && d <= '9') { prev_sep = 0; p++; }
                else if (d == '_') {
                    if (prev_sep) { ps->failed = 1; return -1; }
                    prev_sep = 1; p++;
                } else break;
            }
            if (prev_sep) { ps->failed = 1; return -1; }
        }
        if (p < end && *p == '.') {
            is_float = 1;
            p++;
            prev_sep = 1;
            int has_frac = 0;
            while (p < end) {
                uint8_t d = *p;
                if (d >= '0' && d <= '9') { prev_sep = 0; has_frac = 1; p++; }
                else if (d == '_') {
                    if (prev_sep) { ps->failed = 1; return -1; }
                    prev_sep = 1; p++;
                } else break;
            }
            if (has_frac && prev_sep) { ps->failed = 1; return -1; }
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            is_float = 1;
            p++;
            if (p < end && (*p == '+' || *p == '-')) p++;
            int exp_digits = 0;
            prev_sep = 1;
            while (p < end) {
                uint8_t d = *p;
                if (d >= '0' && d <= '9') { prev_sep = 0; exp_digits++; p++; }
                else if (d == '_') {
                    if (prev_sep) { ps->failed = 1; return -1; }
                    prev_sep = 1; p++;
                } else break;
            }
            if (exp_digits == 0 || prev_sep) { ps->failed = 1; return -1; }
        }
        if (p < end && *p == 'n') {
            if (is_float) { ps->failed = 1; return -1; }
            p++;
        }
        if (p < end && ((pp_cc_tab[*p] & PP_CC_IDENT_PART) || *p >= 0x80 || *p == '\\')) {
            ps->failed = 1;
            return -1;
        }
        ps->p = p;
        ps->tok.kind = PPT_NUMBER;
        ps->tok.len = (uint32_t)(p - start);
        return 0;
    }

    /* Fast path: String literal */
    if (c == '"' || c == '\'') {
        uint8_t quote = c;
        uint8_t tflags = 0;
        p++;
        while (p < end) {
            uint8_t ch = *p++;
            if (ch == quote) {
                ps->p = p;
                ps->tok.kind = PPT_STRING;
                ps->tok.flags = tflags;
                ps->tok.len = (uint32_t)(p - start);
                return 0;
            }
            if (ch == '\n' || ch == '\r') {
                ps->failed = 1;
                return -1;
            }
            if (ch == '\\') {
                tflags |= PP_TF_ESCAPE;
                if (p >= end) { ps->failed = 1; return -1; }
                uint8_t e = *p++;
                if (e == '\r') {
                    if (p < end && *p == '\n') p++;
                } else if (e == 'x') {
                    if (p + 2 > end || !(pp_cc_tab[p[0]] & PP_CC_HEX) || !(pp_cc_tab[p[1]] & PP_CC_HEX)) {
                        ps->failed = 1;
                        return -1;
                    }
                    p += 2;
                } else if (e == 'u') {
                    p--;
                    if (pp_scan_unicode_escape(&p, end, NULL) < 0) {
                        ps->failed = 1;
                        return -1;
                    }
                } else if (e >= '0' && e <= '9') {
                    if (e == '0') {
                        if (p < end && *p >= '0' && *p <= '9')
                            tflags |= PP_TF_OCTAL_STR;
                    } else {
                        tflags |= PP_TF_OCTAL_STR;
                    }
                } else if (e >= 0x80) {
                    const uint8_t *pn;
                    uint32_t cp = unicode_from_utf8(p - 1, (int)(end - (p - 1)), &pn);
                    if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                    p = pn;
                }
            } else if (unlikely(ch >= 0x80)) {
                const uint8_t *pn;
                uint32_t cp = unicode_from_utf8(p - 1, (int)(end - (p - 1)), &pn);
                if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                p = pn;
            }
        }
        ps->failed = 1;
        return -1;
    }

    /* Template literal start (`) */
    if (c == '`') {
        ps->tok.kind = '`';
        ps->tok.len = 1;
        ps->p = p + 1;
        return 0;
    }

    /* Private identifier (#ident) */
    if (c == '#') {
        p++;
        if (p >= end) { ps->failed = 1; return -1; }
        if (pp_cc_tab[*p] & PP_CC_IDENT_START) {
            p++;
            while (p < end && (pp_cc_tab[*p] & PP_CC_IDENT_PART))
                p++;
            if (p < end && (*p == '\\' || *p >= 0x80)) { ps->failed = 1; return -1; }
        } else {
            ps->failed = 1;
            return -1;
        }
        ps->p = p;
        ps->tok.kind = PPT_PRIVATE_NAME;
        ps->tok.len = (uint32_t)(p - start);
        return 0;
    }

    /* Unicode identifier start or backslash escape identifier */
    if (unlikely(c >= 0x80 || c == '\\')) {
        uint8_t esc = 0;
        uint8_t has_non_ascii = 0;
        if (c == '\\') {
            p++;
            uint32_t cp = 0;
            if (pp_scan_unicode_escape(&p, end, &cp) < 0 || !lre_js_is_ident_first(cp)) {
                ps->failed = 1;
                return -1;
            }
            esc = 1;
            if (cp >= 0x80) has_non_ascii = 1;
        } else {
            const uint8_t *pn;
            uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
            if (cp > 0x10FFFF || !lre_js_is_ident_first(cp)) {
                ps->failed = 1;
                return -1;
            }
            has_non_ascii = 1;
            p = pn;
        }
        while (p < end) {
            if (pp_cc_tab[*p] & PP_CC_IDENT_PART) {
                p++;
            } else if (*p >= 0x80) {
                const uint8_t *pn;
                uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                if (!lre_js_is_ident_next(cp)) break;
                has_non_ascii = 1;
                p = pn;
            } else if (*p == '\\') {
                p++;
                uint32_t cp = 0;
                if (pp_scan_unicode_escape(&p, end, &cp) < 0 || !lre_js_is_ident_next(cp)) {
                    ps->failed = 1;
                    return -1;
                }
                esc = 1;
                if (cp >= 0x80) has_non_ascii = 1;
            } else {
                break;
            }
        }
        if (esc && !has_non_ascii) {
            /* Pure-ASCII escaped identifier may decode to reserved keyword -> fall back safely */
            ps->failed = 1;
            return -1;
        }
        ps->p = p;
        ps->tok.kind = PPT_IDENT;
        if (esc) ps->tok.flags |= PP_TF_ESCAPE;
        ps->tok.len = (uint32_t)(p - start);
        return 0;
    }

    /* Punctuators */
    p++;
    uint16_t kind = c;
    uint8_t c1 = (p < end) ? *p : 0;
    switch (c) {
    case '(': case ')': case '{': case '}': case '[': case ']':
    case ';': case ',': case ':': case '~':
        break;
    case '.':
        if (c1 == '.' && p + 1 < end && p[1] == '.') { p += 2; kind = PPT_ELLIPSIS; }
        break;
    case '=':
        if (c1 == '=') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_STRICT_EQ; }
            else kind = PPT_EQ;
        } else if (c1 == '>') {
            p++; kind = PPT_ARROW;
        }
        break;
    case '!':
        if (c1 == '=') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_STRICT_NEQ; }
            else kind = PPT_NEQ;
        }
        break;
    case '+':
        if (c1 == '+') { p++; kind = PPT_INC; }
        else if (c1 == '=') { p++; kind = PPT_PLUS_ASSIGN; }
        break;
    case '-':
        if (c1 == '-') { p++; kind = PPT_DEC; }
        else if (c1 == '=') { p++; kind = PPT_MINUS_ASSIGN; }
        break;
    case '*':
        if (c1 == '*') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_POW_ASSIGN; }
            else kind = PPT_POW;
        } else if (c1 == '=') {
            p++; kind = PPT_MUL_ASSIGN;
        }
        break;
    case '/':
        if (c1 == '=') { p++; kind = PPT_DIV_ASSIGN; }
        break;
    case '%':
        if (c1 == '=') { p++; kind = PPT_MOD_ASSIGN; }
        break;
    case '<':
        if (c1 == '<') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_SHL_ASSIGN; }
            else kind = PPT_SHL;
        } else if (c1 == '=') {
            p++; kind = PPT_LT_EQ;
        }
        break;
    case '>':
        if (c1 == '>') {
            p++;
            if (p < end && *p == '>') {
                p++;
                if (p < end && *p == '=') { p++; kind = PPT_SHR_ASSIGN; }
                else kind = PPT_SHR;
            } else if (p < end && *p == '=') {
                p++; kind = PPT_SAR_ASSIGN;
            } else {
                kind = PPT_SAR;
            }
        } else if (c1 == '=') {
            p++; kind = PPT_GT_EQ;
        }
        break;
    case '&':
        if (c1 == '&') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_LAND_ASSIGN; }
            else kind = PPT_LAND;
        } else if (c1 == '=') {
            p++; kind = PPT_AND_ASSIGN;
        }
        break;
    case '|':
        if (c1 == '|') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_LOR_ASSIGN; }
            else kind = PPT_LOR;
        } else if (c1 == '=') {
            p++; kind = PPT_OR_ASSIGN;
        }
        break;
    case '^':
        if (c1 == '=') { p++; kind = PPT_XOR_ASSIGN; }
        break;
    case '?':
        if (c1 == '?') {
            p++;
            if (p < end && *p == '=') { p++; kind = PPT_DOUBLE_QUESTION_ASSIGN; }
            else kind = PPT_DOUBLE_QUESTION;
        } else if (c1 == '.' && !(p + 1 < end && p[1] >= '0' && p[1] <= '9')) {
            p++; kind = PPT_QMARK_DOT;
        }
        break;
    default:
        ps->failed = 1;
        return -1;
    }

    ps->p = p;
    ps->tok.kind = kind;
    ps->tok.len = (uint32_t)(p - start);
    return 0;
}

static int pp_scan_regexp(PPState *ps)
{
    /* ps->tok.ptr points to the opening '/' (whether lexed as '/' or '/=') */
    const uint8_t *p = ps->tok.ptr + 1;
    const uint8_t *end = ps->buf_end;
    const uint8_t *body_start = p;
    int in_class = 0;

    for (;;) {
        if (p >= end) { ps->failed = 1; return -1; }
        uint8_t c = *p++;
        if (c == '\n' || c == '\r') { ps->failed = 1; return -1; }
        if (c == '/' && !in_class)
            break;
        if (c == '[') {
            in_class = 1;
        } else if (c == ']') {
            in_class = 0;
        } else if (c == '\\') {
            if (p >= end) { ps->failed = 1; return -1; }
            uint8_t e = *p++;
            if (e == '\n' || e == '\r') { ps->failed = 1; return -1; }
            if (e >= 0x80) {
                const uint8_t *pn;
                uint32_t cp = unicode_from_utf8(p - 1, (int)(end - (p - 1)), &pn);
                if (cp > 0x10FFFF || cp == CP_LS || cp == CP_PS) { ps->failed = 1; return -1; }
                p = pn;
            }
        } else if (c >= 0x80) {
            const uint8_t *pn;
            uint32_t cp = unicode_from_utf8(p - 1, (int)(end - (p - 1)), &pn);
            if (cp > 0x10FFFF || cp == CP_LS || cp == CP_PS) { ps->failed = 1; return -1; }
            p = pn;
        }
    }
    const uint8_t *body_end = p - 1;
    const uint8_t *flags_start = p;
    int re_flags = 0;
    while (p < end) {
        uint8_t c = *p;
        if (c >= 0x80) {
            const uint8_t *pn;
            uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
            if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
            if (!lre_js_is_ident_next(cp)) break;
            /* Non-ASCII regexp flag is invalid */
            ps->failed = 1;
            return -1;
        }
        if (!(pp_cc_tab[c] & PP_CC_IDENT_PART))
            break;
        int bit = 0;
        switch (c) {
        case 'g': bit = LRE_FLAG_GLOBAL; break;
        case 'i': bit = LRE_FLAG_IGNORECASE; break;
        case 'm': bit = LRE_FLAG_MULTILINE; break;
        case 's': bit = LRE_FLAG_DOTALL; break;
        case 'u': bit = LRE_FLAG_UNICODE; break;
        case 'v': bit = LRE_FLAG_UNICODE_SETS; break;
        case 'y': bit = LRE_FLAG_STICKY; break;
        case 'd': bit = LRE_FLAG_INDICES; break;
        default: ps->failed = 1; return -1;
        }
        if (re_flags & bit) { ps->failed = 1; return -1; }
        re_flags |= bit;
        p++;
    }
    if ((re_flags & LRE_FLAG_UNICODE) && (re_flags & LRE_FLAG_UNICODE_SETS)) {
        ps->failed = 1;
        return -1;
    }
    /* Validate RegExp pattern via lre_compile (requires NUL-terminated buffer). */
    {
        int bc_len = 0;
        char err_msg[64];
        size_t pat_len = (size_t)(body_end - body_start);
        char stack_pat[256];
        char *pat_buf = (pat_len < sizeof(stack_pat)) ? stack_pat : js_malloc(ps->ctx, pat_len + 1);
        if (!pat_buf) {
            ps->failed = 1;
            return -1;
        }
        memcpy(pat_buf, body_start, pat_len);
        pat_buf[pat_len] = '\0';
        uint8_t *bc = js_lazy_lre_compile(&bc_len, err_msg, sizeof(err_msg),
                                          pat_buf, pat_len, re_flags, ps->ctx);
        if (pat_buf != stack_pat)
            js_free(ps->ctx, pat_buf);
        if (!bc) {
            /* May be valid UTF-16/surrogate case or real SyntaxError -> let real parser verify */
            ps->failed = 1;
            return -1;
        }
        js_free(ps->ctx, bc);
    }
    (void)flags_start;
    ps->p = p;
    return pp_next_token(ps);
}

static int pp_scan_template_part(PPState *ps, int is_tagged)
{
    /* ps->p points right after '`' or '}' */
    const uint8_t *p = ps->p;
    const uint8_t *end = ps->buf_end;
    while (p < end) {
        uint8_t c = *p++;
        if (c == '`') {
            ps->p = p;
            ps->tok.kind = PPT_TEMPLATE;
            return 0;
        }
        if (c == '$' && p < end && *p == '{') {
            p++;
            ps->p = p;
            ps->tok.kind = PPT_TEMPLATE_HEAD;
            return 0;
        }
        if (c == '\\') {
            if (p >= end) { ps->failed = 1; return -1; }
            uint8_t e = *p++;
            if (e == '\r') {
                if (p < end && *p == '\n') p++;
            } else if (!is_tagged) {
                if (e == 'x') {
                    if (p + 2 > end || !(pp_cc_tab[p[0]] & PP_CC_HEX) || !(pp_cc_tab[p[1]] & PP_CC_HEX)) {
                        ps->failed = 1;
                        return -1;
                    }
                    p += 2;
                } else if (e == 'u') {
                    p--;
                    if (pp_scan_unicode_escape(&p, end, NULL) < 0) {
                        ps->failed = 1;
                        return -1;
                    }
                } else if (e >= '0' && e <= '9') {
                    if (e != '0' || (p < end && *p >= '0' && *p <= '9')) {
                        ps->failed = 1;
                        return -1;
                    }
                }
            }
            if (e >= 0x80) {
                const uint8_t *pn;
                uint32_t cp = unicode_from_utf8(p - 1, (int)(end - (p - 1)), &pn);
                if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
                p = pn;
            }
        } else if (c >= 0x80) {
            const uint8_t *pn;
            uint32_t cp = unicode_from_utf8(p - 1, (int)(end - (p - 1)), &pn);
            if (cp > 0x10FFFF) { ps->failed = 1; return -1; }
            p = pn;
        }
    }
    ps->failed = 1;
    return -1;
}

static inline PPPos pp_save(const PPState *ps)
{
    PPPos pos;
    pos.p = ps->p;
    pos.tok = ps->tok;
    return pos;
}

static inline void pp_restore(PPState *ps, const PPPos *pos)
{
    ps->p = pos->p;
    ps->tok = pos->tok;
}

static inline int pp_expect(PPState *ps, uint16_t kind)
{
    if (ps->tok.kind != kind) {
        ps->failed = 1;
        return -1;
    }
    return pp_next_token(ps);
}

static inline int pp_expect_semi(PPState *ps)
{
    if (ps->tok.kind == ';')
        return pp_next_token(ps);
    if (ps->tok.kind == '}' || ps->tok.kind == PPT_EOF || ps->tok.has_lf_before)
        return 0;
    ps->failed = 1;
    return -1;
}

static inline int pp_is_ident_tok(const PPState *ps, uint16_t k)
{
    if (k == PPT_IDENT)
        return 1;
    if (k >= PPT_KW_STRICT_FIRST && k < PPT_AWAIT) {
        if (ps->strict)
            return 0;
        if (k == PPT_YIELD && (ps->in_gen || ps->forbid_yield))
            return 0;
        return 1;
    }
    if (k == PPT_AWAIT)
        return !(ps->in_async || ps->forbid_await || ps->is_module);
    return 0;
}

static inline int pp_check_binding_ident(PPState *ps, const PPToken *t)
{
    if (!pp_is_ident_tok(ps, t->kind)) {
        ps->failed = 1;
        return -1;
    }
    if (ps->strict && t->kind == PPT_IDENT) {
        if ((t->len == 4 && memcmp(t->ptr, "eval", 4) == 0) ||
            (t->len == 9 && memcmp(t->ptr, "arguments", 9) == 0)) {
            ps->failed = 1;
            return -1;
        }
    }
    return 0;
}

static inline int pp_is_prop_name_tok(uint16_t k)
{
    return k == PPT_IDENT || k == PPT_STRING || k == PPT_NUMBER ||
           (k >= PPT_KW_FIRST && k <= PPT_KW_LAST);
}

/* Forward declarations for recursive descent */
static int pp_parse_expr(PPState *ps, int allow_in);
static int pp_parse_assign_expr(PPState *ps, int allow_in, int *out_lhs_flags, int *out_has_cover);
static int pp_parse_postfix_expr(PPState *ps, int allow_call, int *out_lhs_flags, int *out_has_cover);
static int pp_parse_statement(PPState *ps, int allow_decl);
static int pp_parse_block(PPState *ps, uint32_t scope_id, int already_pushed);
static int pp_parse_class(PPState *ps, int is_expr);
static int pp_parse_func_tail(PPState *ps, int is_expr, int is_arrow, int is_method,
                              int is_getter, int is_setter, int is_gen, int is_async,
                              int is_derived_ctor, int has_home_obj, int is_static_init,
                              const PPToken *func_name_tok,
                              int *out_defined_args, int *out_simple_params,
                              uint8_t *out_strict);

/* Check if `(...)` starting at current '(' is immediately followed by `=>` (no LF).
 * Uses early-bailout parameter grammar filtering so non-arrow parenthesized expressions
 * like `(0, e.foo)(a)` or `(e.bar(x, y))` reject in 1-2 tokens instead of O(depth * N). */
static int pp_is_arrow_parens_ex(PPState *ps, int *out_is_block)
{
    if (out_is_block) *out_is_block = 0;
    /* Ultra-fast 1-byte check for empty `()=>` or clearly non-param starts `(0...`, `(!...`, `((...`, `("...` */
    if (ps->p < ps->buf_end) {
        uint8_t c0 = *ps->p;
        if (c0 == ')') {
            if (ps->p + 2 < ps->buf_end && ps->p[1] == '=' && ps->p[2] == '>') {
                if (out_is_block) {
                    const uint8_t *q = ps->p + 3;
                    while (q < ps->buf_end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
                    if (q < ps->buf_end && *q == '{') *out_is_block = 1;
                }
                return 1;
            }
            if (ps->p + 1 < ps->buf_end && ps->p[1] != ' ' && ps->p[1] != '\t' && ps->p[1] != '/')
                return 0;
        } else if ((c0 >= '0' && c0 <= '9') || c0 == '"' || c0 == '\'' || c0 == '!' ||
                   c0 == '-' || c0 == '+' || c0 == '~' || c0 == '(' || c0 == '`') {
            return 0;
        }
    }

    PPPos saved = pp_save(ps);
    int depth = 1;
    int brace_depth = 0;
    int bracket_depth = 0;
    int in_default = 0;
    if (pp_next_token(ps) < 0) {
        ps->failed = 0;
        pp_restore(ps, &saved);
        return 0;
    }
    /* First token inside `(` MUST be `)`, `...`, `{`, `[`, or an identifier */
    {
        uint16_t k0 = ps->tok.kind;
        if (k0 != ')' && k0 != PPT_ELLIPSIS && k0 != '{' && k0 != '[' && !pp_is_ident_tok(ps, k0))
            goto no_arrow;
    }
    int last_was_expr = 0;
    while (depth > 0 && ps->tok.kind != PPT_EOF) {
        uint16_t k = ps->tok.kind;
        if (k == '(') {
            if (depth == 1 && brace_depth == 0 && bracket_depth == 0 && !in_default)
                goto no_arrow; /* `(a(b))` cannot be arrow params */
            depth++;
            last_was_expr = 0;
        } else if (k == ')') {
            depth--;
            last_was_expr = 1;
            if (depth == 0) break;
        } else if (k == '{') {
            brace_depth++;
            last_was_expr = 0;
        } else if (k == '}') {
            if (brace_depth > 0) brace_depth--;
            last_was_expr = 1;
        } else if (k == '[') {
            if (depth == 1 && brace_depth == 0 && bracket_depth == 0 && !in_default && last_was_expr)
                goto no_arrow; /* `(a[b])` cannot be arrow params */
            bracket_depth++;
            last_was_expr = 0;
        } else if (k == ']') {
            if (bracket_depth > 0) bracket_depth--;
            last_was_expr = 1;
        } else if (depth == 1 && brace_depth == 0 && bracket_depth == 0) {
            if (k == ',') {
                in_default = 0;
                last_was_expr = 0;
            } else if (k == '=') {
                in_default = 1;
                last_was_expr = 0;
            } else if (!in_default) {
                /* Top-level param list outside `= default`: only `...` or ident allowed! */
                if (k == PPT_ELLIPSIS) {
                    last_was_expr = 0;
                } else if (pp_is_ident_tok(ps, k)) {
                    if (last_was_expr) goto no_arrow; /* two idents without comma */
                    last_was_expr = 1;
                } else {
                    /* Any `.`, `+`, `-`, `&&`, `||`, `?`, `==`, etc. -> NOT arrow params! */
                    goto no_arrow;
                }
            } else if (k == '`') {
                goto handle_tpl;
            } else if ((k == '/' || k == PPT_DIV_ASSIGN) && !last_was_expr) {
                goto handle_re;
            } else {
                last_was_expr = (k == PPT_IDENT || k == PPT_NUMBER || k == PPT_STRING ||
                                 k == PPT_TRUE || k == PPT_FALSE || k == PPT_NULL ||
                                 k == PPT_THIS || k == ']' || k == PPT_INC || k == PPT_DEC);
            }
        } else if (k == '`') {
        handle_tpl:
            for (;;) {
                if (pp_scan_template_part(ps, 1) < 0) goto no_arrow;
                if (ps->tok.kind == PPT_TEMPLATE) break;
                int bd = 1;
                if (pp_next_token(ps) < 0) goto no_arrow;
                while (bd > 0 && ps->tok.kind != PPT_EOF) {
                    if (ps->tok.kind == '{') bd++;
                    else if (ps->tok.kind == '}') { bd--; if (bd == 0) break; }
                    else if (ps->tok.kind == '`' || ps->tok.kind == '/' || ps->tok.kind == PPT_DIV_ASSIGN)
                        goto no_arrow;
                    if (pp_next_token(ps) < 0) goto no_arrow;
                }
                if (bd != 0) goto no_arrow;
            }
            last_was_expr = 1;
        } else if ((k == '/' || k == PPT_DIV_ASSIGN) && !last_was_expr) {
        handle_re:
            if (pp_scan_regexp(ps) < 0) goto no_arrow;
            last_was_expr = 1;
            continue;
        } else {
            last_was_expr = (k == PPT_IDENT || k == PPT_NUMBER || k == PPT_STRING ||
                             k == PPT_TRUE || k == PPT_FALSE || k == PPT_NULL ||
                             k == PPT_THIS || k == ']' || k == PPT_INC || k == PPT_DEC);
        }
        if (pp_next_token(ps) < 0) goto no_arrow;
    }
    if (depth != 0) goto no_arrow;
    if (pp_next_token(ps) < 0) goto no_arrow;
    int res = (ps->tok.kind == PPT_ARROW && !ps->tok.has_lf_before);
    if (res && out_is_block) {
        if (pp_next_token(ps) == 0 && ps->tok.kind == '{')
            *out_is_block = 1;
    }
    pp_restore(ps, &saved);
    return res;

no_arrow:
    ps->failed = 0;
    pp_restore(ps, &saved);
    return 0;
}

static inline int pp_is_arrow_parens(PPState *ps)
{
    return pp_is_arrow_parens_ex(ps, NULL);
}

/* mode: 0 = direct scope_id (param/catch), 1 = lex (let/const), 2 = var */
static int pp_bind_insert(PPState *ps, int mode, uint32_t scope_id, uint8_t decl_kind,
                          const PPToken *tok, int is_param, int check_dup_param)
{
    if (mode == 1 && tok->kind == PPT_LET) {
        ps->failed = 1;
        return -1;
    }
    if (pp_check_binding_ident(ps, tok) < 0)
        return -1;
    if (is_param && tok->kind == PPT_YIELD && ps->in_gen) { ps->failed = 1; return -1; }
    if (is_param && tok->kind == PPT_AWAIT && ps->in_async) { ps->failed = 1; return -1; }
    uint64_t h = pp_fnv1a(tok->ptr, tok->len);
    if (mode == 2) {
        return pp_scope_insert_var(ps, h);
    } else if (mode == 1) {
        return pp_scope_insert_lex(ps, h, 0);
    } else if (scope_id) {
        uint8_t knd = (is_param && !check_dup_param) ? 2 : decl_kind;
        return pp_scope_insert(ps, scope_id, h, knd);
    }
    return 0;
}

static int pp_parse_binding_pattern(PPState *ps, int mode, uint32_t scope_id, uint8_t decl_kind,
                                    int is_param, int check_dup_param,
                                    int *out_simple, int *out_has_init)
{
    if (unlikely(++ps->depth > PP_MAX_DEPTH || ((ps->depth & 15) == 0 && js_check_stack_overflow(ps->ctx->rt, 0)))) {
        ps->failed = 1;
        return -1;
    }
    uint16_t k = ps->tok.kind;
    if (k == '[') {
        if (out_simple) *out_simple = 0;
        if (pp_next_token(ps) < 0) goto fail;
        while (ps->tok.kind != ']') {
            if (ps->tok.kind == ',') {
                if (pp_next_token(ps) < 0) goto fail;
                continue;
            }
            int rest = 0;
            if (ps->tok.kind == PPT_ELLIPSIS) {
                rest = 1;
                if (pp_next_token(ps) < 0) goto fail;
            }
            if (pp_parse_binding_pattern(ps, mode, scope_id, decl_kind, is_param, check_dup_param,
                                         out_simple, NULL) < 0)
                goto fail;
            if (!rest && ps->tok.kind == '=') {
                if (pp_next_token(ps) < 0) goto fail;
                if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
            }
            if (rest) {
                if (ps->tok.kind != ']') { ps->failed = 1; goto fail; }
                break;
            }
            if (ps->tok.kind == ',') {
                if (pp_next_token(ps) < 0) goto fail;
            } else {
                break;
            }
        }
        if (pp_expect(ps, ']') < 0) goto fail;
    } else if (k == '{') {
        if (out_simple) *out_simple = 0;
        if (pp_next_token(ps) < 0) goto fail;
        while (ps->tok.kind != '}') {
            if (ps->tok.kind == PPT_ELLIPSIS) {
                if (pp_next_token(ps) < 0) goto fail;
                if (pp_bind_insert(ps, mode, scope_id, decl_kind, &ps->tok, is_param, check_dup_param) < 0)
                    goto fail;
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind != '}') { ps->failed = 1; goto fail; }
                break;
            }
            if (ps->tok.kind == '[') {
                if (pp_next_token(ps) < 0) goto fail;
                if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                if (pp_expect(ps, ']') < 0) goto fail;
                if (pp_expect(ps, ':') < 0) goto fail;
                if (pp_parse_binding_pattern(ps, mode, scope_id, decl_kind, is_param, check_dup_param,
                                             out_simple, NULL) < 0)
                    goto fail;
            } else if (pp_is_prop_name_tok(ps->tok.kind)) {
                PPToken key = ps->tok;
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind == ':') {
                    if (pp_next_token(ps) < 0) goto fail;
                    if (pp_parse_binding_pattern(ps, mode, scope_id, decl_kind, is_param, check_dup_param,
                                                 out_simple, NULL) < 0)
                        goto fail;
                } else {
                    if (pp_bind_insert(ps, mode, scope_id, decl_kind, &key, is_param, check_dup_param) < 0)
                        goto fail;
                }
            } else {
                ps->failed = 1;
                goto fail;
            }
            if (ps->tok.kind == '=') {
                if (pp_next_token(ps) < 0) goto fail;
                if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
            }
            if (ps->tok.kind == ',') {
                if (pp_next_token(ps) < 0) goto fail;
            } else {
                break;
            }
        }
        if (pp_expect(ps, '}') < 0) goto fail;
    } else {
        if (pp_bind_insert(ps, mode, scope_id, decl_kind, &ps->tok, is_param, check_dup_param) < 0)
            goto fail;
        if (pp_next_token(ps) < 0) goto fail;
    }
    if (out_has_init)
        *out_has_init = (ps->tok.kind == '=');
    ps->depth--;
    return 0;
fail:
    ps->depth--;
    return -1;
}

static int pp_parse_template(PPState *ps, int is_tagged)
{
    /* Current token is '`' */
    for (;;) {
        if (pp_scan_template_part(ps, is_tagged) < 0)
            return -1;
        if (ps->tok.kind == PPT_TEMPLATE)
            return pp_next_token(ps);
        /* PPT_TEMPLATE_HEAD: parse ${ expr } */
        if (pp_next_token(ps) < 0)
            return -1;
        if (pp_parse_expr(ps, 1) < 0)
            return -1;
        if (ps->tok.kind != '}') {
            ps->failed = 1;
            return -1;
        }
        /* ps->p already points right after '}' */
    }
}

static int pp_parse_object_literal(PPState *ps, int *out_valid_destr, int *out_has_cover)
{
    int valid_destr = 1;
    int has_cover = 0;
    int has_proto = 0;
    if (pp_expect(ps, '{') < 0)
        return -1;
    while (ps->tok.kind != '}') {
        if (ps->tok.kind == PPT_ELLIPSIS) {
            if (pp_next_token(ps) < 0) return -1;
            int rf = 0;
            if (pp_parse_assign_expr(ps, 1, &rf, NULL) < 0) return -1;
            if (!(rf & PP_LHS_SIMPLE) || (ps->strict && (rf & PP_LHS_STRICT_BAD)))
                valid_destr = 0;
            /* Rest element in object destructuring must be last with no trailing comma */
            if (ps->tok.kind != '}')
                valid_destr = 0;
        } else {
            int is_async = 0, is_gen = 0, is_get = 0, is_set = 0;
            int is_computed = 0;
            PPToken key = ps->tok;
            if (pp_tok_is_str(&ps->tok, "async", 5)) {
                PPPos saved = pp_save(ps);
                if (pp_next_token(ps) < 0) return -1;
                if (!ps->tok.has_lf_before &&
                    (ps->tok.kind == '*' || ps->tok.kind == '[' || pp_is_prop_name_tok(ps->tok.kind)) &&
                    ps->tok.kind != ':' && ps->tok.kind != '(' && ps->tok.kind != ',' &&
                    ps->tok.kind != '}' && ps->tok.kind != '=') {
                    is_async = 1;
                } else {
                    pp_restore(ps, &saved);
                }
            }
            if (ps->tok.kind == '*') {
                is_gen = 1;
                if (pp_next_token(ps) < 0) return -1;
            }
            if (!is_async && !is_gen &&
                (pp_tok_is_str(&ps->tok, "get", 3) || pp_tok_is_str(&ps->tok, "set", 3))) {
                int maybe_get = (ps->tok.ptr[0] == 'g');
                PPPos saved = pp_save(ps);
                if (pp_next_token(ps) < 0) return -1;
                if (ps->tok.kind == '[' || pp_is_prop_name_tok(ps->tok.kind)) {
                    is_get = maybe_get;
                    is_set = !maybe_get;
                } else {
                    pp_restore(ps, &saved);
                }
            }
            key = ps->tok;
            if (ps->tok.kind == '[') {
                is_computed = 1;
                if (pp_next_token(ps) < 0) return -1;
                if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) return -1;
                if (pp_expect(ps, ']') < 0) return -1;
            } else if (pp_is_prop_name_tok(ps->tok.kind)) {
                if (ps->strict && ps->tok.kind == PPT_STRING && (ps->tok.flags & PP_TF_OCTAL_STR)) {
                    ps->failed = 1;
                    return -1;
                }
                if (ps->strict && ps->tok.kind == PPT_NUMBER && (ps->tok.flags & PP_TF_OCTAL_NUM)) {
                    ps->failed = 1;
                    return -1;
                }
                if (pp_next_token(ps) < 0) return -1;
            } else {
                ps->failed = 1;
                return -1;
            }

            if (is_async || is_gen || is_get || is_set || ps->tok.kind == '(') {
                valid_destr = 0;
                if (ps->tok.kind != '(') { ps->failed = 1; return -1; }
                if (pp_parse_func_tail(ps, 1, 0, 1, is_get, is_set, is_gen, is_async,
                                       0, 1, 0, NULL, NULL, NULL, NULL) < 0)
                    return -1;
            } else if (ps->tok.kind == ':') {
                if (!is_computed &&
                    ((key.kind == PPT_IDENT && key.len == 9 && memcmp(key.ptr, "__proto__", 9) == 0) ||
                     (key.kind == PPT_STRING && !(key.flags & PP_TF_ESCAPE) && key.len == 11 &&
                      memcmp(key.ptr + 1, "__proto__", 9) == 0))) {
                    if (has_proto) {
                        /* Duplicate __proto__ (invalid unless destructuring pattern, let real parser decide) */
                        ps->failed = 1;
                        return -1;
                    }
                    has_proto = 1;
                }
                if (pp_next_token(ps) < 0) return -1;
                int vf = 0, vc = 0;
                if (pp_parse_assign_expr(ps, 1, &vf, &vc) < 0) return -1;
                if (vc) has_cover = 1;
                if (!(vf & (PP_LHS_SIMPLE | PP_LHS_DESTR | PP_LHS_ASSIGN_DEFAULT)) ||
                    (ps->strict && (vf & PP_LHS_STRICT_BAD))) {
                    valid_destr = 0;
                }
            } else {
                /* Shorthand property { a } or cover initialized { a = expr } */
                if (is_computed || !pp_is_ident_tok(ps, key.kind)) {
                    ps->failed = 1;
                    return -1;
                }
                if (ps->strict && pp_tok_is_strict_eval_or_args(&key))
                    valid_destr = 0;
                pp_record_ident(ps, key.ptr, key.len);
                if (ps->tok.kind == '=') {
                    has_cover = 1;
                    if (pp_next_token(ps) < 0) return -1;
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) return -1;
                }
            }
        }
        if (ps->tok.kind == ',') {
            if (pp_next_token(ps) < 0) return -1;
        } else {
            break;
        }
    }
    if (pp_expect(ps, '}') < 0)
        return -1;
    if (out_valid_destr)
        *out_valid_destr = valid_destr;
    if (out_has_cover)
        *out_has_cover = has_cover;
    return 0;
}

static int pp_parse_array_literal(PPState *ps, int *out_valid_destr, int *out_has_cover)
{
    int valid_destr = 1;
    int has_cover = 0;
    if (pp_expect(ps, '[') < 0)
        return -1;
    while (ps->tok.kind != ']') {
        if (ps->tok.kind == ',') {
            if (pp_next_token(ps) < 0) return -1;
            continue;
        }
        int is_rest = 0;
        if (ps->tok.kind == PPT_ELLIPSIS) {
            is_rest = 1;
            if (pp_next_token(ps) < 0) return -1;
        }
        int ef = 0, hc = 0;
        if (pp_parse_assign_expr(ps, 1, &ef, &hc) < 0) return -1;
        if (hc) has_cover = 1;
        if (is_rest) {
            if (!(ef & (PP_LHS_SIMPLE | PP_LHS_DESTR)) ||
                (ps->strict && (ef & PP_LHS_STRICT_BAD)) ||
                ps->tok.kind != ']') {
                valid_destr = 0;
            }
        } else {
            if (!(ef & (PP_LHS_SIMPLE | PP_LHS_DESTR | PP_LHS_ASSIGN_DEFAULT)) ||
                (ps->strict && (ef & PP_LHS_STRICT_BAD))) {
                valid_destr = 0;
            }
        }
        if (ps->tok.kind == ',') {
            if (pp_next_token(ps) < 0) return -1;
        } else {
            break;
        }
    }
    if (pp_expect(ps, ']') < 0)
        return -1;
    if (out_valid_destr)
        *out_valid_destr = valid_destr;
    if (out_has_cover)
        *out_has_cover = has_cover;
    return 0;
}

static int pp_parse_class(PPState *ps, int is_expr)
{
    uint8_t saved_strict = ps->strict;
    ps->strict = 1; /* Class bodies and heritage are always strict */
    if (pp_expect(ps, PPT_CLASS) < 0) goto fail;
    if (ps->tok.kind != PPT_EXTENDS && ps->tok.kind != '{') {
        if (pp_check_binding_ident(ps, &ps->tok) < 0) goto fail;
        if (pp_next_token(ps) < 0) goto fail;
    } else if (!is_expr) {
        ps->failed = 1;
        goto fail;
    }
    int has_heritage = 0;
    if (ps->tok.kind == PPT_EXTENDS) {
        has_heritage = 1;
        if (pp_next_token(ps) < 0) goto fail;
        /* LeftHandSideExpression (NOT AssignmentExpression) */
        if (pp_parse_postfix_expr(ps, 1, NULL, NULL) < 0) goto fail;
    }
    if (pp_expect(ps, '{') < 0) goto fail;
    if (pp_class_push(ps) < 0) goto fail;
    int has_ctor = 0;
    while (ps->tok.kind != '}') {
        if (ps->tok.kind == ';') {
            if (pp_next_token(ps) < 0) goto fail_pop;
            continue;
        }
        int is_static = 0, is_async = 0, is_gen = 0, is_get = 0, is_set = 0;
        int is_computed = 0, is_private = 0;
        if (ps->tok.kind == PPT_STATIC) {
            PPPos saved = pp_save(ps);
            if (pp_next_token(ps) < 0) goto fail_pop;
            if (ps->tok.kind == '{') {
                /* static { ... } initialization block */
                if (pp_parse_func_tail(ps, 1, 0, 0, 0, 0, 0, 0, 0, 1, 1, NULL, NULL, NULL, NULL) < 0)
                    goto fail_pop;
                continue;
            }
            if (ps->tok.kind != '(' && ps->tok.kind != '=' && ps->tok.kind != ';' && ps->tok.kind != '}') {
                is_static = 1;
            } else {
                pp_restore(ps, &saved);
            }
        }
        if (pp_tok_is_str(&ps->tok, "async", 5)) {
            PPPos saved = pp_save(ps);
            if (pp_next_token(ps) < 0) goto fail_pop;
            if (!ps->tok.has_lf_before &&
                (ps->tok.kind == '*' || ps->tok.kind == '[' || ps->tok.kind == PPT_PRIVATE_NAME ||
                 pp_is_prop_name_tok(ps->tok.kind)) &&
                ps->tok.kind != '(' && ps->tok.kind != '=' && ps->tok.kind != ';' && ps->tok.kind != '}') {
                is_async = 1;
            } else {
                pp_restore(ps, &saved);
            }
        }
        if (ps->tok.kind == '*') {
            is_gen = 1;
            if (pp_next_token(ps) < 0) goto fail_pop;
        }
        if (!is_async && !is_gen &&
            (pp_tok_is_str(&ps->tok, "get", 3) || pp_tok_is_str(&ps->tok, "set", 3))) {
            int maybe_get = (ps->tok.ptr[0] == 'g');
            PPPos saved = pp_save(ps);
            if (pp_next_token(ps) < 0) goto fail_pop;
            if (ps->tok.kind == '[' || ps->tok.kind == PPT_PRIVATE_NAME ||
                pp_is_prop_name_tok(ps->tok.kind)) {
                is_get = maybe_get;
                is_set = !maybe_get;
            } else {
                pp_restore(ps, &saved);
            }
        }
        PPToken key = ps->tok;
        if (ps->tok.kind == '[') {
            is_computed = 1;
            if (pp_next_token(ps) < 0) goto fail_pop;
            if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail_pop;
            if (pp_expect(ps, ']') < 0) goto fail_pop;
        } else if (ps->tok.kind == PPT_PRIVATE_NAME) {
            is_private = 1;
            if (key.len == 12 && memcmp(key.ptr, "#constructor", 12) == 0) {
                ps->failed = 1;
                goto fail_pop;
            }
            if (pp_next_token(ps) < 0) goto fail_pop;
        } else if (pp_is_prop_name_tok(ps->tok.kind)) {
            if (ps->tok.kind == PPT_STRING && (ps->tok.flags & PP_TF_OCTAL_STR)) { ps->failed = 1; goto fail_pop; }
            if (ps->tok.kind == PPT_NUMBER && (ps->tok.flags & PP_TF_OCTAL_NUM)) { ps->failed = 1; goto fail_pop; }
            if (pp_next_token(ps) < 0) goto fail_pop;
        } else {
            ps->failed = 1;
            goto fail_pop;
        }

        if (is_async || is_gen || is_get || is_set || ps->tok.kind == '(') {
            if (ps->tok.kind != '(') { ps->failed = 1; goto fail_pop; }
            if (is_private) {
                uint8_t pk = 1;
                if (is_get) pk = is_static ? 8 : 2;
                else if (is_set) pk = is_static ? 16 : 4;
                if (pp_priv_declare(ps, key.ptr, key.len, pk) < 0) goto fail_pop;
            }
            int is_ctor = (!is_static && !is_computed && !is_private &&
                           ((key.kind == PPT_IDENT && key.len == 11 && memcmp(key.ptr, "constructor", 11) == 0) ||
                            (key.kind == PPT_STRING && !(key.flags & PP_TF_ESCAPE) && key.len == 13 &&
                             memcmp(key.ptr + 1, "constructor", 11) == 0)));
            if (is_ctor) {
                if (is_async || is_gen || is_get || is_set || has_ctor) { ps->failed = 1; goto fail_pop; }
                has_ctor = 1;
            }
            if (is_static && !is_computed && !is_private &&
                ((key.kind == PPT_IDENT && key.len == 9 && memcmp(key.ptr, "prototype", 9) == 0) ||
                 (key.kind == PPT_STRING && !(key.flags & PP_TF_ESCAPE) && key.len == 11 &&
                  memcmp(key.ptr + 1, "prototype", 9) == 0))) {
                ps->failed = 1;
                goto fail_pop;
            }
            if (pp_parse_func_tail(ps, 1, 0, 1, is_get, is_set, is_gen, is_async,
                                   is_ctor && has_heritage, 1, 0, NULL, NULL, NULL, NULL) < 0)
                goto fail_pop;
        } else {
            /* Class field definition: field [= init]; */
            if (is_private) {
                if (pp_priv_declare(ps, key.ptr, key.len, 1) < 0) goto fail_pop;
            }
            if (!is_computed && !is_private) {
                if ((key.kind == PPT_IDENT && key.len == 11 && memcmp(key.ptr, "constructor", 11) == 0) ||
                    (is_static && key.kind == PPT_IDENT && key.len == 9 && memcmp(key.ptr, "prototype", 9) == 0)) {
                    ps->failed = 1;
                    goto fail_pop;
                }
            }
            if (ps->tok.kind == '=') {
                if (pp_next_token(ps) < 0) goto fail_pop;
                uint8_t s_sup = ps->allow_super, s_sc = ps->allow_super_call, s_arg = ps->allow_arguments, s_nt = ps->allow_new_target;
                uint8_t s_gen = ps->in_gen, s_async = ps->in_async, s_fy = ps->forbid_yield, s_fa = ps->forbid_await;
                uint8_t s_loop = ps->in_loop, s_sw = ps->in_switch, s_ad = ps->arrow_depth;
                int s_lbase = ps->label_base;
                ps->allow_super = 1; ps->allow_super_call = 0; ps->allow_arguments = 0; ps->allow_new_target = 1;
                ps->in_gen = 0; ps->in_async = 0; ps->forbid_yield = 0; ps->forbid_await = 0;
                ps->in_loop = 0; ps->in_switch = 0; ps->arrow_depth = 0; ps->label_base = ps->label_count;
                int r = pp_parse_assign_expr(ps, 1, NULL, NULL);
                ps->allow_super = s_sup; ps->allow_super_call = s_sc; ps->allow_arguments = s_arg; ps->allow_new_target = s_nt;
                ps->in_gen = s_gen; ps->in_async = s_async; ps->forbid_yield = s_fy; ps->forbid_await = s_fa;
                ps->in_loop = s_loop; ps->in_switch = s_sw; ps->arrow_depth = s_ad; ps->label_base = s_lbase;
                if (r < 0) goto fail_pop;
            }
            if (pp_expect_semi(ps) < 0) goto fail_pop;
        }
    }
    if (pp_expect(ps, '}') < 0) goto fail_pop;
    if (pp_class_pop(ps) < 0) goto fail;
    ps->strict = saved_strict;
    return 0;
fail_pop:
    if (ps->class_depth > 0) ps->class_depth--;
fail:
    ps->strict = saved_strict;
    return -1;
}

static int pp_parse_postfix_expr(PPState *ps, int allow_call, int *out_lhs_flags,
                                 int *out_has_cover)
{
    int lhs_flags = 0;
    int has_cover = 0;
    int saw_opt_chain = 0;
    int prev_was_super = 0;

    if (unlikely(++ps->depth > PP_MAX_DEPTH || ((ps->depth & 15) == 0 && js_check_stack_overflow(ps->ctx->rt, 0)))) {
        ps->failed = 1;
        return -1;
    }

    uint16_t k = ps->tok.kind;
    switch (k) {
    case PPT_NUMBER:
        if (ps->strict && (ps->tok.flags & PP_TF_OCTAL_NUM)) { ps->failed = 1; goto fail; }
        if (pp_next_token(ps) < 0) goto fail;
        break;
    case PPT_STRING:
        if (ps->strict && (ps->tok.flags & PP_TF_OCTAL_STR)) { ps->failed = 1; goto fail; }
        if (pp_next_token(ps) < 0) goto fail;
        break;
    case PPT_NULL:
    case PPT_TRUE:
    case PPT_FALSE:
        if (pp_next_token(ps) < 0) goto fail;
        break;
    case PPT_THIS:
        if (ps->arrow_depth > 0) ps->uses_this = 1;
        if (pp_next_token(ps) < 0) goto fail;
        break;
    case PPT_SUPER:
        if (!ps->allow_super && !ps->allow_super_call) { ps->failed = 1; goto fail; }
        prev_was_super = 1;
        if (pp_next_token(ps) < 0) goto fail;
        if (ps->tok.kind == '(') {
            if (!ps->allow_super_call || !allow_call) { ps->failed = 1; goto fail; }
            if (ps->arrow_depth > 0) {
                ps->uses_super_call = 1;
                ps->uses_this = 1;
                ps->uses_new_target = 1;
            }
        } else if (ps->tok.kind == '.' || ps->tok.kind == '[') {
            if (!ps->allow_super) { ps->failed = 1; goto fail; }
            ps->root_need_home_object = 1;
            if (ps->arrow_depth > 0) {
                ps->uses_super = 1;
                ps->uses_this = 1;
            }
        } else {
            ps->failed = 1;
            goto fail;
        }
        break;
    case '`':
        if (pp_parse_template(ps, 0) < 0) goto fail;
        break;
    case '/':
    case PPT_DIV_ASSIGN:
        if (pp_scan_regexp(ps) < 0) goto fail;
        break;
    case '{':
        {
            int vd = 0;
            if (pp_parse_object_literal(ps, &vd, &has_cover) < 0) goto fail;
            if (vd) lhs_flags = PP_LHS_DESTR;
        }
        break;
    case '[':
        {
            int vd = 0;
            if (pp_parse_array_literal(ps, &vd, &has_cover) < 0) goto fail;
            if (vd) lhs_flags = PP_LHS_DESTR;
        }
        break;
    case '(':
        {
            if (pp_next_token(ps) < 0) goto fail;
            int inner_flags = 0;
            if (pp_parse_assign_expr(ps, 1, &inner_flags, NULL) < 0) goto fail;
            if (ps->tok.kind == ',') {
                inner_flags = 0;
                while (ps->tok.kind == ',') {
                    if (pp_next_token(ps) < 0) goto fail;
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                }
            }
            if (pp_expect(ps, ')') < 0) goto fail;
            lhs_flags = inner_flags & (PP_LHS_SIMPLE | PP_LHS_BARE_IDENT | PP_LHS_STRICT_BAD | PP_LHS_PRIVATE);
        }
        break;
    case PPT_FUNCTION:
        {
            int is_gen = 0;
            if (pp_next_token(ps) < 0) goto fail;
            if (ps->tok.kind == '*') {
                is_gen = 1;
                if (pp_next_token(ps) < 0) goto fail;
            }
            PPToken fn_tok = {0};
            const PPToken *pfn = NULL;
            if (ps->tok.kind != '(') {
                if (ps->tok.kind == PPT_YIELD && is_gen) { ps->failed = 1; goto fail; }
                if (!pp_is_ident_tok(ps, ps->tok.kind)) { ps->failed = 1; goto fail; }
                fn_tok = ps->tok;
                pfn = &fn_tok;
                if (pp_next_token(ps) < 0) goto fail;
            }
            if (pp_parse_func_tail(ps, 1, 0, 0, 0, 0, is_gen, 0, 0, 0, 0, pfn,
                                   NULL, NULL, NULL) < 0)
                goto fail;
        }
        break;
    case PPT_CLASS:
        if (pp_parse_class(ps, 1) < 0) goto fail;
        break;
    case PPT_NEW:
        if (pp_next_token(ps) < 0) goto fail;
        if (ps->tok.kind == '.') {
            if (pp_next_token(ps) < 0) goto fail;
            if (!pp_tok_is_str(&ps->tok, "target", 6) || !ps->allow_new_target) {
                ps->failed = 1;
                goto fail;
            }
            if (ps->arrow_depth > 0) ps->uses_new_target = 1;
            if (pp_next_token(ps) < 0) goto fail;
        } else {
            if (pp_parse_postfix_expr(ps, 0, NULL, NULL) < 0) goto fail;
            if (ps->tok.kind == '(') {
                if (pp_next_token(ps) < 0) goto fail;
                while (ps->tok.kind != ')') {
                    if (ps->tok.kind == PPT_ELLIPSIS) {
                        if (pp_next_token(ps) < 0) goto fail;
                    }
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                    if (ps->tok.kind == ',') {
                        if (pp_next_token(ps) < 0) goto fail;
                    } else break;
                }
                if (pp_expect(ps, ')') < 0) goto fail;
            }
        }
        break;
    case PPT_IMPORT:
        if (pp_next_token(ps) < 0) goto fail;
        if (ps->tok.kind == '.') {
            if (pp_next_token(ps) < 0) goto fail;
            if (!pp_tok_is_str(&ps->tok, "meta", 4) || !ps->is_module) {
                ps->failed = 1;
                goto fail;
            }
            if (pp_next_token(ps) < 0) goto fail;
        } else if (ps->tok.kind == '(') {
            if (pp_next_token(ps) < 0) goto fail;
            if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
            if (ps->tok.kind == ',') {
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind != ')') {
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                    if (ps->tok.kind == ',') {
                        if (pp_next_token(ps) < 0) goto fail;
                    }
                }
            }
            if (pp_expect(ps, ')') < 0) goto fail;
        } else {
            ps->failed = 1;
            goto fail;
        }
        break;
    default:
        if (pp_is_ident_tok(ps, k)) {
            /* Check for `async function` expression */
            if (pp_tok_is_str(&ps->tok, "async", 5)) {
                PPPos saved = pp_save(ps);
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind == PPT_FUNCTION && !ps->tok.has_lf_before) {
                    int is_gen = 0;
                    if (pp_next_token(ps) < 0) goto fail;
                    if (ps->tok.kind == '*') {
                        is_gen = 1;
                        if (pp_next_token(ps) < 0) goto fail;
                    }
                    PPToken fn_tok = {0};
                    const PPToken *pfn = NULL;
                    if (ps->tok.kind != '(') {
                        if (ps->tok.kind == PPT_AWAIT || (ps->tok.kind == PPT_YIELD && is_gen)) {
                            ps->failed = 1;
                            goto fail;
                        }
                        if (!pp_is_ident_tok(ps, ps->tok.kind)) { ps->failed = 1; goto fail; }
                        fn_tok = ps->tok;
                        pfn = &fn_tok;
                        if (pp_next_token(ps) < 0) goto fail;
                    }
                    if (pp_parse_func_tail(ps, 1, 0, 0, 0, 0, is_gen, 1, 0, 0, 0, pfn,
                                           NULL, NULL, NULL) < 0)
                        goto fail;
                    break;
                }
                pp_restore(ps, &saved);
            }
            PPToken id = ps->tok;
            if (id.len == 9 && memcmp(id.ptr, "arguments", 9) == 0) {
                if (!ps->allow_arguments) { ps->failed = 1; goto fail; }
                if (ps->arrow_depth > 0) ps->uses_arguments = 1;
            }
            pp_record_ident(ps, id.ptr, id.len);
            if (pp_next_token(ps) < 0) goto fail;
            if (id.len == 4 && memcmp(id.ptr, "eval", 4) == 0 && ps->tok.kind == '(') {
                ps->has_eval_call = 1;
            }
            lhs_flags = PP_LHS_SIMPLE | PP_LHS_BARE_IDENT;
            if (pp_tok_is_strict_eval_or_args(&id))
                lhs_flags |= PP_LHS_STRICT_BAD;
        } else {
            ps->failed = 1;
            goto fail;
        }
        break;
    }

    /* Postfix suffixes: .prop, [expr], (args), ?., `template` */
    for (;;) {
        uint16_t sk = ps->tok.kind;
        if (sk == '.') {
            if (pp_next_token(ps) < 0) goto fail;
            int is_priv = 0;
            if (ps->tok.kind == PPT_PRIVATE_NAME) {
                if (prev_was_super) { ps->failed = 1; goto fail; }
                if (pp_priv_ref(ps, ps->tok.ptr, ps->tok.len) < 0) goto fail;
                is_priv = 1;
                if (pp_next_token(ps) < 0) goto fail;
            } else if (ps->tok.kind == PPT_IDENT ||
                       (ps->tok.kind >= PPT_KW_FIRST && ps->tok.kind <= PPT_KW_LAST)) {
                if (pp_next_token(ps) < 0) goto fail;
            } else {
                ps->failed = 1;
                goto fail;
            }
            prev_was_super = 0;
            lhs_flags = (!saw_opt_chain ? PP_LHS_SIMPLE : 0) | (is_priv ? PP_LHS_PRIVATE : 0);
            has_cover = 0;
        } else if (sk == '[') {
            prev_was_super = 0;
            if (pp_next_token(ps) < 0) goto fail;
            if (pp_parse_expr(ps, 1) < 0) goto fail;
            if (pp_expect(ps, ']') < 0) goto fail;
            lhs_flags = (!saw_opt_chain) ? PP_LHS_SIMPLE : 0;
            has_cover = 0;
        } else if (sk == '(' && allow_call) {
            prev_was_super = 0;
            if (pp_next_token(ps) < 0) goto fail;
            while (ps->tok.kind != ')') {
                if (ps->tok.kind == PPT_ELLIPSIS) {
                    if (pp_next_token(ps) < 0) goto fail;
                }
                if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                if (ps->tok.kind == ',') {
                    if (pp_next_token(ps) < 0) goto fail;
                } else break;
            }
            if (pp_expect(ps, ')') < 0) goto fail;
            lhs_flags = 0;
            has_cover = 0;
        } else if (sk == PPT_QMARK_DOT) {
            prev_was_super = 0;
            if (!allow_call) { ps->failed = 1; goto fail; }
            saw_opt_chain = 1;
            int is_priv = 0;
            if (pp_next_token(ps) < 0) goto fail;
            if (ps->tok.kind == '[') {
                if (pp_next_token(ps) < 0) goto fail;
                if (pp_parse_expr(ps, 1) < 0) goto fail;
                if (pp_expect(ps, ']') < 0) goto fail;
            } else if (ps->tok.kind == '(') {
                if (pp_next_token(ps) < 0) goto fail;
                while (ps->tok.kind != ')') {
                    if (ps->tok.kind == PPT_ELLIPSIS) {
                        if (pp_next_token(ps) < 0) goto fail;
                    }
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                    if (ps->tok.kind == ',') {
                        if (pp_next_token(ps) < 0) goto fail;
                    } else break;
                }
                if (pp_expect(ps, ')') < 0) goto fail;
            } else if (ps->tok.kind == PPT_PRIVATE_NAME) {
                if (pp_priv_ref(ps, ps->tok.ptr, ps->tok.len) < 0) goto fail;
                is_priv = 1;
                if (pp_next_token(ps) < 0) goto fail;
            } else if (ps->tok.kind == PPT_IDENT ||
                       (ps->tok.kind >= PPT_KW_FIRST && ps->tok.kind <= PPT_KW_LAST)) {
                if (pp_next_token(ps) < 0) goto fail;
            } else {
                ps->failed = 1;
                goto fail;
            }
            lhs_flags = is_priv ? PP_LHS_PRIVATE : 0;
            has_cover = 0;
        } else if (sk == '`') {
            prev_was_super = 0;
            if (saw_opt_chain) { ps->failed = 1; goto fail; }
            if (pp_parse_template(ps, 1) < 0) goto fail;
            lhs_flags = 0;
            has_cover = 0;
        } else {
            break;
        }
    }

    if (out_lhs_flags) *out_lhs_flags = lhs_flags;
    if (out_has_cover) *out_has_cover = has_cover;
    ps->depth--;
    return 0;
fail:
    ps->depth--;
    return -1;
}

static int pp_parse_unary_expr(PPState *ps, int *out_lhs_flags,
                               int *out_has_cover, int *out_was_unary)
{
    uint16_t k = ps->tok.kind;
    if (k == PPT_DELETE || k == PPT_VOID || k == PPT_TYPEOF ||
        k == '+' || k == '-' || k == '~' || k == '!' ||
        k == PPT_INC || k == PPT_DEC || (k == PPT_AWAIT && ps->in_async)) {
        if (out_was_unary) *out_was_unary = 1;
        if (pp_next_token(ps) < 0) return -1;
        int uflags = 0;
        if (pp_parse_unary_expr(ps, &uflags, NULL, NULL) < 0) return -1;
        if (k == PPT_DELETE) {
            if ((ps->strict && (uflags & PP_LHS_BARE_IDENT)) || (uflags & PP_LHS_PRIVATE)) {
                ps->failed = 1;
                return -1;
            }
        } else if (k == PPT_INC || k == PPT_DEC) {
            if (!(uflags & PP_LHS_SIMPLE) || (ps->strict && (uflags & PP_LHS_STRICT_BAD))) {
                ps->failed = 1;
                return -1;
            }
        }
        if (out_lhs_flags) *out_lhs_flags = 0;
        if (out_has_cover) *out_has_cover = 0;
        return 0;
    }
    if (k == PPT_PRIVATE_NAME) {
        /* `#priv in obj` ergonomic brand check */
        if (pp_priv_ref(ps, ps->tok.ptr, ps->tok.len) < 0) return -1;
        if (pp_next_token(ps) < 0) return -1;
        if (ps->tok.kind != PPT_IN) { ps->failed = 1; return -1; }
        if (out_lhs_flags) *out_lhs_flags = 0;
        if (out_has_cover) *out_has_cover = 0;
        if (out_was_unary) *out_was_unary = 0;
        return 0;
    }
    if (out_was_unary) *out_was_unary = 0;
    int lhs_flags = 0, cover = 0;
    if (pp_parse_postfix_expr(ps, 1, &lhs_flags, &cover) < 0) return -1;
    if ((ps->tok.kind == PPT_INC || ps->tok.kind == PPT_DEC) && !ps->tok.has_lf_before) {
        if (!(lhs_flags & PP_LHS_SIMPLE) || (ps->strict && (lhs_flags & PP_LHS_STRICT_BAD))) {
            ps->failed = 1;
            return -1;
        }
        if (pp_next_token(ps) < 0) return -1;
        lhs_flags = 0;
        cover = 0;
    }
    if (out_lhs_flags) *out_lhs_flags = lhs_flags;
    if (out_has_cover) *out_has_cover = cover;
    return 0;
}

static inline int pp_binop_prec(uint16_t k, int allow_in)
{
    switch (k) {
    case PPT_POW: return 11;
    case '*': case '/': case '%': return 10;
    case '+': case '-': return 9;
    case PPT_SHL: case PPT_SAR: case PPT_SHR: return 8;
    case '<': case '>': case PPT_LT_EQ: case PPT_GT_EQ: case PPT_INSTANCEOF: return 7;
    case PPT_IN: return allow_in ? 7 : 0;
    case PPT_EQ: case PPT_NEQ: case PPT_STRICT_EQ: case PPT_STRICT_NEQ: return 6;
    case '&': return 5;
    case '^': return 4;
    case '|': return 3;
    case PPT_LAND: return 2;
    case PPT_LOR: return 1;
    case PPT_DOUBLE_QUESTION: return 1; /* checked for mixing with && / || below */
    default: return 0;
    }
}

static inline int pp_is_assign_op(uint16_t k)
{
    return k == '=' || (k >= PPT_MUL_ASSIGN && k <= PPT_DOUBLE_QUESTION_ASSIGN);
}

static int pp_parse_assign_expr(PPState *ps, int allow_in, int *out_lhs_flags, int *out_has_cover)
{
    if (unlikely(++ps->depth > PP_MAX_DEPTH || ((ps->depth & 15) == 0 && js_check_stack_overflow(ps->ctx->rt, 0)))) {
        ps->failed = 1;
        return -1;
    }

    /* 1. Yield expression (inside generator) */
    if (ps->tok.kind == PPT_YIELD && ps->in_gen) {
        if (pp_next_token(ps) < 0) goto fail;
        if (!ps->tok.has_lf_before) {
            if (ps->tok.kind == '*') {
                if (pp_next_token(ps) < 0) goto fail;
                if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0) goto fail;
            } else if (ps->tok.kind != ';' && ps->tok.kind != '}' && ps->tok.kind != ')' &&
                       ps->tok.kind != ']' && ps->tok.kind != ',' && ps->tok.kind != ':' &&
                       ps->tok.kind != PPT_EOF) {
                if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0) goto fail;
            }
        }
        if (out_lhs_flags) *out_lhs_flags = 0;
        if (out_has_cover) *out_has_cover = 0;
        ps->depth--;
        return 0;
    }

    /* 2. Arrow function check: `(...) =>`, `ident =>`, `async (...) =>`, `async ident =>` */
    if (ps->tok.kind == '(' && pp_is_arrow_parens(ps)) {
        if (pp_parse_func_tail(ps, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL) < 0)
            goto fail;
        if (out_lhs_flags) *out_lhs_flags = 0;
        if (out_has_cover) *out_has_cover = 0;
        ps->depth--;
        return 0;
    }
    if (pp_is_ident_tok(ps, ps->tok.kind)) {
        int is_async_kw = pp_tok_is_str(&ps->tok, "async", 5);
        uint8_t nc = (ps->p < ps->buf_end) ? *ps->p : 0;
        if (is_async_kw ||
            (nc == '=' && ps->p + 1 < ps->buf_end && ps->p[1] == '>') ||
            nc == ' ' || nc == '\t' || nc == '/' || nc == '\v' || nc == '\f' || nc >= 0x80) {
            PPPos saved = pp_save(ps);
            if (pp_next_token(ps) < 0) goto fail;
            if (ps->tok.kind == PPT_ARROW && !ps->tok.has_lf_before) {
                pp_restore(ps, &saved);
                if (pp_parse_func_tail(ps, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, NULL, NULL, NULL, NULL) < 0)
                    goto fail;
                if (out_lhs_flags) *out_lhs_flags = 0;
                if (out_has_cover) *out_has_cover = 0;
                ps->depth--;
                return 0;
            }
            if (is_async_kw && !ps->tok.has_lf_before) {
                if (ps->tok.kind == '(' && pp_is_arrow_parens(ps)) {
                    if (pp_parse_func_tail(ps, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, NULL, NULL, NULL, NULL) < 0)
                        goto fail;
                    if (out_lhs_flags) *out_lhs_flags = 0;
                    if (out_has_cover) *out_has_cover = 0;
                    ps->depth--;
                    return 0;
                }
                if (pp_is_ident_tok(ps, ps->tok.kind)) {
                    PPPos saved2 = pp_save(ps);
                    if (pp_next_token(ps) < 0) goto fail;
                    if (ps->tok.kind == PPT_ARROW && !ps->tok.has_lf_before) {
                        pp_restore(ps, &saved2);
                        if (pp_parse_func_tail(ps, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, NULL, NULL, NULL, NULL) < 0)
                            goto fail;
                        if (out_lhs_flags) *out_lhs_flags = 0;
                        if (out_has_cover) *out_has_cover = 0;
                        ps->depth--;
                        return 0;
                    }
                }
            }
            pp_restore(ps, &saved);
        }
    }

    /* 3. Unary / Postfix LHS */
    int lhs_flags = 0, cover = 0, was_unary = 0;
    if (pp_parse_unary_expr(ps, &lhs_flags, &cover, &was_unary) < 0) goto fail;

    /* Assignment */
    if (pp_is_assign_op(ps->tok.kind)) {
        uint16_t aop = ps->tok.kind;
        if (ps->strict && (lhs_flags & PP_LHS_STRICT_BAD)) {
            ps->failed = 1;
            goto fail;
        }
        if (aop == '=') {
            if (!(lhs_flags & (PP_LHS_SIMPLE | PP_LHS_DESTR))) { ps->failed = 1; goto fail; }
        } else {
            if (!(lhs_flags & PP_LHS_SIMPLE)) { ps->failed = 1; goto fail; }
        }
        if (pp_next_token(ps) < 0) goto fail;
        if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0) goto fail;
        /* Plain `target = default` is a valid destructuring element inside `[...]` / `{...}` */
        if (out_lhs_flags) *out_lhs_flags = (aop == '=') ? PP_LHS_ASSIGN_DEFAULT : 0;
        if (out_has_cover) *out_has_cover = 0;
        ps->depth--;
        return 0;
    }

    if (cover && !out_has_cover) {
        /* Unconsumed `{a = 1}` cover initializer outside assignment -> SyntaxError */
        ps->failed = 1;
        goto fail;
    }

    /* 4. Binary operators via iterative precedence climbing */
    if (pp_binop_prec(ps->tok.kind, allow_in) > 0) {
        if (cover) { ps->failed = 1; goto fail; }
        /* Operator stack for precedence climbing */
        uint16_t op_stk[16];
        uint8_t prec_stk[16];
        int sp = 0;
        int saw_coalesce = 0, saw_logical = 0;
        for (;;) {
            uint16_t op = ps->tok.kind;
            int prec = pp_binop_prec(op, allow_in);
            if (prec == 0)
                break;
            if (op == PPT_POW && sp == 0 && was_unary) {
                /* `-a ** b` is SyntaxError in ES2016 */
                ps->failed = 1;
                goto fail;
            }
            if (op == PPT_DOUBLE_QUESTION) {
                if (saw_logical) { ps->failed = 1; goto fail; }
                saw_coalesce = 1;
            } else if (op == PPT_LAND || op == PPT_LOR) {
                if (saw_coalesce) { ps->failed = 1; goto fail; }
                saw_logical = 1;
            }
            int right_assoc = (op == PPT_POW);
            while (sp > 0 && (right_assoc ? (prec_stk[sp - 1] > prec) : (prec_stk[sp - 1] >= prec))) {
                sp--;
            }
            if (sp >= 16) { ps->failed = 1; goto fail; }
            op_stk[sp] = op;
            prec_stk[sp] = (uint8_t)prec;
            sp++;
            if (pp_next_token(ps) < 0) goto fail;
            int rhs_unary = 0, rhs_cover = 0;
            if (pp_parse_unary_expr(ps, NULL, &rhs_cover, &rhs_unary) < 0) goto fail;
            if (rhs_cover) { ps->failed = 1; goto fail; }
            was_unary = rhs_unary;
            (void)op_stk;
        }
        lhs_flags = 0;
    }

    /* 5. Conditional `a ? b : c` */
    if (ps->tok.kind == '?') {
        if (cover) { ps->failed = 1; goto fail; }
        if (pp_next_token(ps) < 0) goto fail;
        if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
        if (pp_expect(ps, ':') < 0) goto fail;
        if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0) goto fail;
        lhs_flags = 0;
    }

    if (out_lhs_flags) *out_lhs_flags = lhs_flags;
    if (out_has_cover) *out_has_cover = cover;
    ps->depth--;
    return 0;
fail:
    ps->depth--;
    return -1;
}

static int pp_parse_expr(PPState *ps, int allow_in)
{
    if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0)
        return -1;
    while (ps->tok.kind == ',') {
        if (pp_next_token(ps) < 0) return -1;
        if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0) return -1;
    }
    return 0;
}

static int pp_parse_var_decl(PPState *ps, uint16_t decl_tok, int allow_in)
{
    int mode = (decl_tok == PPT_VAR) ? 2 : 1;
    if (pp_next_token(ps) < 0) return -1;
    for (;;) {
        int is_pattern = (ps->tok.kind == '[' || ps->tok.kind == '{');
        if (pp_parse_binding_pattern(ps, mode, 0, (mode == 2) ? 2 : 1, 0, 0, NULL, NULL) < 0)
            return -1;
        if (ps->tok.kind == '=') {
            if (pp_next_token(ps) < 0) return -1;
            if (pp_parse_assign_expr(ps, allow_in, NULL, NULL) < 0) return -1;
        } else if (decl_tok == PPT_CONST || is_pattern) {
            ps->failed = 1;
            return -1;
        }
        if (ps->tok.kind == ',') {
            if (pp_next_token(ps) < 0) return -1;
        } else {
            break;
        }
    }
    return 0;
}

static int pp_parse_block(PPState *ps, uint32_t scope_id, int already_pushed)
{
    if (pp_expect(ps, '{') < 0)
        return -1;
    uint32_t saved_scope = ps->cur_scope_id;
    uint32_t my_scope = scope_id ? scope_id : pp_new_scope(ps);
    if (!already_pushed) {
        if (pp_scope_push(ps, my_scope, 0) < 0)
            return -1;
    }
    ps->cur_scope_id = my_scope;
    while (ps->tok.kind != '}') {
        if (ps->tok.kind == PPT_EOF) {
            ps->failed = 1;
            ps->cur_scope_id = saved_scope;
            if (!already_pushed) pp_scope_pop(ps);
            return -1;
        }
        if (pp_parse_statement(ps, 1) < 0) {
            ps->cur_scope_id = saved_scope;
            if (!already_pushed) pp_scope_pop(ps);
            return -1;
        }
    }
    ps->cur_scope_id = saved_scope;
    if (!already_pushed) pp_scope_pop(ps);
    return pp_expect(ps, '}');
}

static int pp_is_let_decl(PPState *ps)
{
    /* Current token is PPT_LET */
    PPPos saved = pp_save(ps);
    if (pp_next_token(ps) < 0) {
        ps->failed = 0;
        pp_restore(ps, &saved);
        return 0;
    }
    uint16_t nk = ps->tok.kind;
    uint8_t nlf = ps->tok.has_lf_before;
    pp_restore(ps, &saved);
    if (nk == '[' || nk == '{')
        return 1;
    if (!nlf && (nk == PPT_IDENT || (nk >= PPT_KW_STRICT_FIRST && nk <= PPT_AWAIT)))
        return 1;
    return 0;
}

static int pp_parse_statement(PPState *ps, int allow_decl)
{
    if (unlikely(++ps->depth > PP_MAX_DEPTH || ((ps->depth & 15) == 0 && js_check_stack_overflow(ps->ctx->rt, 0)))) {
        ps->failed = 1;
        return -1;
    }
    uint16_t k = ps->tok.kind;
    switch (k) {
    case '{':
        if (pp_parse_block(ps, 0, 0) < 0) goto fail;
        break;
    case ';':
        if (pp_next_token(ps) < 0) goto fail;
        break;
    case PPT_VAR:
        if (pp_parse_var_decl(ps, PPT_VAR, 1) < 0) goto fail;
        if (pp_expect_semi(ps) < 0) goto fail;
        break;
    case PPT_CONST:
        if (allow_decl != 1) { ps->failed = 1; goto fail; }
        if (pp_parse_var_decl(ps, PPT_CONST, 1) < 0) goto fail;
        if (pp_expect_semi(ps) < 0) goto fail;
        break;
    case PPT_LET:
        if (allow_decl == 1 && pp_is_let_decl(ps)) {
            if (pp_parse_var_decl(ps, PPT_LET, 1) < 0) goto fail;
            if (pp_expect_semi(ps) < 0) goto fail;
            break;
        }
        if (ps->strict) { ps->failed = 1; goto fail; }
        goto expr_stmt;
    case PPT_FUNCTION:
        {
            if (allow_decl == 0) { ps->failed = 1; goto fail; }
            int is_gen = 0;
            if (pp_next_token(ps) < 0) goto fail;
            if (ps->tok.kind == '*') {
                if (allow_decl != 1) { ps->failed = 1; goto fail; }
                is_gen = 1;
                if (pp_next_token(ps) < 0) goto fail;
            } else if (allow_decl != 1 && ps->strict) {
                ps->failed = 1;
                goto fail;
            }
            if (pp_check_binding_ident(ps, &ps->tok) < 0) goto fail;
            PPToken fn_tok = ps->tok;
            uint64_t fnh = pp_fnv1a(fn_tok.ptr, fn_tok.len);
            if (ps->cur_scope_id != ps->cur_func_scope_id) {
                /* Block-level function declaration is lexical (Annex B allows dup plain func in sloppy) */
                if (pp_scope_insert_lex(ps, fnh, !is_gen) < 0)
                    goto fail;
            } else {
                if (pp_scope_insert_var(ps, fnh) < 0)
                    goto fail;
            }
            if (pp_next_token(ps) < 0) goto fail;
            if (pp_parse_func_tail(ps, 0, 0, 0, 0, 0, is_gen, 0, 0, 0, 0, &fn_tok,
                                   NULL, NULL, NULL) < 0)
                goto fail;
        }
        break;
    case PPT_CLASS:
        if (allow_decl != 1) { ps->failed = 1; goto fail; }
        {
            PPPos saved = pp_save(ps);
            if (pp_next_token(ps) < 0) goto fail;
            if (ps->tok.kind != PPT_EXTENDS && ps->tok.kind != '{' && pp_is_ident_tok(ps, ps->tok.kind)) {
                if (pp_scope_insert_lex(ps, pp_fnv1a(ps->tok.ptr, ps->tok.len), 0) < 0)
                    goto fail;
            }
            pp_restore(ps, &saved);
        }
        if (pp_parse_class(ps, 0) < 0) goto fail;
        break;
    case PPT_IF:
        if (pp_next_token(ps) < 0) goto fail;
        if (pp_expect(ps, '(') < 0) goto fail;
        if (pp_parse_expr(ps, 1) < 0) goto fail;
        if (pp_expect(ps, ')') < 0) goto fail;
        if (pp_parse_statement(ps, 2) < 0) goto fail;
        if (ps->tok.kind == PPT_ELSE) {
            if (pp_next_token(ps) < 0) goto fail;
            if (pp_parse_statement(ps, 2) < 0) goto fail;
        }
        break;
    case PPT_WHILE:
        if (pp_next_token(ps) < 0) goto fail;
        if (pp_expect(ps, '(') < 0) goto fail;
        if (pp_parse_expr(ps, 1) < 0) goto fail;
        if (pp_expect(ps, ')') < 0) goto fail;
        ps->in_loop++;
        if (pp_parse_statement(ps, 0) < 0) { ps->in_loop--; goto fail; }
        ps->in_loop--;
        break;
    case PPT_DO:
        if (pp_next_token(ps) < 0) goto fail;
        ps->in_loop++;
        if (pp_parse_statement(ps, 0) < 0) { ps->in_loop--; goto fail; }
        ps->in_loop--;
        if (pp_expect(ps, PPT_WHILE) < 0) goto fail;
        if (pp_expect(ps, '(') < 0) goto fail;
        if (pp_parse_expr(ps, 1) < 0) goto fail;
        if (pp_expect(ps, ')') < 0) goto fail;
        if (ps->tok.kind == ';') {
            if (pp_next_token(ps) < 0) goto fail;
        }
        break;
    case PPT_FOR:
        {
            if (pp_next_token(ps) < 0) goto fail;
            int is_for_await = 0;
            if (ps->tok.kind == PPT_AWAIT) {
                if (!ps->in_async) { ps->failed = 1; goto fail; }
                is_for_await = 1;
                if (pp_next_token(ps) < 0) goto fail;
            }
            if (pp_expect(ps, '(') < 0) goto fail;
            uint32_t saved_scope = ps->cur_scope_id;
            uint32_t for_scope = pp_new_scope(ps);
            if (pp_scope_push(ps, for_scope, 0) < 0) goto fail;
            ps->cur_scope_id = for_scope;
            int is_in_of = 0;
            if (ps->tok.kind == ';') {
                if (is_for_await) { ps->failed = 1; goto for_fail; }
                if (pp_next_token(ps) < 0) goto for_fail;
            } else if (ps->tok.kind == PPT_VAR || ps->tok.kind == PPT_CONST ||
                       (ps->tok.kind == PPT_LET && pp_is_let_decl(ps))) {
                uint16_t dtok = ps->tok.kind;
                int mode = (dtok == PPT_VAR) ? 2 : 1;
                uint8_t dkind = (dtok == PPT_VAR) ? 2 : 1;
                if (pp_next_token(ps) < 0) goto for_fail;
                int is_pat = (ps->tok.kind == '[' || ps->tok.kind == '{');
                if (pp_parse_binding_pattern(ps, mode, 0, dkind, 0, 0, NULL, NULL) < 0)
                    goto for_fail;
                if (ps->tok.kind == PPT_IN || pp_tok_is_str(&ps->tok, "of", 2)) {
                    if (is_for_await && ps->tok.kind == PPT_IN) {
                        ps->failed = 1; goto for_fail;
                    }
                    is_in_of = 1;
                    int is_of = (ps->tok.kind != PPT_IN);
                    if (pp_next_token(ps) < 0) goto for_fail;
                    if (is_of) {
                        if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto for_fail;
                    } else {
                        if (pp_parse_expr(ps, 1) < 0) goto for_fail;
                    }
                } else {
                    if (is_for_await) { ps->failed = 1; goto for_fail; }
                    if (ps->tok.kind == '=') {
                        if (pp_next_token(ps) < 0) goto for_fail;
                        if (pp_parse_assign_expr(ps, 0, NULL, NULL) < 0) goto for_fail;
                        if (dtok == PPT_VAR && !is_pat && !ps->strict && ps->tok.kind == PPT_IN) {
                            /* Annex B `for (var x = 0 in obj)` */
                            is_in_of = 1;
                            if (pp_next_token(ps) < 0) goto for_fail;
                            if (pp_parse_expr(ps, 1) < 0) goto for_fail;
                        }
                    } else if (dtok == PPT_CONST || is_pat) {
                        ps->failed = 1; goto for_fail;
                    }
                    if (!is_in_of) {
                        while (ps->tok.kind == ',') {
                            if (pp_next_token(ps) < 0) goto for_fail;
                            int p2 = (ps->tok.kind == '[' || ps->tok.kind == '{');
                            if (pp_parse_binding_pattern(ps, mode, 0, dkind, 0, 0, NULL, NULL) < 0)
                                goto for_fail;
                            if (ps->tok.kind == '=') {
                                if (pp_next_token(ps) < 0) goto for_fail;
                                if (pp_parse_assign_expr(ps, 0, NULL, NULL) < 0) goto for_fail;
                            } else if (dtok == PPT_CONST || p2) {
                                ps->failed = 1; goto for_fail;
                            }
                        }
                        if (pp_expect(ps, ';') < 0) goto for_fail;
                    }
                }
            } else {
                int lhs_flags = 0, hc = 0;
                int started_async = pp_tok_is_str(&ps->tok, "async", 5);
                if (pp_parse_assign_expr(ps, 0, &lhs_flags, &hc) < 0) goto for_fail;
                if (ps->tok.kind == PPT_IN || pp_tok_is_str(&ps->tok, "of", 2)) {
                    int is_of = (ps->tok.kind != PPT_IN);
                    if (is_for_await && !is_of) {
                        ps->failed = 1; goto for_fail;
                    }
                    if (is_of && started_async && !is_for_await && (lhs_flags & PP_LHS_BARE_IDENT)) {
                        /* ES2017: `for (async of xs)` is a SyntaxError */
                        ps->failed = 1; goto for_fail;
                    }
                    if (!(lhs_flags & (PP_LHS_SIMPLE | PP_LHS_DESTR)) ||
                        (ps->strict && (lhs_flags & PP_LHS_STRICT_BAD))) {
                        ps->failed = 1; goto for_fail;
                    }
                    is_in_of = 1;
                    if (pp_next_token(ps) < 0) goto for_fail;
                    if (is_of) {
                        if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto for_fail;
                    } else {
                        if (pp_parse_expr(ps, 1) < 0) goto for_fail;
                    }
                } else {
                    if (is_for_await || hc) { ps->failed = 1; goto for_fail; }
                    while (ps->tok.kind == ',') {
                        if (pp_next_token(ps) < 0) goto for_fail;
                        if (pp_parse_assign_expr(ps, 0, NULL, NULL) < 0) goto for_fail;
                    }
                    if (pp_expect(ps, ';') < 0) goto for_fail;
                }
            }
            if (!is_in_of) {
                if (ps->tok.kind != ';') {
                    if (pp_parse_expr(ps, 1) < 0) goto for_fail;
                }
                if (pp_expect(ps, ';') < 0) goto for_fail;
                if (ps->tok.kind != ')') {
                    if (pp_parse_expr(ps, 1) < 0) goto for_fail;
                }
            }
            if (pp_expect(ps, ')') < 0) goto for_fail;
            ps->in_loop++;
            int r = pp_parse_statement(ps, 0);
            ps->in_loop--;
            ps->cur_scope_id = saved_scope;
            pp_scope_pop(ps);
            if (r < 0) goto fail;
            break;
        for_fail:
            ps->cur_scope_id = saved_scope;
            pp_scope_pop(ps);
            goto fail;
        }
        break;
    case PPT_RETURN:
        if (ps->in_static_init) { ps->failed = 1; goto fail; }
        if (pp_next_token(ps) < 0) goto fail;
        if (!ps->tok.has_lf_before && ps->tok.kind != ';' && ps->tok.kind != '}' && ps->tok.kind != PPT_EOF) {
            if (pp_parse_expr(ps, 1) < 0) goto fail;
        }
        if (pp_expect_semi(ps) < 0) goto fail;
        break;
    case PPT_THROW:
        if (pp_next_token(ps) < 0) goto fail;
        if (ps->tok.has_lf_before || ps->tok.kind == ';' || ps->tok.kind == '}' || ps->tok.kind == PPT_EOF) {
            ps->failed = 1;
            goto fail;
        }
        if (pp_parse_expr(ps, 1) < 0) goto fail;
        if (pp_expect_semi(ps) < 0) goto fail;
        break;
    case PPT_BREAK:
    case PPT_CONTINUE:
        {
            int is_cont = (k == PPT_CONTINUE);
            if (pp_next_token(ps) < 0) goto fail;
            if (!ps->tok.has_lf_before && pp_is_ident_tok(ps, ps->tok.kind)) {
                uint64_t lh = pp_fnv1a(ps->tok.ptr, ps->tok.len);
                int found = 0;
                for (int i = ps->label_count - 1; i >= ps->label_base; --i) {
                    if (ps->labels[i].hash == lh) {
                        if (!is_cont || ps->labels[i].is_iter) found = 1;
                        break;
                    }
                }
                if (!found) { ps->failed = 1; goto fail; }
                if (pp_next_token(ps) < 0) goto fail;
            } else {
                if (is_cont ? !ps->in_loop : (!ps->in_loop && !ps->in_switch)) {
                    ps->failed = 1;
                    goto fail;
                }
            }
            if (pp_expect_semi(ps) < 0) goto fail;
        }
        break;
    case PPT_SWITCH:
        {
            if (pp_next_token(ps) < 0) goto fail;
            if (pp_expect(ps, '(') < 0) goto fail;
            if (pp_parse_expr(ps, 1) < 0) goto fail;
            if (pp_expect(ps, ')') < 0) goto fail;
            if (pp_expect(ps, '{') < 0) goto fail;
            uint32_t saved_scope = ps->cur_scope_id;
            uint32_t sw_scope = pp_new_scope(ps);
            if (pp_scope_push(ps, sw_scope, 0) < 0) goto fail;
            ps->cur_scope_id = sw_scope;
            ps->in_switch++;
            int has_default = 0;
            while (ps->tok.kind != '}') {
                if (ps->tok.kind == PPT_CASE) {
                    if (pp_next_token(ps) < 0) goto sw_fail;
                    if (pp_parse_expr(ps, 1) < 0) goto sw_fail;
                    if (pp_expect(ps, ':') < 0) goto sw_fail;
                } else if (ps->tok.kind == PPT_DEFAULT) {
                    if (has_default) { ps->failed = 1; goto sw_fail; }
                    has_default = 1;
                    if (pp_next_token(ps) < 0) goto sw_fail;
                    if (pp_expect(ps, ':') < 0) goto sw_fail;
                } else {
                    if (pp_parse_statement(ps, 1) < 0) goto sw_fail;
                }
            }
            ps->in_switch--;
            ps->cur_scope_id = saved_scope;
            pp_scope_pop(ps);
            if (pp_expect(ps, '}') < 0) goto fail;
            break;
        sw_fail:
            ps->in_switch--;
            ps->cur_scope_id = saved_scope;
            pp_scope_pop(ps);
            goto fail;
        }
    case PPT_TRY:
        {
            if (pp_next_token(ps) < 0) goto fail;
            if (ps->tok.kind != '{') { ps->failed = 1; goto fail; }
            if (pp_parse_block(ps, 0, 0) < 0) goto fail;
            int has_cf = 0;
            if (ps->tok.kind == PPT_CATCH) {
                has_cf = 1;
                if (pp_next_token(ps) < 0) goto fail;
                uint32_t csid = pp_new_scope(ps);
                uint8_t is_simple_catch = 1;
                if (ps->tok.kind == '(') {
                    if (pp_next_token(ps) < 0) goto fail;
                    if (ps->tok.kind == '[' || ps->tok.kind == '{')
                        is_simple_catch = 0;
                    if (pp_parse_binding_pattern(ps, 0, csid, 1, 0, 0, NULL, NULL) < 0) goto fail;
                    if (pp_expect(ps, ')') < 0) goto fail;
                }
                if (ps->tok.kind != '{') { ps->failed = 1; goto fail; }
                if (pp_scope_push(ps, csid, is_simple_catch) < 0) goto fail;
                int cr = pp_parse_block(ps, csid, 1);
                pp_scope_pop(ps);
                if (cr < 0) goto fail;
            }
            if (ps->tok.kind == PPT_FINALLY) {
                has_cf = 1;
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind != '{') { ps->failed = 1; goto fail; }
                if (pp_parse_block(ps, 0, 0) < 0) goto fail;
            }
            if (!has_cf) { ps->failed = 1; goto fail; }
        }
        break;
    case PPT_WITH:
        if (ps->strict) { ps->failed = 1; goto fail; }
        /* If tracking outer closures, `with` inside lazy body is rare -> fallback cleanly if tracking */
        if (ps->track_idents) { ps->failed = 1; goto fail; }
        if (pp_next_token(ps) < 0) goto fail;
        if (pp_expect(ps, '(') < 0) goto fail;
        if (pp_parse_expr(ps, 1) < 0) goto fail;
        if (pp_expect(ps, ')') < 0) goto fail;
        if (pp_parse_statement(ps, 0) < 0) goto fail;
        break;
    case PPT_DEBUGGER:
        if (pp_next_token(ps) < 0) goto fail;
        if (pp_expect_semi(ps) < 0) goto fail;
        break;
    default:
    expr_stmt:
        /* Check `async function` declaration or labeled statement `ident:` */
        if (pp_is_ident_tok(ps, k)) {
            if (allow_decl == 1 && pp_tok_is_str(&ps->tok, "async", 5)) {
                PPPos saved = pp_save(ps);
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind == PPT_FUNCTION && !ps->tok.has_lf_before) {
                    int is_gen = 0;
                    if (pp_next_token(ps) < 0) goto fail;
                    if (ps->tok.kind == '*') {
                        is_gen = 1;
                        if (pp_next_token(ps) < 0) goto fail;
                    }
                    if (pp_check_binding_ident(ps, &ps->tok) < 0) goto fail;
                    PPToken fn_tok = ps->tok;
                    uint64_t fnh = pp_fnv1a(fn_tok.ptr, fn_tok.len);
                    if (ps->cur_scope_id != ps->cur_func_scope_id) {
                        if (pp_scope_insert_lex(ps, fnh, 0) < 0)
                            goto fail;
                    } else {
                        if (pp_scope_insert_var(ps, fnh) < 0)
                            goto fail;
                    }
                    if (pp_next_token(ps) < 0) goto fail;
                    if (pp_parse_func_tail(ps, 0, 0, 0, 0, 0, is_gen, 1, 0, 0, 0, &fn_tok,
                                           NULL, NULL, NULL) < 0)
                        goto fail;
                    break;
                }
                pp_restore(ps, &saved);
            }
            uint8_t nc = (ps->p < ps->buf_end) ? *ps->p : 0;
            if (nc == ':' || nc == ' ' || nc == '\t' || nc == '\n' || nc == '\r' || nc == '/' || nc >= 0x80) {
                PPPos saved = pp_save(ps);
                uint64_t lh = pp_fnv1a(ps->tok.ptr, ps->tok.len);
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind == ':') {
                    /* Labeled statement */
                    for (int i = ps->label_base; i < ps->label_count; ++i) {
                        if (ps->labels[i].hash == lh) { ps->failed = 1; goto fail; }
                    }
                    if (ps->label_count >= PP_MAX_LABELS) { ps->failed = 1; goto fail; }
                    if (pp_next_token(ps) < 0) goto fail;
                    uint16_t nk = ps->tok.kind;
                    int is_iter = (nk == PPT_FOR || nk == PPT_WHILE || nk == PPT_DO);
                    /* Allow nested labels on iteration statements */
                    ps->labels[ps->label_count].hash = lh;
                    ps->labels[ps->label_count].is_iter = (uint8_t)is_iter;
                    ps->label_count++;
                    int r = pp_parse_statement(ps, 2);
                    ps->label_count--;
                    if (r < 0) goto fail;
                    break;
                }
                pp_restore(ps, &saved);
            }
        }
        if (pp_parse_expr(ps, 1) < 0) goto fail;
        if (pp_expect_semi(ps) < 0) goto fail;
        break;
    }
    ps->depth--;
    return 0;
fail:
    ps->depth--;
    return -1;
}

static int pp_parse_func_tail(PPState *ps, int is_expr, int is_arrow, int is_method,
                              int is_getter, int is_setter, int is_gen, int is_async,
                              int is_derived_ctor, int has_home_obj, int is_static_init,
                              const PPToken *func_name_tok,
                              int *out_defined_args, int *out_simple_params,
                              uint8_t *out_strict)
{
    if (unlikely(++ps->depth > PP_MAX_DEPTH || ((ps->depth & 15) == 0 && js_check_stack_overflow(ps->ctx->rt, 0)))) {
        ps->failed = 1;
        return -1;
    }
    /* Save enclosing function context */
    uint8_t s_strict = ps->strict;
    uint8_t s_gen = ps->in_gen;
    uint8_t s_async = ps->in_async;
    uint8_t s_fy = ps->forbid_yield;
    uint8_t s_fa = ps->forbid_await;
    uint8_t s_nt = ps->allow_new_target;
    uint8_t s_sup = ps->allow_super;
    uint8_t s_sc = ps->allow_super_call;
    uint8_t s_arg = ps->allow_arguments;
    uint8_t s_si = ps->in_static_init;
    uint8_t s_loop = ps->in_loop;
    uint8_t s_sw = ps->in_switch;
    uint8_t s_ad = ps->arrow_depth;
    int s_lcnt = ps->label_count;
    int s_lbase = ps->label_base;
    uint32_t s_scid = ps->cur_scope_id;
    uint32_t s_fscid = ps->cur_func_scope_id;
    uint32_t s_pscid = ps->cur_param_scope_id;
    int s_ssp = ps->scope_sp;
    int s_fssp = ps->func_scope_sp;

    ps->in_gen = 0; /* yield/await disallowed in parameter list per spec (checked below) */
    ps->in_async = 0;
    ps->in_loop = 0;
    ps->in_switch = 0;
    ps->label_base = ps->label_count;
    ps->in_static_init = (uint8_t)is_static_init;
    if (is_arrow) {
        if (ps->arrow_depth > 0) ps->arrow_depth++;
    } else if (is_static_init) {
        ps->allow_new_target = 1;
        ps->allow_super = 1;
        ps->allow_super_call = 0;
        ps->allow_arguments = 0;
        ps->arrow_depth = 0;
    } else {
        ps->allow_new_target = 1;
        ps->allow_super = (uint8_t)has_home_obj;
        ps->allow_super_call = (uint8_t)is_derived_ctor;
        ps->allow_arguments = 1;
        ps->arrow_depth = 0;
    }

    int simple_params = 1;
    int defined_args = 0;
    int arg_count = 0;
    int has_opt_arg = 0;
    uint32_t param_scope_id = pp_new_scope(ps);
    int must_unique_params = ps->strict || is_arrow || is_method;
    /* Remember first few simple param tokens in case `"use strict"` turns strict mode on later */
    PPToken saved_params[16];
    int saved_param_count = 0;
    int had_dup_param = 0;

    if (is_static_init) {
        /* static { ... } has no parameter list */
    } else if (is_arrow && ps->tok.kind != '(') {
        /* Single-identifier arrow parameter: x => ... */
        if (pp_check_binding_ident(ps, &ps->tok) < 0) goto fail;
        if (is_async && ps->tok.kind == PPT_AWAIT) { ps->failed = 1; goto fail; }
        saved_params[saved_param_count++] = ps->tok;
        if (pp_scope_insert(ps, param_scope_id, pp_fnv1a(ps->tok.ptr, ps->tok.len), 1) < 0) goto fail;
        defined_args = 1;
        arg_count = 1;
        if (pp_next_token(ps) < 0) goto fail;
    } else {
        if (pp_expect(ps, '(') < 0) goto fail;
        /* Per ECMA-262: yield/await are forbidden both as expressions AND identifiers in gen/async params */
        ps->in_gen = 0;
        ps->in_async = 0;
        ps->forbid_yield = (uint8_t)is_gen;
        ps->forbid_await = (uint8_t)is_async;
        while (ps->tok.kind != ')') {
            int rest = 0;
            if (ps->tok.kind == PPT_ELLIPSIS) {
                if (is_setter) { ps->failed = 1; goto fail; }
                rest = 1;
                simple_params = 0;
                has_opt_arg = 1;
                if (had_dup_param) { ps->failed = 1; goto fail; }
                must_unique_params = 1;
                if (pp_next_token(ps) < 0) goto fail;
            }
            if (ps->tok.kind == '[' || ps->tok.kind == '{') {
                simple_params = 0;
                if (had_dup_param) { ps->failed = 1; goto fail; }
                must_unique_params = 1;
                if (pp_parse_binding_pattern(ps, 0, param_scope_id, 1, 1, 1, &simple_params, NULL) < 0)
                    goto fail;
                arg_count++;
                if (!rest && ps->tok.kind == '=') {
                    has_opt_arg = 1;
                    if (pp_next_token(ps) < 0) goto fail;
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                }
                if (!has_opt_arg) defined_args++;
            } else {
                if (pp_check_binding_ident(ps, &ps->tok) < 0) goto fail;
                if (is_gen && ps->tok.kind == PPT_YIELD) { ps->failed = 1; goto fail; }
                if (is_async && ps->tok.kind == PPT_AWAIT) { ps->failed = 1; goto fail; }
                if (saved_param_count < 16)
                    saved_params[saved_param_count++] = ps->tok;
                uint64_t ph = pp_fnv1a(ps->tok.ptr, ps->tok.len);
                /* Track duplicate params even in sloppy mode (in case non-simple or "use strict") */
                if (must_unique_params) {
                    if (pp_scope_insert(ps, param_scope_id, ph, 1) < 0) goto fail;
                } else {
                    /* Check duplicate against already-seen params in param_scope_id */
                    if (pp_scope_insert(ps, param_scope_id, ph, 1) < 0) {
                        /* Duplicate param in sloppy simple function: legal unless later non-simple or "use strict"! */
                        ps->failed = 0;
                        had_dup_param = 1;
                    }
                }
                arg_count++;
                if (pp_next_token(ps) < 0) goto fail;
                if (!rest && ps->tok.kind == '=') {
                    simple_params = 0;
                    has_opt_arg = 1;
                    if (had_dup_param) { ps->failed = 1; goto fail; }
                    must_unique_params = 1;
                    if (pp_next_token(ps) < 0) goto fail;
                    if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
                } else if (!has_opt_arg) {
                    defined_args++;
                }
            }
            if (rest) {
                if (ps->tok.kind != ')') { ps->failed = 1; goto fail; }
                break;
            }
            if (ps->tok.kind == ',') {
                if (pp_next_token(ps) < 0) goto fail;
                if (ps->tok.kind == ')') break; /* ES2017 trailing comma */
            } else {
                break;
            }
        }
        if (pp_expect(ps, ')') < 0) goto fail;
        if (is_getter && arg_count != 0) { ps->failed = 1; goto fail; }
        if (is_setter && arg_count != 1) { ps->failed = 1; goto fail; }
    }

    ps->forbid_yield = 0;
    ps->forbid_await = is_static_init ? 1 : 0;
    ps->in_gen = (uint8_t)is_gen;
    ps->in_async = (uint8_t)is_async;
    uint32_t body_scope_id = pp_new_scope(ps);
    ps->func_scope_sp = ps->scope_sp;
    if (pp_scope_push(ps, body_scope_id, 0) < 0) goto fail;
    ps->cur_scope_id = body_scope_id;
    ps->cur_func_scope_id = body_scope_id;
    ps->cur_param_scope_id = is_static_init ? 0 : param_scope_id;

    if (is_arrow) {
        if (ps->tok.has_lf_before || ps->tok.kind != PPT_ARROW) { ps->failed = 1; goto fail; }
        if (pp_next_token(ps) < 0) goto fail;
        if (ps->tok.kind != '{') {
            if (pp_parse_assign_expr(ps, 1, NULL, NULL) < 0) goto fail;
            goto ok;
        }
    }

    if (pp_expect(ps, '{') < 0) goto fail;

    /* Directive prologue: check for `"use strict"` and legacy octal escapes */
    {
        int dir_saw_octal = 0;
        while (ps->tok.kind == PPT_STRING) {
            PPToken dtok = ps->tok;
            PPPos after_str = pp_save(ps);
            if (pp_next_token(ps) < 0) goto fail;
            int is_dir = (ps->tok.kind == ';' || ps->tok.kind == '}' || ps->tok.kind == PPT_EOF ||
                          ps->tok.has_lf_before);
            if (!is_dir) {
                pp_restore(ps, &after_str);
                break;
            }
            if (dtok.flags & PP_TF_OCTAL_STR) {
                if (ps->strict) { ps->failed = 1; goto fail; }
                dir_saw_octal = 1;
            }
            if (!(dtok.flags & PP_TF_ESCAPE) && dtok.len == 12 &&
                memcmp(dtok.ptr + 1, "use strict", 10) == 0) {
                if (!simple_params || had_dup_param || dir_saw_octal) { ps->failed = 1; goto fail; }
                ps->strict = 1;
                /* Re-validate function name & saved param names under strict mode */
                if (func_name_tok && pp_check_binding_ident(ps, func_name_tok) < 0) goto fail;
                for (int i = 0; i < saved_param_count; ++i) {
                    if (pp_check_binding_ident(ps, &saved_params[i]) < 0) goto fail;
                }
                if (arg_count > 16) {
                    /* More than 16 params + newly strict: let real parser double-check */
                    ps->failed = 1;
                    goto fail;
                }
            }
            if (ps->tok.kind == ';') {
                if (pp_next_token(ps) < 0) goto fail;
            }
        }
    }

    /* Check strict function name if already strict */
    if (ps->strict && func_name_tok && pp_check_binding_ident(ps, func_name_tok) < 0) goto fail;

    /* Parse body statements until '}' */
    while (ps->tok.kind != '}') {
        if (ps->tok.kind == PPT_EOF) { ps->failed = 1; goto fail; }
        if (pp_parse_statement(ps, 1) < 0) goto fail;
    }

    /* NOTE: If this is the root lazy function (out_defined_args != NULL), do NOT consume
     * the token after '}' via pp_next_token because the caller records exact src_end = ps->p! */
    if (out_defined_args) {
        /* ps->tok.ptr points to '}', ps->p points right after '}' */
        *out_defined_args = defined_args;
        if (out_simple_params) *out_simple_params = simple_params;
        if (out_strict) *out_strict = ps->strict;
    } else {
        if (pp_expect(ps, '}') < 0) goto fail;
    }

ok:
    if (out_defined_args && is_arrow && ps->tok.kind != '}') {
        *out_defined_args = defined_args;
        if (out_simple_params) *out_simple_params = simple_params;
        if (out_strict) *out_strict = ps->strict;
    }
    ps->strict = s_strict;
    ps->in_gen = s_gen;
    ps->in_async = s_async;
    ps->forbid_yield = s_fy;
    ps->forbid_await = s_fa;
    ps->allow_new_target = s_nt;
    ps->allow_super = s_sup;
    ps->allow_super_call = s_sc;
    ps->allow_arguments = s_arg;
    ps->in_static_init = s_si;
    ps->in_loop = s_loop;
    ps->in_switch = s_sw;
    ps->arrow_depth = s_ad;
    ps->label_count = s_lcnt;
    ps->label_base = s_lbase;
    ps->cur_scope_id = s_scid;
    ps->cur_func_scope_id = s_fscid;
    ps->cur_param_scope_id = s_pscid;
    ps->scope_sp = s_ssp;
    ps->func_scope_sp = s_fssp;
    ps->depth--;
    (void)is_expr;
    return 0;

fail:
    ps->strict = s_strict;
    ps->in_gen = s_gen;
    ps->in_async = s_async;
    ps->forbid_yield = s_fy;
    ps->forbid_await = s_fa;
    ps->allow_new_target = s_nt;
    ps->allow_super = s_sup;
    ps->allow_super_call = s_sc;
    ps->allow_arguments = s_arg;
    ps->in_static_init = s_si;
    ps->in_loop = s_loop;
    ps->in_switch = s_sw;
    ps->arrow_depth = s_ad;
    ps->label_count = s_lcnt;
    ps->label_base = s_lbase;
    ps->cur_scope_id = s_scid;
    ps->cur_func_scope_id = s_fscid;
    ps->cur_param_scope_id = s_pscid;
    ps->scope_sp = s_ssp;
    ps->func_scope_sp = s_fssp;
    ps->depth--;
    return -1;
}

/* ============================================================================
 * 5. Integration Hook in js_parse_function_decl2
 * ============================================================================ */

static BOOL qjs_parent_allows_lazy(JSFunctionDef *parent)
{
    for (JSFunctionDef *p = parent; p; p = p->parent) {
        if (p->has_with_var || p->has_eval_call)
            return FALSE;
        if (p->has_parameter_expressions && p->scope_level == ARG_SCOPE_INDEX)
            return FALSE;
    }
    return TRUE;
}

static BOOL qjs_parent_is_pure_global(JSFunctionDef *parent)
{
    return parent &&
           parent->parent == NULL &&
           parent->is_eval &&
           parent->eval_type == JS_EVAL_TYPE_GLOBAL &&
           parent->scope_level == parent->body_scope &&
           !parent->has_with_var &&
           !parent->has_eval_call;
}

/* Returns 1 if lazily pre-parsed (caller jumps to done:), 0 to fall back to eager parser. */
static int qjs_try_lazy_preparse(JSParseState *s, JSFunctionDef *fd,
                                 JSParseFunctionEnum func_type,
                                 JSFunctionKindEnum func_kind,
                                 const uint8_t *src_ptr,
                                 JSFunctionDef **pfd)
{
    if (!s->lazy_source || pfd != NULL)
        return 0;
    if (func_type == JS_PARSE_FUNC_CLASS_CONSTRUCTOR ||
        func_type == JS_PARSE_FUNC_DERIVED_CLASS_CONSTRUCTOR ||
        func_type == JS_PARSE_FUNC_CLASS_STATIC_INIT)
        return 0;
    if (!qjs_parent_allows_lazy(fd->parent))
        return 0;
    /* Arrow functions with expression body can be tiny; pre-parse only block-body arrows
       (and all non-arrow functions/methods/getters/setters). */
    const uint8_t *parse_ptr = s->token.ptr;
    if (parse_ptr < s->buf_start || parse_ptr >= s->buf_end ||
        src_ptr < s->buf_start || src_ptr > parse_ptr)
        return 0;

    BOOL pure_global = qjs_parent_is_pure_global(fd->parent);
    BOOL is_arrow = (func_type == JS_PARSE_FUNC_ARROW);
    BOOL track_idents = (!pure_global) || is_arrow;

    PPState ps;
    memset(&ps, 0, sizeof(ps));
    ps.ctx = s->ctx;
    ps.buf_start = s->buf_start;
    ps.buf_end = s->buf_end;
    ps.p = parse_ptr;
    ps.pool = &s->lazy_pool;
    ps.strict = (fd->js_mode & JS_MODE_STRICT) ? 1 : 0;
    ps.is_module = s->is_module ? 1 : 0;
    ps.allow_html_comments = s->allow_html_comments ? 1 : 0;
    ps.allow_new_target = fd->new_target_allowed ? 1 : 0;
    ps.allow_super = fd->super_allowed ? 1 : 0;
    ps.allow_super_call = fd->super_call_allowed ? 1 : 0;
    ps.allow_arguments = fd->arguments_allowed ? 1 : 0;
    ps.is_arrow_root = is_arrow ? 1 : 0;
    ps.arrow_depth = is_arrow ? 1 : 0;
    ps.track_idents = track_idents ? 1 : 0;

    /* Bump scope generation (O(1) reset of pool->scope_tab without memset!) */
    if (++ps.pool->scope_gen == 0) {
        if (ps.pool->scope_tab)
            memset(ps.pool->scope_tab, 0, (size_t)ps.pool->scope_cap * sizeof(JSLazyScopeEntry));
        ps.pool->scope_gen = 1;
    }
    ps.pool->scope_used = 0;
    ps.pool->next_scope_id = 0;

    if (pp_next_token(&ps) < 0)
        goto fallback;

    /* For arrow functions, skip expression-body arrows (keep them eager so we only lazy-parse `{...}` blocks) */
    if (is_arrow) {
        if (ps.tok.kind == '(') {
            int is_block = 0;
            if (!pp_is_arrow_parens_ex(&ps, &is_block) || !is_block)
                goto fallback;
        } else {
            PPPos check = pp_save(&ps);
            if (pp_next_token(&ps) < 0 || ps.tok.kind != PPT_ARROW) goto fallback;
            if (pp_next_token(&ps) < 0) goto fallback;
            int is_block = (ps.tok.kind == '{');
            pp_restore(&ps, &check);
            if (!is_block)
                goto fallback;
        }
    }

    int defined_args = 0, simple_params = 1;
    uint8_t final_strict = ps.strict;
    PPToken fn_tok_storage = {0};
    const PPToken *fn_tok = NULL;
    char fn_name_buf[64];
    if (fd->func_name != JS_ATOM_NULL &&
        (func_type == JS_PARSE_FUNC_STATEMENT || func_type == JS_PARSE_FUNC_VAR ||
         func_type == JS_PARSE_FUNC_EXPR)) {
        const char *ns = JS_AtomToCString(s->ctx, fd->func_name);
        if (ns) {
            size_t nlen = strlen(ns);
            if (nlen < sizeof(fn_name_buf)) {
                memcpy(fn_name_buf, ns, nlen + 1);
                fn_tok_storage.kind = (nlen >= 2 && nlen <= 10)
                    ? pp_match_keyword((const uint8_t *)fn_name_buf, (uint32_t)nlen)
                    : PPT_IDENT;
                fn_tok_storage.ptr = (const uint8_t *)fn_name_buf;
                fn_tok_storage.len = (uint32_t)nlen;
                fn_tok = &fn_tok_storage;
            }
            JS_FreeCString(s->ctx, ns);
        }
    }

    int r = pp_parse_func_tail(&ps,
                               fd->is_func_expr,
                               is_arrow,
                               func_type == JS_PARSE_FUNC_METHOD ||
                               func_type == JS_PARSE_FUNC_GETTER ||
                               func_type == JS_PARSE_FUNC_SETTER,
                               func_type == JS_PARSE_FUNC_GETTER,
                               func_type == JS_PARSE_FUNC_SETTER,
                               (func_kind & JS_FUNC_GENERATOR) != 0,
                               (func_kind & JS_FUNC_ASYNC) != 0,
                               0,
                               fd->has_home_object,
                               0,
                               fn_tok,
                               &defined_args, &simple_params, &final_strict);
    if (r < 0 || ps.failed || ps.tok.kind != '}')
        goto fallback;

    /* Success! Record lazy metadata on fd and advance QuickJS's JSParseState past '}' */
    const uint8_t *end_ptr = ps.p; /* points immediately after closing '}' */
    uint32_t base = s->lazy_base_offset;
    fd->is_lazy = TRUE;
    fd->defined_arg_count = defined_args;
    fd->has_simple_parameter_list = simple_params ? TRUE : FALSE;
    if (final_strict)
        fd->js_mode |= JS_MODE_STRICT;
    if ((ps.root_need_home_object || ps.has_eval_call) && fd->has_home_object)
        fd->need_home_object = TRUE;
    fd->lazy_src_start = base + (uint32_t)(src_ptr - s->buf_start);
    fd->lazy_src_end = base + (uint32_t)(end_ptr - s->buf_start);
    fd->lazy_parse_start = base + (uint32_t)(parse_ptr - s->buf_start);
    fd->lazy_parse_end = fd->lazy_src_end;
    fd->lazy_has_outer_eval = ps.has_eval_call;
    fd->lazy_uses_this = ps.uses_this;
    fd->lazy_uses_arguments = ps.uses_arguments;
    fd->lazy_uses_new_target = ps.uses_new_target;
    fd->lazy_uses_super = ps.uses_super;
    fd->lazy_uses_super_call = ps.uses_super_call;
    fd->lazy_source = s->lazy_source;
    s->lazy_source->ref_count++;

    if (track_idents && ps.id_cnt > 0 && !ps.has_eval_call) {
        uint64_t *arr = js_malloc(s->ctx, (size_t)ps.id_cnt * sizeof(uint64_t));
        if (!arr) {
            qjs_lazy_source_release(s->ctx->rt, fd->lazy_source);
            fd->lazy_source = NULL;
            fd->is_lazy = FALSE;
            goto fallback;
        }
        uint32_t out_i = 0;
        for (uint32_t i = 0; i < ps.id_cap; ++i) {
            if (ps.id_tab[i])
                arr[out_i++] = ps.id_tab[i];
        }
        fd->lazy_ident_hashes = arr;
        fd->lazy_ident_count = out_i;
    }

    if (ps.id_tab && ps.id_tab != ps.id_inline)
        js_free(s->ctx, ps.id_tab);

    /* Advance QuickJS lexer to the token right after '}' (next_token frees previous s->token) */
    s->buf_ptr = end_ptr;
    s->last_ptr = end_ptr;
    s->got_lf = FALSE;
    if (next_token(s))
        return -1;
    return 1;

fallback:
    if (ps.id_tab && ps.id_tab != ps.id_inline)
        js_free(s->ctx, ps.id_tab);
    return 0;
}

/* ============================================================================
 * 6. Outer Closure Resolution for Depth >= 2 / Block-Scoped / Module Lazy Funcs
 * ============================================================================ */

static int qjs_lazy_ident_set_contains(const uint64_t *arr, uint32_t cnt, uint64_t h)
{
    for (uint32_t i = 0; i < cnt; ++i) {
        if (arr[i] == h)
            return 1;
    }
    return 0;
}

static int qjs_lazy_build_pvar_index(JSContext *ctx, JSFunctionDef *cur)
{
    if (cur->lazy_pvar_head)
        return 0;
    int total = cur->arg_count + cur->var_count;
    if (total <= 0)
        return 0;
    int buckets = 128;
    while (buckets < total * 2)
        buckets <<= 1;
    int *head = js_malloc(ctx, (size_t)buckets * sizeof(int));
    JSLazyParentVarEntry *entries = js_malloc(ctx, (size_t)total * sizeof(JSLazyParentVarEntry));
    if (!head || !entries) {
        js_free(ctx, head);
        js_free(ctx, entries);
        return -1;
    }
    memset(head, -1, (size_t)buckets * sizeof(int));
    int mask = buckets - 1;
    int cnt = 0;
    for (int i = 0; i < cur->arg_count; ++i) {
        JSAtom vn = cur->args[i].var_name;
        if (vn != JS_ATOM_NULL && vn != JS_ATOM__ret_) {
            uint64_t h = pp_fnv1a_atom(ctx, vn);
            uint32_t b = (uint32_t)h & (uint32_t)mask;
            entries[cnt].hash = h;
            entries[cnt].idx = -(i + 1);
            entries[cnt].next = head[b];
            head[b] = cnt++;
        }
    }
    for (int i = 0; i < cur->var_count; ++i) {
        JSAtom vn = cur->vars[i].var_name;
        if (vn != JS_ATOM_NULL && vn != JS_ATOM__ret_) {
            uint64_t h = pp_fnv1a_atom(ctx, vn);
            uint32_t b = (uint32_t)h & (uint32_t)mask;
            entries[cnt].hash = h;
            entries[cnt].idx = i;
            entries[cnt].next = head[b];
            head[b] = cnt++;
        }
    }
    cur->lazy_pvar_head = head;
    cur->lazy_pvar_entries = entries;
    cur->lazy_pvar_mask = mask;
    cur->lazy_pvar_count = cnt;
    return 0;
}

static int qjs_lazy_scope_contains(JSFunctionDef *cur, int child_scope, int target_scope)
{
    for (int sc = child_scope; sc > 0; sc = cur->scopes[sc].parent) {
        if (sc == target_scope)
            return 1;
    }
    return 0;
}

/* Build a quick open-addressed set from fd->lazy_ident_hashes when count is larger */
static int qjs_lazy_resolve_outer_closures(JSContext *ctx, JSFunctionDef *fd)
{
    JSFunctionDef *parent = fd->parent;
    if (!parent)
        return 0;

    /* Fast path: Depth-1 pure global non-arrow function has ZERO outer closures! */
    if (qjs_parent_is_pure_global(parent) && fd->func_type != JS_PARSE_FUNC_ARROW)
        return 0;

    /* If any ancestor has eval/with (possibly discovered AFTER fd was parsed),
       conservatively capture all visible ancestor vars (including _var_ / _arg_var_ / _with_)! */
    BOOL ancestor_eval_or_with = FALSE;
    for (JSFunctionDef *p = parent; p; p = p->parent) {
        if (p->has_eval_call || p->has_with_var) {
            ancestor_eval_or_with = TRUE;
            break;
        }
    }

    /* Quick hash table over fd's referenced identifiers if > 16 */
    uint64_t *ht = NULL;
    uint32_t hmask = 0;
    BOOL capture_all = fd->lazy_has_outer_eval || ancestor_eval_or_with;
    if (!capture_all && fd->lazy_ident_count > 16) {
        uint32_t cap = 64;
        while (cap < fd->lazy_ident_count * 2)
            cap <<= 1;
        ht = js_mallocz(ctx, (size_t)cap * sizeof(uint64_t));
        if (!ht)
            return -1;
        hmask = cap - 1;
        for (uint32_t i = 0; i < fd->lazy_ident_count; ++i) {
            uint64_t v = fd->lazy_ident_hashes[i];
            uint32_t sl = (uint32_t)v & hmask;
            while (ht[sl]) sl = (sl + 1) & hmask;
            ht[sl] = v;
        }
    }

    /* Track already-bound outer var names so inner bindings shadow outer ones */
    uint64_t seen_inline[32];
    uint64_t *seen = seen_inline;
    uint32_t seen_cap = 32, seen_cnt = 0;

    BOOL need_this = (fd->func_type == JS_PARSE_FUNC_ARROW) && (fd->lazy_uses_this || capture_all);
    BOOL need_args = (fd->func_type == JS_PARSE_FUNC_ARROW) && (fd->lazy_uses_arguments || capture_all);
    BOOL need_nt = (fd->func_type == JS_PARSE_FUNC_ARROW) && (fd->lazy_uses_new_target || capture_all);
    BOOL need_sup = (fd->func_type == JS_PARSE_FUNC_ARROW) && (fd->lazy_uses_super || capture_all);
    BOOL need_sup_call = (fd->func_type == JS_PARSE_FUNC_ARROW) && (fd->lazy_uses_super_call || capture_all);
    BOOL need_cfi = need_sup_call;
    uint64_t args_hash = pp_fnv1a((const uint8_t *)"arguments", 9);

    JSFunctionDef *cur = fd;
    for (;;) {
        int scope_level = cur->parent_scope_level;
        cur = cur->parent;
        if (!cur)
            break;

        /* Pseudo variables for arrow functions (cannot be shadowed by user vars) */
        if (need_this && cur->has_this_binding) {
            if (cur->this_var_idx < 0)
                cur->this_var_idx = add_var_this(ctx, cur);
            if (cur->this_var_idx >= 0) {
                JSVarDef *vd = &cur->vars[cur->this_var_idx];
                capture_var(cur, vd);
                if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, cur->this_var_idx,
                                    vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                    goto fail;
            }
            need_this = FALSE;
        }
        if (need_nt && cur->has_this_binding) {
            if (cur->new_target_var_idx < 0)
                cur->new_target_var_idx = add_var(ctx, cur, JS_ATOM_new_target);
            if (cur->new_target_var_idx >= 0) {
                JSVarDef *vd = &cur->vars[cur->new_target_var_idx];
                capture_var(cur, vd);
                if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, cur->new_target_var_idx,
                                    vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                    goto fail;
            }
            need_nt = FALSE;
        }
        if (need_sup && cur->has_this_binding) {
            if (cur->has_home_object) {
                if (cur->home_object_var_idx < 0)
                    cur->home_object_var_idx = add_var(ctx, cur, JS_ATOM_home_object);
                cur->need_home_object = TRUE;
                if (cur->home_object_var_idx >= 0) {
                    JSVarDef *vd = &cur->vars[cur->home_object_var_idx];
                    capture_var(cur, vd);
                    if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, cur->home_object_var_idx,
                                        vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                        goto fail;
                }
            }
            need_sup = FALSE;
        }
        if (need_sup_call && cur->has_this_binding) {
            if (cur->is_derived_class_constructor) {
                if (cur->this_active_func_var_idx < 0)
                    cur->this_active_func_var_idx = add_var(ctx, cur, JS_ATOM_this_active_func);
                if (cur->this_active_func_var_idx >= 0) {
                    JSVarDef *vd = &cur->vars[cur->this_active_func_var_idx];
                    capture_var(cur, vd);
                    if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, cur->this_active_func_var_idx,
                                        vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                        goto fail;
                }
            } else {
                need_cfi = FALSE;
            }
            need_sup_call = FALSE;
        }
        if (need_cfi) {
            int cidx = cur->scopes[scope_level].first;
            while (cidx >= 0) {
                JSVarDef *vd = &cur->vars[cidx];
                if (vd->var_name == JS_ATOM_class_fields_init) {
                    capture_var(cur, vd);
                    if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, cidx,
                                        vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                        goto fail;
                    need_cfi = FALSE;
                    break;
                }
                cidx = vd->scope_next;
            }
        }

        /* Helper macro to test if var_name is referenced by fd and not already shadowed */
#define QJS_CHECK_AND_CAPTURE_NAME(VNAME, ON_MATCH) do { \
            JSAtom _vn = (VNAME); \
            if (_vn != JS_ATOM_NULL && _vn != JS_ATOM__ret_) { \
                uint64_t _h = pp_fnv1a_atom(ctx, _vn); \
                int _already = 0; \
                for (uint32_t _si = 0; _si < seen_cnt; ++_si) { \
                    if (seen[_si] == _h) { _already = 1; break; } \
                } \
                if (!_already) { \
                    int _hit = capture_all; \
                    if (!_hit) { \
                        if (ht) { \
                            uint32_t _sl = (uint32_t)_h & hmask; \
                            while (ht[_sl]) { if (ht[_sl] == _h) { _hit = 1; break; } _sl = (_sl + 1) & hmask; } \
                        } else { \
                            _hit = qjs_lazy_ident_set_contains(fd->lazy_ident_hashes, fd->lazy_ident_count, _h); \
                        } \
                    } \
                    if (_hit) { \
                        if (seen_cnt == seen_cap) { \
                            uint32_t _nc = seen_cap * 2; \
                            uint64_t *_ns = js_malloc(ctx, (size_t)_nc * sizeof(uint64_t)); \
                            if (!_ns) goto fail; \
                            memcpy(_ns, seen, (size_t)seen_cnt * sizeof(uint64_t)); \
                            if (seen != seen_inline) js_free(ctx, seen); \
                            seen = _ns; seen_cap = _nc; \
                        } \
                        seen[seen_cnt++] = _h; \
                        ON_MATCH; \
                    } \
                } \
            } \
        } while (0)

        if (!capture_all && fd->lazy_ident_count == 0)
            goto after_local_vars;

        /* Fast O(|child_idents|) path for large parent scopes */
        if (!capture_all && !cur->has_parameter_expressions && cur->var_count >= 64) {
            if (qjs_lazy_build_pvar_index(ctx, cur) < 0)
                goto fail;
            if (cur->lazy_pvar_head) {
                for (uint32_t ci = 0; ci < fd->lazy_ident_count; ++ci) {
                    uint64_t h = fd->lazy_ident_hashes[ci];
                    int already = 0;
                    for (uint32_t si = 0; si < seen_cnt; ++si) {
                        if (seen[si] == h) { already = 1; break; }
                    }
                    if (already) continue;
                    uint32_t b = (uint32_t)h & (uint32_t)cur->lazy_pvar_mask;
                    int best_scoped_idx = -1;
                    int best_scoped_depth = -1;
                    int best_unscoped_idx = -1;
                    int best_arg_idx = -1;
                    for (int ei = cur->lazy_pvar_head[b]; ei >= 0; ei = cur->lazy_pvar_entries[ei].next) {
                        if (cur->lazy_pvar_entries[ei].hash != h) continue;
                        int vidx = cur->lazy_pvar_entries[ei].idx;
                        if (vidx < 0) {
                            best_arg_idx = -vidx - 1;
                        } else {
                            int sl = cur->vars[vidx].scope_level;
                            if (sl == 0) {
                                best_unscoped_idx = vidx;
                            } else if (qjs_lazy_scope_contains(cur, scope_level, sl)) {
                                if (sl > best_scoped_depth) {
                                    best_scoped_depth = sl;
                                    best_scoped_idx = vidx;
                                }
                            }
                        }
                    }
                    int matched = 0;
                    if (best_scoped_idx >= 0) {
                        JSVarDef *vd = &cur->vars[best_scoped_idx];
                        capture_var(cur, vd);
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, best_scoped_idx,
                                            vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                            goto fail;
                        matched = 1;
                    } else if (best_unscoped_idx >= 0) {
                        JSVarDef *vd = &cur->vars[best_unscoped_idx];
                        capture_var(cur, vd);
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, best_unscoped_idx,
                                            vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                            goto fail;
                        matched = 1;
                    } else if (best_arg_idx >= 0) {
                        JSVarDef *vd = &cur->args[best_arg_idx];
                        capture_var(cur, vd);
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_ARG, best_arg_idx,
                                            vd->var_name, FALSE, vd->is_lexical, JS_VAR_NORMAL) < 0)
                            goto fail;
                        matched = 1;
                    }
                    if (matched) {
                        if (seen_cnt == seen_cap) {
                            uint32_t nc = seen_cap * 2;
                            uint64_t *ns = js_malloc(ctx, (size_t)nc * sizeof(uint64_t));
                            if (!ns) goto fail;
                            memcpy(ns, seen, (size_t)seen_cnt * sizeof(uint64_t));
                            if (seen != seen_inline) js_free(ctx, seen);
                            seen = ns; seen_cap = nc;
                        }
                        seen[seen_cnt++] = h;
                    }
                }
                if (cur->is_func_expr && cur->func_name != JS_ATOM_NULL) {
                    QJS_CHECK_AND_CAPTURE_NAME(cur->func_name, {
                        int fidx = add_func_var(ctx, cur, cur->func_name);
                        if (fidx >= 0) {
                            JSVarDef *vd = &cur->vars[fidx];
                            capture_var(cur, vd);
                            if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, fidx,
                                                vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                                goto fail;
                        }
                    });
                }
                goto after_local_vars;
            }
        }

        /* 1. Lexical scoped variables visible at scope_level */
        int idx = cur->scopes[scope_level].first;
        while (idx >= 0) {
            JSVarDef *vd = &cur->vars[idx];
            QJS_CHECK_AND_CAPTURE_NAME(vd->var_name, {
                capture_var(cur, vd);
                if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, idx,
                                    vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                    goto fail;
            });
            idx = vd->scope_next;
        }
        BOOL is_arg_scope = (idx == ARG_SCOPE_END);
        if (!is_arg_scope) {
            /* 2. Function arguments */
            for (int i = 0; i < cur->arg_count; ++i) {
                JSVarDef *vd = &cur->args[i];
                QJS_CHECK_AND_CAPTURE_NAME(vd->var_name, {
                    capture_var(cur, vd);
                    if (get_closure_var(ctx, fd, cur, JS_CLOSURE_ARG, i,
                                        vd->var_name, FALSE, vd->is_lexical, JS_VAR_NORMAL) < 0)
                        goto fail;
                });
            }
            /* 3. Unscoped local vars (scope_level == 0) */
            for (int i = 0; i < cur->var_count; ++i) {
                JSVarDef *vd = &cur->vars[i];
                if (vd->scope_level == 0) {
                    QJS_CHECK_AND_CAPTURE_NAME(vd->var_name, {
                        capture_var(cur, vd);
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, i,
                                            vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                            goto fail;
                    });
                }
            }
            /* 4. Named function expression self-name */
            if (cur->is_func_expr && cur->func_name != JS_ATOM_NULL) {
                QJS_CHECK_AND_CAPTURE_NAME(cur->func_name, {
                    int fidx = add_func_var(ctx, cur, cur->func_name);
                    if (fidx >= 0) {
                        JSVarDef *vd = &cur->vars[fidx];
                        capture_var(cur, vd);
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, fidx,
                                            vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                            goto fail;
                    }
                });
            }
        }

        /* 5. Implicit 'arguments' binding (only if not shadowed by lexical/param/var 'arguments') */
    after_local_vars:
        if (need_args && cur->has_arguments_binding) {
            int args_seen = 0;
            for (uint32_t si = 0; si < seen_cnt; ++si) {
                if (seen[si] == args_hash) {
                    args_seen = 1;
                    break;
                }
            }
            if (!args_seen) {
                int aidx = add_arguments_var(ctx, cur);
                if (aidx >= 0) {
                    JSVarDef *vd = &cur->vars[aidx];
                    capture_var(cur, vd);
                    if (get_closure_var(ctx, fd, cur, JS_CLOSURE_LOCAL, aidx,
                                        vd->var_name, vd->is_const, vd->is_lexical, vd->var_kind) < 0)
                        goto fail;
                    if (seen_cnt == seen_cap) {
                        uint32_t nc = seen_cap * 2;
                        uint64_t *ns = js_malloc(ctx, (size_t)nc * sizeof(uint64_t));
                        if (!ns) goto fail;
                        memcpy(ns, seen, (size_t)seen_cnt * sizeof(uint64_t));
                        if (seen != seen_inline) js_free(ctx, seen);
                        seen = ns; seen_cap = nc;
                    }
                    seen[seen_cnt++] = args_hash;
                }
            }
            need_args = FALSE;
        }

        /* 6. Module / direct-eval / pre-populated outer closures on cur */
        if (cur->is_eval || cur->is_materializing) {
            for (int i = 0; i < cur->closure_var_count; ++i) {
                JSClosureVar *cv = &cur->closure_var[i];
                if (cv->closure_type == JS_CLOSURE_GLOBAL ||
                    cv->closure_type == JS_CLOSURE_GLOBAL_DECL ||
                    cv->closure_type == JS_CLOSURE_GLOBAL_REF)
                    continue;
                if (cv->var_name == JS_ATOM_this) {
                    if (need_this) {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                        need_this = FALSE;
                    }
                    continue;
                }
                if (cv->var_name == JS_ATOM_new_target) {
                    if (need_nt) {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                        need_nt = FALSE;
                    }
                    continue;
                }
                if (cv->var_name == JS_ATOM_home_object) {
                    if (need_sup) {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                        need_sup = FALSE;
                    }
                    continue;
                }
                if (cv->var_name == JS_ATOM_this_active_func) {
                    if (need_sup_call) {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                        need_sup_call = FALSE;
                    }
                    continue;
                }
                if (cv->var_name == JS_ATOM_class_fields_init) {
                    if (need_cfi) {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                        need_cfi = FALSE;
                    }
                    continue;
                }
                if (cv->var_name == JS_ATOM__var_ ||
                    cv->var_name == JS_ATOM__arg_var_ ||
                    cv->var_name == JS_ATOM__with_) {
                    if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                        cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                        goto fail;
                    continue;
                }
                if (need_args && cv->var_name == JS_ATOM_arguments) {
                    int args_seen = 0;
                    for (uint32_t si = 0; si < seen_cnt; ++si) {
                        if (seen[si] == args_hash) {
                            args_seen = 1;
                            break;
                        }
                    }
                    if (!args_seen) {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                        if (seen_cnt == seen_cap) {
                            uint32_t nc = seen_cap * 2;
                            uint64_t *ns = js_malloc(ctx, (size_t)nc * sizeof(uint64_t));
                            if (!ns) goto fail;
                            memcpy(ns, seen, (size_t)seen_cnt * sizeof(uint64_t));
                            if (seen != seen_inline) js_free(ctx, seen);
                            seen = ns; seen_cap = nc;
                        }
                        seen[seen_cnt++] = args_hash;
                    }
                    need_args = FALSE;
                    continue;
                }
                if (capture_all || fd->lazy_ident_count > 0) {
                    QJS_CHECK_AND_CAPTURE_NAME(cv->var_name, {
                        if (get_closure_var(ctx, fd, cur, JS_CLOSURE_REF, i,
                                            cv->var_name, cv->is_const, cv->is_lexical, cv->var_kind) < 0)
                            goto fail;
                    });
                }
            }
            break;
        }
#undef QJS_CHECK_AND_CAPTURE_NAME
    }

    if (seen != seen_inline)
        js_free(ctx, seen);
    js_free(ctx, ht);
    return 0;

fail:
    if (seen != seen_inline)
        js_free(ctx, seen);
    js_free(ctx, ht);
    return -1;
}

/* ============================================================================
 * 7. Create Lazy JSFunctionBytecode Stub & On-Demand Materializer
 * ============================================================================ */

static JSValue qjs_create_lazy_function(JSContext *ctx, JSFunctionDef *fd)
{
    int r = qjs_lazy_resolve_outer_closures(ctx, fd);
    if (r < 0) {
        js_free_function_def(ctx, fd);
        return JS_EXCEPTION;
    }

    int function_size = fd->strip_debug ? (int)offsetof(JSFunctionBytecode, debug) : (int)sizeof(JSFunctionBytecode);
    int closure_var_offset = function_size;
    function_size += fd->closure_var_count * (int)sizeof(*fd->closure_var);

    JSLazyFuncInfo *info = js_mallocz(ctx, sizeof(*info));
    if (!info) {
        js_free_function_def(ctx, fd);
        return JS_EXCEPTION;
    }
    JSFunctionBytecode *b = js_mallocz(ctx, (size_t)function_size);
    if (!b) {
        js_free(ctx, info);
        js_free_function_def(ctx, fd);
        return JS_EXCEPTION;
    }
    js_rc(b)->ref_count = 1;

    info->source = fd->lazy_source;
    fd->lazy_source = NULL; /* transfer ref to info */
    info->compiled = NULL;
    info->src_start = fd->lazy_src_start;
    info->src_end = fd->lazy_src_end;
    info->parse_start = fd->lazy_parse_start;
    info->parse_end = fd->lazy_parse_end;
    info->func_type = (uint8_t)fd->func_type;
    info->is_func_expr = fd->is_func_expr ? 1 : 0;
    info->outer_closure_count = (uint16_t)fd->closure_var_count;

    b->is_lazy = 1;
    b->lazy_info = info;
    b->js_mode = fd->js_mode;
    b->has_prototype = fd->has_prototype;
    b->has_simple_parameter_list = fd->has_simple_parameter_list;
    b->is_derived_class_constructor = fd->is_derived_class_constructor;
    b->need_home_object = fd->need_home_object;
    b->func_kind = fd->func_kind;
    b->new_target_allowed = fd->new_target_allowed;
    b->super_call_allowed = fd->super_call_allowed;
    b->super_allowed = fd->super_allowed;
    b->arguments_allowed = fd->arguments_allowed;
    b->defined_arg_count = fd->defined_arg_count;
    b->func_name = fd->func_name;
    fd->func_name = JS_ATOM_NULL;
    b->realm = JS_DupContext(ctx);
    b->closure_var_count = fd->closure_var_count;
    if (b->closure_var_count) {
        b->closure_var = (void *)((uint8_t *)b + closure_var_offset);
        memcpy(b->closure_var, fd->closure_var, (size_t)b->closure_var_count * sizeof(*b->closure_var));
        js_free(ctx, fd->closure_var);
        fd->closure_var = NULL;
        fd->closure_var_count = 0;
    }

    if (!fd->strip_debug) {
        b->has_debug = 1;
        b->debug.filename = fd->filename;
        fd->filename = JS_ATOM_NULL;
        b->debug.source = NULL;
        b->debug.source_len = 0;
    }

    add_gc_object(ctx->rt, &b->header, JS_GC_OBJ_TYPE_FUNCTION_BYTECODE);
    js_free_function_def(ctx, fd);

    if (r == 1) {
        /* Ancestor had eval/with -> materialize eagerly right now! */
        JSFunctionBytecode *b_real = qjs_materialize_bytecode(ctx, b);
        if (!b_real) {
            JS_FreeValue(ctx, JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b));
            return JS_EXCEPTION;
        }
        JS_DupValue(ctx, JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b_real));
        JS_FreeValue(ctx, JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b));
        return JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b_real);
    }

    return JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b);
}

/* Parse & compile a single lazy JSFunctionBytecode into a real immutable JSFunctionBytecode.
 * Caches result in b_lazy->lazy_info->compiled (borrowed pointer returned). */
static JSFunctionBytecode *qjs_materialize_bytecode(JSContext *ctx, JSFunctionBytecode *b_lazy)
{
    if (!b_lazy->is_lazy)
        return b_lazy;
    JSLazyFuncInfo *info = b_lazy->lazy_info;
    if (!info) {
        JS_ThrowInternalError(ctx, "missing lazy function info");
        return NULL;
    }
    if (info->compiled)
        return info->compiled;

    JSContext *realm = b_lazy->realm ? b_lazy->realm : ctx;
    JSLazySource *src = info->source;
    const char *slice = src->buf + info->parse_start;
    size_t slice_len = (size_t)(info->parse_end - info->parse_start);
    const char *fname = JS_AtomToCString(realm, src->filename);
    if (!fname)
        return NULL;

    uint32_t base_line = 0, base_col = 0;
    qjs_lazy_source_line_col(realm, src, info->parse_start, &base_line, &base_col);

    JSParseState s1, *s = &s1;
    js_parse_init(realm, s, slice, slice_len, fname);
    s->get_line_col_cache.base_line = base_line;
    s->get_line_col_cache.base_col = base_col;
    s->is_module = src->is_module;
    s->allow_html_comments = src->allow_html_comments;
    s->lazy_source = src;
    src->ref_count++;
    s->lazy_base_offset = info->parse_start;

    JSParseFunctionEnum func_type = (JSParseFunctionEnum)info->func_type;
    JSFunctionKindEnum func_kind = (JSFunctionKindEnum)b_lazy->func_kind;
    BOOL is_expr = info->is_func_expr != 0;

    JSFunctionDef *fd = js_new_function_def(realm, NULL, FALSE, is_expr, fname,
                                            s->buf_start, &s->get_line_col_cache);
    if (!fd) {
        JS_FreeCString(realm, fname);
        qjs_lazy_source_release(realm->rt, s->lazy_source);
        qjs_lazy_pool_free(realm, &s->lazy_pool);
        return NULL;
    }
    s->cur_func = fd;
    fd->is_materializing = TRUE;
    fd->strip_source = src->strip_source;
    fd->strip_debug = src->strip_debug;
    fd->func_name = JS_DupAtom(realm, b_lazy->func_name);
    fd->js_mode = b_lazy->js_mode;
    fd->has_prototype = b_lazy->has_prototype;
    fd->has_home_object = (func_type == JS_PARSE_FUNC_METHOD ||
                           func_type == JS_PARSE_FUNC_GETTER ||
                           func_type == JS_PARSE_FUNC_SETTER ||
                           func_type == JS_PARSE_FUNC_CLASS_CONSTRUCTOR ||
                           func_type == JS_PARSE_FUNC_DERIVED_CLASS_CONSTRUCTOR);
    fd->need_home_object = b_lazy->need_home_object;
    fd->has_arguments_binding = (func_type != JS_PARSE_FUNC_ARROW &&
                                 func_type != JS_PARSE_FUNC_CLASS_STATIC_INIT);
    fd->has_this_binding = fd->has_arguments_binding;
    fd->is_derived_class_constructor = b_lazy->is_derived_class_constructor;
    fd->new_target_allowed = b_lazy->new_target_allowed;
    fd->super_call_allowed = b_lazy->super_call_allowed;
    fd->super_allowed = b_lazy->super_allowed;
    fd->arguments_allowed = b_lazy->arguments_allowed;
    fd->func_kind = func_kind;
    fd->func_type = func_type;

    /* Pre-populate outer closures [0 .. K-1] matching b_lazy->closure_var exactly! */
    if (b_lazy->closure_var_count > 0) {
        fd->closure_var = js_malloc(realm, (size_t)b_lazy->closure_var_count * sizeof(JSClosureVar));
        if (!fd->closure_var)
            goto fail_fd;
        fd->closure_var_size = b_lazy->closure_var_count;
        fd->closure_var_count = b_lazy->closure_var_count;
        for (int i = 0; i < b_lazy->closure_var_count; ++i) {
            fd->closure_var[i] = b_lazy->closure_var[i];
            fd->closure_var[i].var_name = JS_DupAtom(realm, b_lazy->closure_var[i].var_name);
        }
    }

    if (next_token(s))
        goto fail_fd;

    /* Parse parameters using QuickJS's exact parameter parser logic */
    fd->has_simple_parameter_list = TRUE;
    fd->has_parameter_expressions = FALSE;
    BOOL has_opt_arg = FALSE;
    if (func_type == JS_PARSE_FUNC_ARROW && s->token.val == TOK_IDENT) {
        if (s->token.u.ident.is_reserved) {
            js_parse_error_reserved_identifier(s);
            goto fail_fd;
        }
        if (add_arg(realm, fd, s->token.u.ident.atom) < 0)
            goto fail_fd;
        fd->defined_arg_count = 1;
    } else if (func_type != JS_PARSE_FUNC_CLASS_STATIC_INIT) {
        if (s->token.val == '(') {
            int skip_bits;
            js_parse_skip_parens_token(s, &skip_bits, FALSE);
            if (skip_bits & SKIP_HAS_ASSIGNMENT)
                fd->has_parameter_expressions = TRUE;
            if (next_token(s))
                goto fail_fd;
        } else {
            if (js_parse_expect(s, '('))
                goto fail_fd;
        }
        if (fd->has_parameter_expressions) {
            fd->scope_level = -1;
            if (push_scope(s) < 0)
                goto fail_fd;
        }
        while (s->token.val != ')') {
            JSAtom name;
            BOOL rest = FALSE;
            int idx, has_initializer;
            if (s->token.val == TOK_ELLIPSIS) {
                fd->has_simple_parameter_list = FALSE;
                rest = TRUE;
                if (next_token(s))
                    goto fail_fd;
            }
            if (s->token.val == '[' || s->token.val == '{') {
                fd->has_simple_parameter_list = FALSE;
                if (rest) {
                    emit_op(s, OP_rest);
                    emit_u16(s, fd->arg_count);
                } else {
                    idx = add_arg(realm, fd, JS_ATOM_NULL);
                    if (idx < 0) goto fail_fd;
                    emit_op(s, OP_get_arg);
                    emit_u16(s, idx);
                }
                has_initializer = js_parse_destructuring_element(s,
                    fd->has_parameter_expressions ? TOK_LET : TOK_VAR,
                    1, TRUE, -1, TRUE, FALSE);
                if (has_initializer < 0) goto fail_fd;
                if (has_initializer) has_opt_arg = TRUE;
                if (!has_opt_arg) fd->defined_arg_count++;
            } else if (s->token.val == TOK_IDENT) {
                if (s->token.u.ident.is_reserved) {
                    js_parse_error_reserved_identifier(s);
                    goto fail_fd;
                }
                name = s->token.u.ident.atom;
                if (fd->has_parameter_expressions) {
                    if (js_parse_check_duplicate_parameter(s, name))
                        goto fail_fd;
                    if (define_var(s, fd, name, JS_VAR_DEF_LET) < 0)
                        goto fail_fd;
                }
                idx = add_arg(realm, fd, name);
                if (idx < 0) goto fail_fd;
                if (next_token(s)) goto fail_fd;
                if (rest) {
                    emit_op(s, OP_rest);
                    emit_u16(s, idx);
                    if (fd->has_parameter_expressions) {
                        emit_op(s, OP_dup);
                        emit_op(s, OP_scope_put_var_init);
                        emit_atom(s, name);
                        emit_u16(s, fd->scope_level);
                    }
                    emit_op(s, OP_put_arg);
                    emit_u16(s, idx);
                    fd->has_simple_parameter_list = FALSE;
                    has_opt_arg = TRUE;
                } else if (s->token.val == '=') {
                    int label;
                    fd->has_simple_parameter_list = FALSE;
                    has_opt_arg = TRUE;
                    if (next_token(s)) goto fail_fd;
                    label = new_label(s);
                    emit_op(s, OP_get_arg);
                    emit_u16(s, idx);
                    emit_op(s, OP_dup);
                    emit_op(s, OP_undefined);
                    emit_op(s, OP_strict_eq);
                    emit_goto(s, OP_if_false, label);
                    emit_op(s, OP_drop);
                    if (js_parse_assign_expr(s)) goto fail_fd;
                    set_object_name(s, name);
                    emit_op(s, OP_dup);
                    emit_op(s, OP_put_arg);
                    emit_u16(s, idx);
                    emit_label(s, label);
                    emit_op(s, OP_scope_put_var_init);
                    emit_atom(s, name);
                    emit_u16(s, fd->scope_level);
                } else {
                    if (!has_opt_arg) fd->defined_arg_count++;
                    if (fd->has_parameter_expressions) {
                        emit_op(s, OP_get_arg);
                        emit_u16(s, idx);
                        emit_op(s, OP_scope_put_var_init);
                        emit_atom(s, name);
                        emit_u16(s, fd->scope_level);
                    }
                }
            } else {
                js_parse_error(s, "missing formal parameter");
                goto fail_fd;
            }
            if (rest && s->token.val != ')') {
                js_parse_expect(s, ')');
                goto fail_fd;
            }
            if (s->token.val == ')') break;
            if (js_parse_expect(s, ',')) goto fail_fd;
        }
    }

    if (fd->has_parameter_expressions) {
        int idx = fd->scopes[fd->scope_level].first;
        while (idx >= 0) {
            JSVarDef *vd = &fd->vars[idx];
            if (vd->scope_level != fd->scope_level)
                break;
            if (find_var(realm, fd, vd->var_name) < 0) {
                if (add_var(realm, fd, vd->var_name) < 0) goto fail_fd;
                vd = &fd->vars[idx];
                emit_op(s, OP_scope_get_var);
                emit_atom(s, vd->var_name);
                emit_u16(s, fd->scope_level);
                emit_op(s, OP_scope_put_var);
                emit_atom(s, vd->var_name);
                emit_u16(s, 0);
            }
            idx = vd->scope_next;
        }
        emit_op(s, OP_leave_scope);
        emit_u16(s, fd->scope_level);
        fd->scope_level = 0;
        fd->scope_first = fd->scopes[0].first;
    }

    if (next_token(s))
        goto fail_fd;

    if (func_kind == JS_FUNC_GENERATOR || func_kind == JS_FUNC_ASYNC_GENERATOR)
        emit_op(s, OP_initial_yield);

    fd->in_function_body = TRUE;
    push_scope(s);
    fd->body_scope = fd->scope_level;

    if (s->token.val == TOK_ARROW && func_type == JS_PARSE_FUNC_ARROW) {
        if (next_token(s))
            goto fail_fd;
    }
    if (func_type != JS_PARSE_FUNC_CLASS_STATIC_INIT) {
        if (js_parse_expect(s, '{'))
            goto fail_fd;
    }
    if (js_parse_directives(s))
        goto fail_fd;
    if (js_parse_function_check_names(s, fd, fd->func_name))
        goto fail_fd;
    while (s->token.val != '}') {
        if (js_parse_source_element(s))
            goto fail_fd;
    }
    if (!fd->strip_source) {
        uint32_t slen = info->src_end - info->src_start;
        fd->source_len = (int)slen;
        fd->source = js_strndup(realm, src->buf + info->src_start, slen);
        if (!fd->source)
            goto fail_fd;
    }
    if (js_is_live_code(s))
        emit_return(s, FALSE);

    free_token(s, &s->token);
    JSValue fun_val = js_create_function(realm, fd);
    js_free(realm, s->get_line_col_cache.line_starts);
    s->get_line_col_cache.line_starts = NULL;
    qjs_lazy_source_release(realm->rt, s->lazy_source);
    qjs_lazy_pool_free(realm, &s->lazy_pool);
    JS_FreeCString(realm, fname);
    if (JS_IsException(fun_val))
        return NULL;

    JSFunctionBytecode *b_real = JS_VALUE_GET_PTR(fun_val);
    info->compiled = b_real; /* info takes ownership of fun_val's ref */
    return b_real;

fail_fd:
    free_token(s, &s->token);
    js_free_function_def(realm, fd);
    js_free(realm, s->get_line_col_cache.line_starts);
    s->get_line_col_cache.line_starts = NULL;
    qjs_lazy_source_release(realm->rt, s->lazy_source);
    qjs_lazy_pool_free(realm, &s->lazy_pool);
    JS_FreeCString(realm, fname);
    return NULL;
}

/* Materialize lazy function object `p` in place: compile once into b_real,
 * extend p->u.func.var_refs for any newly discovered JS_CLOSURE_GLOBAL slots,
 * and atomically swap p->u.func.function_bytecode = b_real. */
static no_inline JSFunctionBytecode *qjs_materialize_func_obj(JSContext *ctx, JSObject *p)
{
    JSFunctionBytecode *b_lazy = p->u.func.function_bytecode;
    if (!b_lazy || !b_lazy->is_lazy)
        return b_lazy;
    JSFunctionBytecode *b_real = qjs_materialize_bytecode(ctx, b_lazy);
    if (!b_real)
        return NULL;

    int old_cnt = b_lazy->closure_var_count;
    int new_cnt = b_real->closure_var_count;
    if (new_cnt > old_cnt) {
        JSContext *realm = b_real->realm ? b_real->realm : ctx;
        JSVarRef **new_refs = js_mallocz(ctx, sizeof(JSVarRef *) * (size_t)new_cnt);
        if (!new_refs)
            return NULL;
        for (int i = 0; i < old_cnt; ++i)
            new_refs[i] = p->u.func.var_refs[i];
        for (int i = old_cnt; i < new_cnt; ++i) {
            JSClosureVar *cv = &b_real->closure_var[i];
            JSVarRef *vr = js_closure_global_var(realm, cv);
            if (!vr) {
                for (int j = old_cnt; j < i; ++j)
                    free_var_ref(ctx->rt, new_refs[j]);
                js_free(ctx, new_refs);
                return NULL;
            }
            new_refs[i] = vr;
        }
        js_free(ctx, p->u.func.var_refs);
        p->u.func.var_refs = new_refs;
    }
    JS_DupValue(ctx, JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b_real));
    p->u.func.function_bytecode = b_real;
    JS_FreeValue(ctx, JS_MKPTR(JS_TAG_FUNCTION_BYTECODE, b_lazy));
    return b_real;
}

/* ============================================================================
 * 8. Zero-Allocation Fast js_parse_skip_parens_token with Nested Bracket Cache
 * ============================================================================ */

static int qjs_ppt_to_qjs_tok(const PPToken *t)
{
    switch (t->kind) {
    case PPT_EOF: return TOK_EOF;
    case PPT_NUMBER: return TOK_NUMBER;
    case PPT_STRING: return TOK_STRING;
    case PPT_TEMPLATE: return TOK_TEMPLATE;
    case PPT_REGEXP: return TOK_REGEXP;
    case PPT_IDENT:
        if (pp_tok_is_str(t, "of", 2)) return TOK_OF;
        return TOK_IDENT;
    case PPT_PRIVATE_NAME: return TOK_PRIVATE_NAME;
    case PPT_ARROW: return TOK_ARROW;
    case PPT_ELLIPSIS: return TOK_ELLIPSIS;
    case PPT_IN: return TOK_IN;
    case PPT_INC: return TOK_INC;
    case PPT_DEC: return TOK_DEC;
    case PPT_DIV_ASSIGN: return TOK_DIV_ASSIGN;
    case PPT_NULL: return TOK_NULL;
    case PPT_FALSE: return TOK_FALSE;
    case PPT_TRUE: return TOK_TRUE;
    case PPT_THIS: return TOK_THIS;
    case PPT_YIELD: return TOK_YIELD;
    case PPT_AWAIT: return TOK_AWAIT;
    default:
        if (t->kind < 128) return (int)t->kind;
        /* Other keywords / multi-char operators: return a distinct non-matching token */
        return TOK_VOID;
    }
}

static int qjs_skip_is_regexp_allowed(uint16_t last_kind, const PPToken *last_tok)
{
    switch (last_kind) {
    case PPT_NUMBER:
    case PPT_STRING:
    case PPT_REGEXP:
    case PPT_TEMPLATE:
    case PPT_DEC:
    case PPT_INC:
    case PPT_NULL:
    case PPT_FALSE:
    case PPT_TRUE:
    case PPT_THIS:
    case ')':
    case ']':
    case '}':
        return 0;
    case PPT_IDENT:
        if (pp_tok_is_str(last_tok, "of", 2))
            return 1;
        return 0;
    case PPT_YIELD:
        return 1;
    default:
        return 1;
    }
}

/* Lightweight regexp skip (no lre_compile) strictly for bracket matching */
static int qjs_skip_regexp_fast(PPState *ps)
{
    const uint8_t *p = ps->tok.ptr + 1;
    const uint8_t *end = ps->buf_end;
    int in_class = 0;
    while (p < end) {
        uint8_t c = *p++;
        if (c == '\n' || c == '\r') return -1;
        if (c == '/' && !in_class) {
            while (p < end && ((pp_cc_tab[*p] & PP_CC_IDENT_PART) || *p >= 0x80)) {
                if (*p >= 0x80) {
                    const uint8_t *pn;
                    uint32_t cp = unicode_from_utf8(p, (int)(end - p), &pn);
                    if (cp > 0x10FFFF || !lre_js_is_ident_next(cp)) break;
                    p = pn;
                } else {
                    p++;
                }
            }
            ps->p = p;
            ps->tok.kind = PPT_REGEXP;
            return 0;
        }
        if (c == '[') in_class = 1;
        else if (c == ']') in_class = 0;
        else if (c == '\\') {
            if (p >= end || *p == '\n' || *p == '\r') return -1;
            p++;
        }
    }
    return -1;
}

/* Returns QuickJS token after matching bracket, or -2 to fall back to upstream js_parse_skip_parens_token. */
static int qjs_fast_skip_parens_token(JSParseState *s, int *pbits, BOOL no_line_terminator)
{
    const uint8_t *open_ptr = s->token.ptr;
    if (open_ptr < s->buf_start || open_ptr >= s->buf_end)
        return -2;
    int open_ch = s->token.val;
    if (open_ch != '(' && open_ch != '[' && open_ch != '{')
        return -2;

    /* 1. Check nested-bracket memo cache (eliminates repeated scans on large nested arrays/objects) */
    for (int i = 0; i < 32; ++i) {
        if (s->skip_cache[i].open_ptr == open_ptr) {
            if (pbits) *pbits = s->skip_cache[i].bits;
            if (no_line_terminator && s->skip_cache[i].has_lf)
                return '\n';
            return s->skip_cache[i].next_tok;
        }
    }

    /* 2. Fast early-bailout for `(...) =>` arrow check when pbits == NULL && no_line_terminator */
    if (open_ch == '(' && pbits == NULL && no_line_terminator) {
        PPState ps;
        memset(&ps, 0, sizeof(ps));
        ps.ctx = s->ctx;
        ps.buf_start = s->buf_start;
        ps.buf_end = s->buf_end;
        ps.p = open_ptr + 1;
        ps.allow_html_comments = s->allow_html_comments ? 1 : 0;
        ps.tok.kind = '(';
        ps.tok.ptr = open_ptr;
        ps.tok.len = 1;
        int is_arr = pp_is_arrow_parens(&ps);
        return is_arr ? TOK_ARROW : TOK_VOID;
    }

    /* 3. Zero-allocation balanced bracket scan using pp_next_token (no atoms/strings/floats/lre_compile!) */
    PPState ps;
    memset(&ps, 0, sizeof(ps));
    ps.ctx = s->ctx;
    ps.buf_start = s->buf_start;
    ps.buf_end = s->buf_end;
    ps.p = open_ptr;
    ps.allow_html_comments = s->allow_html_comments ? 1 : 0;

    char state[256];
    const uint8_t *open_ptrs[256];
    int sub_bits[256];
    size_t level = 0;
    state[level++] = 0;
    int bits = 0;
    int tok = TOK_EOF;
    uint16_t last_kind = 0;
    PPToken last_tok = {0};

    if (pp_next_token(&ps) < 0)
        return -2;

    for (;;) {
        uint16_t k = ps.tok.kind;
        switch (k) {
        case '(':
        case '[':
        case '{':
            if (level >= sizeof(state))
                return -2;
            state[level] = (char)k;
            open_ptrs[level] = ps.tok.ptr;
            sub_bits[level] = 0;
            level++;
            break;
        case ')':
            if (state[--level] != '(')
                goto done;
            break;
        case ']':
            if (state[--level] != '[')
                goto done;
            break;
        case '}':
            {
                char c = state[--level];
                if (c == '`') {
                    if (pp_scan_template_part(&ps, 1) < 0)
                        return -2;
                    if (ps.tok.kind == PPT_TEMPLATE_HEAD) {
                        if (level >= sizeof(state)) return -2;
                        state[level] = '`';
                        open_ptrs[level] = NULL;
                        sub_bits[level] = 0;
                        level++;
                    }
                    k = ps.tok.kind;
                } else if (c != '{') {
                    goto done;
                }
            }
            break;
        case '`':
            if (pp_scan_template_part(&ps, 1) < 0)
                return -2;
            if (ps.tok.kind == PPT_TEMPLATE_HEAD) {
                if (level >= sizeof(state)) return -2;
                state[level] = '`';
                open_ptrs[level] = NULL;
                sub_bits[level] = 0;
                level++;
            }
            k = ps.tok.kind;
            break;
        case PPT_EOF:
            goto done;
        case ';':
            if (level == 2) bits |= SKIP_HAS_SEMI;
            if (level == 3) sub_bits[2] |= SKIP_HAS_SEMI;
            break;
        case PPT_ELLIPSIS:
            if (level == 2) bits |= SKIP_HAS_ELLIPSIS;
            if (level == 3) sub_bits[2] |= SKIP_HAS_ELLIPSIS;
            break;
        case '=':
            bits |= SKIP_HAS_ASSIGNMENT;
            if (level >= 3) sub_bits[2] |= SKIP_HAS_ASSIGNMENT;
            break;
        case '/':
        case PPT_DIV_ASSIGN:
            if (qjs_skip_is_regexp_allowed(last_kind, &last_tok)) {
                if (qjs_skip_regexp_fast(&ps) < 0)
                    return -2;
                k = PPT_REGEXP;
            }
            break;
        default:
            break;
        }

        /* Remember if we just closed a large level-2 child bracket (so we can memoize it!) */
        const uint8_t *closed_child_open = NULL;
        int closed_child_bits = 0;
        if (level == 2 && (k == ')' || k == ']' || k == '}') && open_ptrs[2] != NULL &&
            (ps.p - open_ptrs[2]) >= 256) {
            closed_child_open = open_ptrs[2];
            closed_child_bits = sub_bits[2];
        }

        last_kind = k;
        last_tok = ps.tok;
        if (pp_next_token(&ps) < 0)
            return -2;

        if (closed_child_open) {
            int slot = s->skip_cache_idx++ & 31;
            s->skip_cache[slot].open_ptr = closed_child_open;
            s->skip_cache[slot].next_tok = qjs_ppt_to_qjs_tok(&ps.tok);
            s->skip_cache[slot].bits = closed_child_bits;
            s->skip_cache[slot].has_lf = ps.tok.has_lf_before;
        }

        if (level <= 1) {
            tok = qjs_ppt_to_qjs_tok(&ps.tok);
            if (no_line_terminator && ps.tok.has_lf_before)
                tok = '\n';
            break;
        }
    }
done:
    if (pbits)
        *pbits = bits;
    return tok;
}

#endif /* CONFIG_LAZY_COMPILE */
