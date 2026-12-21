/*
 * ouil.c -- OpenUI Lang parser, evaluator, state store and actions.
 * See ouil.h and docs/DESIGN.md. Licence: GPL-3.0-or-later (this
 * program is a GNU DOOM source port extension; see LICENSE).
 */
#include "ouil.h"
#include "ouil_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* small helpers                                                       */

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char *xstrndup(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (p) { memcpy(p, s, n); p[n] = 0; }
    return p;
}

/* Growable arena: every allocation is chained and freed at reset.
 * Used for the parse tree (reset on reparse) and for one evaluation
 * pass (reset at the start of each render). */
/* arena_t is declared in ouil_internal.h */

static void *arena_alloc(arena_t *a, size_t n) {
    size_t want = (n + 15) & ~(size_t)15;
    void *p;
    if (a->used + want > a->cap) {
        size_t chunk = a->cap ? a->cap * 2 : 65536;
        blk_t *b;
        while (chunk < want + sizeof(blk_t)) chunk *= 2;
        b = (blk_t *)malloc(sizeof(blk_t) + chunk);
        if (!b) return NULL;
        b->next = a->head;
        a->head = b;
        a->used = sizeof(blk_t);
        a->cap = chunk;
    }
    p = (char *)a->head + a->used;
    a->used += want;
    memset(p, 0, n);
    return p;
}

static void arena_reset(arena_t *a) {
    blk_t *b = a->head;
    while (b) { blk_t *n = b->next; free(b); b = n; }
    a->head = NULL; a->used = 0; a->cap = 0;
}

static char *arena_strndup(arena_t *a, const char *s, size_t n) {
    char *p = (char *)arena_alloc(a, n + 1);
    if (p) { memcpy(p, s, n); p[n] = 0; }
    return p;
}

static char *arena_strdup(arena_t *a, const char *s) {
    return arena_strndup(a, s, strlen(s));
}

/* ------------------------------------------------------------------ */
/* expressions (AST, parse-arena owned)                                */

typedef enum {
    E_LIT, E_REF, E_CALL, E_ARRAY, E_OBJECT, E_UNARY, E_BINARY,
    E_TERNARY, E_MEMBER, E_INDEX, E_ASSIGN
} expr_kind_t;

struct expr {
    expr_kind_t kind;
    /* literal */
    int lit_kind; /* 0 null 1 bool 2 num 3 str */
    int lit_bool;
    double lit_num;
    char *lit_str;
    /* reference / call head */
    const char *name; /* ref name, call name, member field, assign target */
    int is_at;        /* call head written with @ */
    /* children */
    expr_t *a, *b, *c;
    expr_t **args;
    char **keys;      /* object keys */
    int nargs;
};

typedef struct {
    char *name;       /* statement name ("$x" for state) */
    expr_t *expr;
    int kind;         /* 0 value, 1 state, 2 query, 3 mutation */
    int completed;    /* terminated by a real newline (or stream end) */
} stmt_t;

/* ------------------------------------------------------------------ */
/* values                                                              */

/* value_t / action_call_t are declared in ouil_internal.h */

/* ------------------------------------------------------------------ */
/* the client object                                                   */

typedef struct {
    char *name;          /* "$x" */
    value_t val;         /* persistent (malloc-owned tree) */
    value_t deflt;       /* last evaluated declared default */
    int has_value;
    int user_touched;
    int host_touched;    /* host setter wrote a live value */
    int def_completed;   /* default came from a completed statement */
    int def_seen;
} state_entry_t;

typedef struct {
    char *name;
    int status;          /* mutation runtime: 0 idle, 1 success, 2 error */
} mutation_rt_t;

struct ouil {
    char *input;         /* retained raw text (<= OUIL_MAX_INPUT) */
    size_t input_len;
    int oversized;
    int ended;
    int hud_mode;
    char mode[32];

    arena_t parse_arena; /* AST + statement list */
    arena_t eval_arena;  /* one evaluation/render pass */
    stmt_t *stmts;
    int nstmts;

    state_entry_t *store; int nstore, store_cap;

    mutation_rt_t *muts; int nmuts, muts_cap;

    struct ouil_custom_fn {
        char name[64];
        int nparams;
        int param_types[8];
        int required_count;
        ouil_custom_fn_t cb;
        void *ud;
    } custom_fns[16];
    int ncustom_fns;

    char *events[64]; int nevents;
    char *errors[64]; int nerrors;

    int focus;
    int scroll;
    int frame;

    /* interactive registry, rebuilt by the renderer */
    struct ouil_interactive {
        int x0, y0, x1, y1;
        char *label;
        value_t action;      /* V_ACTION or V_NULL */
        int kind;            /* 0 button 1 select 2 input */
        char *bind;          /* "$name" for select/input */
        char **sel_vals;     /* select options (eval arena) */
        char **sel_labels;
        int nsel;
    } *inter;
    int ninter, inter_cap;

    int eval_depth_guard;
    void *root_cache;    /* ouil_value_t* for the current render */
    int root_is_comp;
};

static void diag(ouil_t *o, const char *code, const char *stmt,
                 const char *msg) {
    char buf[256];
    int i;
    if (!o) return;
    snprintf(buf, sizeof(buf), "%s: %s: %s", code, stmt ? stmt : "?",
             msg ? msg : "");
    for (i = 0; i < o->nerrors; i++)
        if (strcmp(o->errors[i], buf) == 0) return;
    if (o->nerrors >= 64) return;
    o->errors[o->nerrors++] = xstrdup(buf);
}

static void clear_diags(ouil_t *o) {
    int i;
    for (i = 0; i < o->nerrors; i++) free(o->errors[i]);
    o->nerrors = 0;
}

static void push_event(ouil_t *o, const char *line) {
    if (o->nevents >= 64) {
        free(o->events[0]);
        memmove(o->events, o->events + 1, 63 * sizeof(char *));
        o->nevents = 63;
    }
    o->events[o->nevents++] = xstrdup(line);
}

/* ------------------------------------------------------------------ */
/* persistent value ownership (state store / defaults)                 */

static void value_free_tree(value_t *v) {
    int i;
    if (!v) return;
    free(v->str);
    free(v->items && v->kind == V_ARR ? NULL : NULL);
    if (v->kind == V_ARR) {
        for (i = 0; i < v->len; i++) value_free_tree(&v->items[i]);
        free(v->items);
    } else if (v->kind == V_OBJ || v->kind == V_COMP) {
        for (i = 0; i < v->olen; i++) {
            free(v->keys[i]);
            value_free_tree(&v->vals[i]);
        }
        free(v->keys); free(v->vals);
    }
    free(v->comp);
    /* actions: AST/env are arena owned elsewhere; just the array */
    free(v->actions);
    memset(v, 0, sizeof(*v));
    v->kind = V_NULL;
}

static value_t value_copy_persistent(const value_t *src) {
    value_t v;
    int i;
    memset(&v, 0, sizeof(v));
    v.kind = src->kind == V_UNRESOLVED ? V_NULL : src->kind;
    v.boolean = src->boolean;
    v.num = src->num;
    if (src->str) v.str = xstrdup(src->str);
    if (src->kind == V_ARR && src->len > 0) {
        v.items = (value_t *)calloc((size_t)src->len, sizeof(value_t));
        v.len = v.cap = src->len;
        for (i = 0; i < src->len; i++)
            v.items[i] = value_copy_persistent(&src->items[i]);
    } else if ((src->kind == V_OBJ || src->kind == V_COMP) && src->olen > 0) {
        v.keys = (char **)calloc((size_t)src->olen, sizeof(char *));
        v.vals = (value_t *)calloc((size_t)src->olen, sizeof(value_t));
        v.olen = v.ocap = src->olen;
        for (i = 0; i < src->olen; i++) {
            v.keys[i] = xstrdup(src->keys[i]);
            v.vals[i] = value_copy_persistent(&src->vals[i]);
        }
    }
    if (src->comp) v.comp = xstrdup(src->comp);
    if (src->kind == V_ACTION && src->alen > 0) {
        v.actions = (action_call_t *)calloc((size_t)src->alen,
                                            sizeof(action_call_t));
        v.alen = v.acap = src->alen;
        memcpy(v.actions, src->actions, (size_t)src->alen *
               sizeof(action_call_t));
    }
    return v;
}

static state_entry_t *store_find(ouil_t *o, const char *name, int create) {
    int i;
    for (i = 0; i < o->nstore; i++)
        if (strcmp(o->store[i].name, name) == 0) return &o->store[i];
    if (!create) return NULL;
    if (o->nstore >= o->store_cap) {
        o->store_cap = o->store_cap ? o->store_cap * 2 : 16;
        o->store = (state_entry_t *)realloc(o->store,
                     (size_t)o->store_cap * sizeof(state_entry_t));
        if (!o->store) return NULL;
    }
    memset(&o->store[o->nstore], 0, sizeof(state_entry_t));
    o->store[o->nstore].name = xstrdup(name);
    o->store[o->nstore].val.kind = V_NULL;
    o->store[o->nstore].deflt.kind = V_NULL;
    return &o->store[o->nstore++];
}

static void store_set(ouil_t *o, const char *name, const value_t *v,
                      int user, int is_default) {
    state_entry_t *e = store_find(o, name, 1);
    if (!e) return;
    if (is_default) {
        value_free_tree(&e->deflt);
        e->deflt = value_copy_persistent(v);
    } else {
        value_free_tree(&e->val);
        e->val = value_copy_persistent(v);
        e->has_value = 1;
        if (user) e->user_touched = 1;
    }
}

/* ------------------------------------------------------------------ */
/* evaluation-arena values                                             */

static value_t *ev_new(ouil_t *o, vkind_t k) {
    value_t *v = (value_t *)arena_alloc(&o->eval_arena, sizeof(value_t));
    if (v) v->kind = k;
    return v;
}

static value_t ev_simple(ouil_t *o, vkind_t k) {
    value_t *p = ev_new(o, k);
    value_t v;
    memset(&v, 0, sizeof(v));
    v.kind = k;
    if (p) *p = v;
    return v;
}

static void ev_arr_push(ouil_t *o, value_t *arr, value_t item) {
    (void)o;
    if (arr->len >= arr->cap) {
        int ncap = arr->cap ? arr->cap * 2 : 4;
        value_t *ni = (value_t *)arena_alloc(&o->eval_arena,
                                             (size_t)ncap * sizeof(value_t));
        if (!ni) return;
        if (arr->items && arr->len)
            memcpy(ni, arr->items, (size_t)arr->len * sizeof(value_t));
        arr->items = ni;
        arr->cap = ncap;
    }
    arr->items[arr->len++] = item;
}

static void ev_obj_set(ouil_t *o, value_t *obj, const char *key, value_t v) {
    int i;
    for (i = 0; i < obj->olen; i++)
        if (strcmp(obj->keys[i], key) == 0) { obj->vals[i] = v; return; }
    if (obj->olen >= obj->ocap) {
        int ncap = obj->ocap ? obj->ocap * 2 : 4;
        char **nk = (char **)arena_alloc(&o->eval_arena,
                                         (size_t)ncap * sizeof(char *));
        value_t *nv = (value_t *)arena_alloc(&o->eval_arena,
                                             (size_t)ncap * sizeof(value_t));
        if (!nk || !nv) return;
        if (obj->keys && obj->olen) {
            memcpy(nk, obj->keys, (size_t)obj->olen * sizeof(char *));
            memcpy(nv, obj->vals, (size_t)obj->olen * sizeof(value_t));
        }
        obj->keys = nk; obj->vals = nv; obj->ocap = ncap;
    }
    obj->keys[obj->olen] = arena_strdup(&o->eval_arena, key);
    obj->vals[obj->olen] = v;
    obj->olen++;
}

static value_t value_copy_eval(ouil_t *o, const value_t *src) {
    value_t v = ev_simple(o, src->kind);
    int i;
    v.boolean = src->boolean;
    v.num = src->num;
    if (src->str) v.str = arena_strdup(&o->eval_arena, src->str);
    if (src->kind == V_ARR)
        for (i = 0; i < src->len; i++) ev_arr_push(o, &v, value_copy_eval(o, &src->items[i]));
    if (src->kind == V_OBJ || src->kind == V_COMP)
        for (i = 0; i < src->olen; i++)
            ev_obj_set(o, &v, src->keys[i], value_copy_eval(o, &src->vals[i]));
    if (src->comp) v.comp = arena_strdup(&o->eval_arena, src->comp);
    if (src->kind == V_ACTION && src->alen > 0) {
        v.actions = (action_call_t *)arena_alloc(&o->eval_arena,
            (size_t)src->alen * sizeof(action_call_t));
        if (v.actions) {
            memcpy(v.actions, src->actions,
                   (size_t)src->alen * sizeof(action_call_t));
            v.alen = v.acap = src->alen;
        }
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* coercions (spec section 3.1/3.2)                                    */

static double to_number(const value_t *v) {
    if (!v) return 0;
    switch (v->kind) {
        case V_NUM: return v->num;
        case V_BOOL: return v->boolean ? 1 : 0;
        case V_STR: {
            char *end = NULL;
            double d;
            if (!v->str || !*v->str) return 0;
            d = strtod(v->str, &end);
            return end == v->str ? 0 : d;
        }
        default: return 0;
    }
}

static int truthy(const value_t *v) {
    if (!v) return 0;
    switch (v->kind) {
        case V_NULL: case V_UNRESOLVED: return 0;
        case V_BOOL: return v->boolean;
        case V_NUM: return v->num != 0;
        case V_STR: return v->str && *v->str;
        default: return 1;
    }
}

static void num_to_string(double d, char *buf, size_t cap) {
    if (d == (double)(long long)d && fabs(d) < 1e15)
        snprintf(buf, cap, "%lld", (long long)d);
    else
        snprintf(buf, cap, "%.15g", d);
}

/* ECMA-ish value-to-string used by + and rendering. */
static char *to_string(ouil_t *o, const value_t *v) {
    char tmp[64];
    arena_t *ar = &o->eval_arena;
    if (!v || v->kind == V_NULL || v->kind == V_UNRESOLVED)
        return arena_strdup(ar, "");
    switch (v->kind) {
        case V_BOOL: return arena_strdup(ar, v->boolean ? "true" : "false");
        case V_NUM:
            num_to_string(v->num, tmp, sizeof(tmp));
            return arena_strdup(ar, tmp);
        case V_STR: return v->str ? arena_strdup(ar, v->str) : arena_strdup(ar, "");
        case V_ARR: {
            /* JS Array#toString: join with commas, nulls empty */
            size_t total = 1;
            int i;
            char *out, *p;
            for (i = 0; i < v->len; i++) {
                char *s = to_string(o, &v->items[i]);
                total += strlen(s) + 1;
            }
            out = (char *)arena_alloc(ar, total + 1);
            if (!out) return arena_strdup(ar, "");
            p = out;
            for (i = 0; i < v->len; i++) {
                char *s = to_string(o, &v->items[i]);
                size_t n = strlen(s);
                if (i) *p++ = ',';
                memcpy(p, s, n); p += n;
            }
            *p = 0;
            return out;
        }
        default: return arena_strdup(ar, "");
    }
}

static int loose_equal(const value_t *a, const value_t *b) {
    if (a->kind == V_UNRESOLVED) a = &(value_t){0};
    if (b->kind == V_UNRESOLVED) b = &(value_t){0};
    if (a->kind == b->kind) {
        switch (a->kind) {
            case V_NULL: return 1;
            case V_BOOL: return a->boolean == b->boolean;
            case V_NUM: return a->num == b->num;
            case V_STR: return strcmp(a->str ? a->str : "",
                                      b->str ? b->str : "") == 0;
            default: return a == b; /* arrays/objects: identity-ish */
        }
    }
    if (a->kind == V_NULL || b->kind == V_NULL) return 0;
    if ((a->kind == V_NUM && b->kind == V_STR) ||
        (a->kind == V_STR && b->kind == V_NUM) ||
        a->kind == V_BOOL || b->kind == V_BOOL)
        return to_number(a) == to_number(b);
    return 0;
}

static const value_t *obj_get(const value_t *v, const char *key) {
    int i;
    if (!v || (v->kind != V_OBJ && v->kind != V_COMP)) return NULL;
    for (i = 0; i < v->olen; i++)
        if (strcmp(v->keys[i], key) == 0) return &v->vals[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* prepare: marker lines, fence extraction, comment stripping          */
/* (spec section 1.2; a documented subset -- see docs/DESIGN.md)       */

static int line_is_marker(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    return n - i >= 10 && memcmp(s + i, "]]>openui:", 10) == 0;
}

/* Does this line start a statement? ident/$ident followed by '='. */
static int line_starts_statement(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i < n && s[i] == '$') i++;
    if (i >= n || !(isalpha((unsigned char)s[i]) || s[i] == '_')) return 0;
    while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    return i < n && s[i] == '=' && !(i + 1 < n && s[i + 1] == '=');
}

typedef struct { char *buf; size_t len, cap; } sbuf_t;
static void sb_putn(sbuf_t *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 1024;
        while (nc < b->len + n + 1) nc *= 2;
        b->buf = (char *)realloc(b->buf, nc);
        b->cap = nc;
    }
    if (b->buf) { memcpy(b->buf + b->len, s, n); b->len += n; b->buf[b->len] = 0; }
}
static void sb_puts(sbuf_t *b, const char *s) { sb_putn(b, s, strlen(s)); }
static void sb_putc(sbuf_t *b, char c) { sb_putn(b, &c, 1); }

/* Extract the program from raw text. Returns malloc'd text. */
static char *prepare_text(const char *raw, size_t len) {
    sbuf_t blocks = {0}, outside = {0}, first_block = {0};
    int in_block = 0, block_is_js = 0, block_has_code = 0;
    int block_starts_stmt = 0, any_block_stmt = 0;
    int in_dq = 0;
    size_t i = 0;

    while (i < len) {
        size_t ls = i;
        size_t le = i;
        const char *line;
        size_t ln;
        int is_fence = 0;
        char tag[32];
        size_t p;

        while (le < len && raw[le] != '\n') le++;
        ln = le - ls;
        line = raw + ls;

        if (line_is_marker(line, ln)) { i = le + 1; continue; }

        /* fence line? (three backticks, <=3 leading spaces), and not
         * while inside a double-quoted string carried over. */
        p = 0;
        while (p < ln && line[p] == ' ') p++;
        if (!in_dq && p <= 3 && ln - p >= 3 && memcmp(line + p, "```", 3) == 0) {
            /* inline code: closing ``` again on the same line */
            size_t q = p + 3;
            int inline_code = 0;
            while (q + 2 < ln) {
                if (memcmp(line + q, "```", 3) == 0) { inline_code = 1; break; }
                q++;
            }
            if (!inline_code) {
                is_fence = 1;
                memset(tag, 0, sizeof(tag));
                {
                    size_t ti = 0, tstart = p + 3;
                    while (tstart < ln && (line[tstart] == ' ' ||
                                           line[tstart] == '\t')) tstart++;
                    while (tstart < ln &&
                           (isalnum((unsigned char)line[tstart]) ||
                            line[tstart] == '-' || line[tstart] == '_') &&
                           ti < sizeof(tag) - 1)
                        tag[ti++] = line[tstart++];
                    /* code may follow the tag on the opening line */
                    if (!in_block && tstart < ln) {
                        /* handled below as first code chunk */
                    }
                    if (!in_block) {
                        in_block = 1;
                        block_is_js = strcmp(tag, "openui-js") == 0;
                        block_has_code = 0;
                        block_starts_stmt = 0;
                        if (tstart < ln) {
                            /* remainder of opening line is code */
                            if (!block_is_js) {
                                sb_putn(&blocks, line + tstart, ln - tstart);
                                if (le < len) sb_putc(&blocks, '\n');
                                if (line_starts_statement(line + tstart,
                                                          ln - tstart))
                                    block_starts_stmt = 1;
                            }
                            block_has_code = 1;
                        }
                    } else {
                        in_block = 0;
                        if (block_starts_stmt) any_block_stmt = 1;
                    }
                }
            }
        }
        if (is_fence) { i = le + 1; continue; }

        /* track double-quoted string carry-over for fence shielding */
        {
            size_t k;
            for (k = 0; k < ln; k++) {
                if (in_dq) {
                    if (line[k] == '\\') k++;
                    else if (line[k] == '"') in_dq = 0;
                } else if (line[k] == '"') in_dq = 1;
            }
            if (ln == 0) in_dq = 0; /* blank line does not reset multiline
                                       strings in general; kept simple */
        }

        if (in_block) {
            if (!block_is_js) {
                if (!block_has_code) {
                    /* comment lines before first code do not count */
                    size_t q = 0;
                    while (q < ln && (line[q] == ' ' || line[q] == '\t')) q++;
                    if (q < ln && !(line[q] == '/' && q + 1 < ln &&
                                    line[q + 1] == '/') && line[q] != '#') {
                        if (line_starts_statement(line, ln))
                            block_starts_stmt = 1;
                        block_has_code = 1;
                    }
                }
                sb_putn(&blocks, line, ln);
                if (le < len) sb_putc(&blocks, '\n');
                if (first_block.len == 0 || !block_starts_stmt) {
                    /* keep very first block for fallback */
                }
            }
        } else {
            sb_putn(&outside, line, ln);
            if (le < len) sb_putc(&outside, '\n');
        }
        i = le + 1;
    }
    if (in_block && block_starts_stmt) any_block_stmt = 1;

    {
        char *result;
        if (any_block_stmt) {
            result = blocks.buf ? blocks.buf : xstrdup("");
        } else {
            /* outside text if it holds a statement, else blocks */
            const char *p = outside.buf ? outside.buf : "";
            int out_has = 0;
            const char *q = p;
            while (*q) {
                const char *e = strchr(q, '\n');
                size_t n = e ? (size_t)(e - q) : strlen(q);
                if (line_starts_statement(q, n)) { out_has = 1; break; }
                if (!e) break;
                q = e + 1;
            }
            if (out_has) result = outside.buf ? outside.buf : xstrdup("");
            else result = blocks.buf ? blocks.buf : xstrdup("");
            free(blocks.buf);
            if (result == outside.buf) { /* keep */ }
            else free(outside.buf);
        }
        if (any_block_stmt) free(outside.buf);
        free(first_block.buf);

        /* comment stripping (respecting strings, incl. multiline) */
        {
            sbuf_t clean = {0};
            int sq = 0, dq = 0;
            size_t k;
            for (k = 0; result && result[k]; k++) {
                char c = result[k];
                if (dq) {
                    sb_putc(&clean, c);
                    if (c == '\\' && result[k + 1]) sb_putc(&clean, result[++k]);
                    else if (c == '"') dq = 0;
                } else if (sq) {
                    sb_putc(&clean, c);
                    if (c == '\\' && result[k + 1]) sb_putc(&clean, result[++k]);
                    else if (c == '\'') sq = 0;
                } else if (c == '"') { dq = 1; sb_putc(&clean, c); }
                else if (c == '\'') { sq = 1; sb_putc(&clean, c); }
                else if (c == '/' && result[k + 1] == '/') {
                    while (result[k] && result[k] != '\n') k++;
                    if (result[k] == '\n') sb_putc(&clean, '\n');
                } else if (c == '#') {
                    while (result[k] && result[k] != '\n') k++;
                    if (result[k] == '\n') sb_putc(&clean, '\n');
                } else sb_putc(&clean, c);
            }
            free(result);
            return clean.buf ? clean.buf : xstrdup("");
        }
    }
}

/* Implicit closing of the pending tail (spec section 4 rule 2):
 * close an unterminated string, then unclosed brackets in reverse.
 * A mismatched closer is skipped. Returns malloc'd text and sets
 * *modified when anything was appended. */
static char *implicit_close(const char *text, int *modified) {
    size_t n = strlen(text), i;
    char stack[512];
    int sp = 0, dq = 0, sq = 0, esc = 0;
    sbuf_t b = {0};
    *modified = 0;
    sb_puts(&b, text);
    for (i = 0; i < n; i++) {
        char c = text[i];
        if (esc) { esc = 0; continue; }
        if (dq) {
            if (c == '\\') esc = 1;
            else if (c == '"') dq = 0;
            continue;
        }
        if (sq) {
            if (c == '\\') esc = 1;
            else if (c == '\'') sq = 0;
            continue;
        }
        if (c == '"') dq = 1;
        else if (c == '\'') sq = 1;
        else if (c == '(' || c == '[' || c == '{') {
            if (sp < (int)sizeof(stack)) stack[sp++] = c;
        } else if (c == ')' || c == ']' || c == '}') {
            char want = (c == ')') ? '(' : (c == ']') ? '[' : '{';
            if (sp > 0 && stack[sp - 1] == want) sp--;
            /* mismatched closer: skipped, stack untouched */
        }
    }
    if (dq || sq) {
        if (esc) sb_putc(&b, '\\');
        sb_putc(&b, dq ? '"' : '\'');
        *modified = 1;
    }
    while (sp > 0) {
        char o = stack[--sp];
        sb_putc(&b, o == '(' ? ')' : o == '[' ? ']' : '}');
        *modified = 1;
    }
    return b.buf ? b.buf : xstrdup(text);
}

/* ------------------------------------------------------------------ */
/* lexer (spec section 1.3; lexing never fails)                        */

typedef enum { T_EOF, T_NL, T_IDENT, T_STRING, T_NUMBER, T_OP } tok_kind_t;
typedef struct {
    tok_kind_t kind;
    char *text;      /* ident (with $/@ prefix kept), string value, op, raw number */
    double num;
    int bad_number;  /* dangling exponent */
    int pos, end;    /* byte offsets in the lexed text (for merge) */
} token_t;

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void utf8_encode(sbuf_t *b, unsigned cp) {
    char tmp[4];
    int n = 0;
    if (cp < 0x80) { sb_putc(b, (char)cp); return; }
    if (cp < 0x800) {
        tmp[n++] = (char)(0xC0 | (cp >> 6));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        tmp[n++] = (char)(0xE0 | (cp >> 12));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        tmp[n++] = (char)(0xF0 | (cp >> 18));
        tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[n++] = (char)(0x80 | (cp & 0x3F));
    }
    sb_putn(b, tmp, (size_t)n);
}

static token_t *lex_all(arena_t *ar, const char *s, int *out_n) {
    token_t *toks = NULL;
    int n = 0, cap = 0, prev_is_value = 0;
    size_t i = 0, len = strlen(s);
    while (i < len) {
        char c = s[i];
        token_t t;
        memset(&t, 0, sizeof(t));
        t.pos = (int)i;
        if (c == ' ' || c == '\t') { i++; continue; }
        if (c == '\r') {
            if (i + 1 < len && s[i + 1] == '\n') { /* consumed with newline */ continue; }
            i++; continue;
        }
        if (c == '\n') {
            t.kind = T_NL; t.text = arena_strdup(ar, "\n");
            i++; prev_is_value = 0;
        } else if (c == '$' && i + 1 < len &&
                   (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            size_t st = i++;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            t.kind = T_IDENT; t.text = arena_strndup(ar, s + st, i - st);
            prev_is_value = 1;
        } else if (c == '@' && i + 1 < len &&
                   (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '_')) {
            size_t st = i++;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            t.kind = T_IDENT; t.text = arena_strndup(ar, s + st, i - st);
            prev_is_value = 1;
        } else if (isalpha((unsigned char)c) || c == '_') {
            size_t st = i;
            while (i < len && (isalnum((unsigned char)s[i]) || s[i] == '_')) i++;
            t.kind = T_IDENT; t.text = arena_strndup(ar, s + st, i - st);
            prev_is_value = 1;
        } else if (isdigit((unsigned char)c) ||
                   (c == '-' && !prev_is_value && i + 1 < len &&
                    isdigit((unsigned char)s[i + 1]))) {
            size_t st = i;
            int bad = 0;
            if (s[i] == '-') i++;
            while (i < len && isdigit((unsigned char)s[i])) i++;
            if (i < len && s[i] == '.' && i + 1 < len &&
                isdigit((unsigned char)s[i + 1])) {
                i++;
                while (i < len && isdigit((unsigned char)s[i])) i++;
            }
            if (i < len && (s[i] == 'e' || s[i] == 'E')) {
                size_t j = i + 1;
                if (j < len && (s[j] == '+' || s[j] == '-')) j++;
                if (j < len && isdigit((unsigned char)s[j])) {
                    i = j;
                    while (i < len && isdigit((unsigned char)s[i])) i++;
                } else bad = 1; /* dangling exponent: not a usable number */
            }
            t.kind = T_NUMBER;
            t.text = arena_strndup(ar, s + st, i - st);
            t.num = bad ? 0 : strtod(t.text, NULL);
            t.bad_number = bad;
            prev_is_value = 1;
        } else if (c == '"' || c == '\'') {
            char quote = c;
            sbuf_t b = {0};
            i++;
            while (i < len && s[i] != quote) {
                if (s[i] == '\\' && i + 1 < len) {
                    char e = s[i + 1];
                    if (quote == '"' && e == 'u' && i + 5 < len &&
                        hexval(s[i + 2]) >= 0 && hexval(s[i + 3]) >= 0 &&
                        hexval(s[i + 4]) >= 0 && hexval(s[i + 5]) >= 0) {
                        unsigned cp = (unsigned)(hexval(s[i + 2]) << 12 |
                            hexval(s[i + 3]) << 8 | hexval(s[i + 4]) << 4 |
                            hexval(s[i + 5]));
                        utf8_encode(&b, cp);
                        i += 6;
                        continue;
                    }
                    switch (e) {
                        case 'n': sb_putc(&b, '\n'); break;
                        case 't': sb_putc(&b, '\t'); break;
                        case 'r': sb_putc(&b, '\r'); break;
                        case '"': sb_putc(&b, '"'); break;
                        case '\'': sb_putc(&b, '\''); break;
                        case '\\': sb_putc(&b, '\\'); break;
                        case '/': sb_putc(&b, '/'); break;
                        default: sb_putc(&b, e); break;
                    }
                    i += 2;
                } else {
                    sb_putc(&b, s[i]);
                    i++;
                }
            }
            if (i < len) i++; /* closing quote */
            t.kind = T_STRING;
            t.text = b.buf ? b.buf : arena_strdup(ar, "");
            if (t.text == b.buf) {
                /* migrate to arena copy */
                char *cp = arena_strdup(ar, b.buf);
                free(b.buf);
                t.text = cp;
            }
            prev_is_value = 1;
        } else if (strchr("()[]{},?:.+-*/%!<>|&=", c)) {
            char opbuf[3];
            int oplen = 1;
            opbuf[0] = c; opbuf[1] = 0; opbuf[2] = 0;
            if (i + 1 < len) {
                char d = s[i + 1];
                if ((c == '=' && d == '=') || (c == '!' && d == '=') ||
                    (c == '>' && d == '=') || (c == '<' && d == '=') ||
                    (c == '&' && d == '&') || (c == '|' && d == '|')) {
                    opbuf[1] = d; opbuf[2] = 0; oplen = 2;
                }
            }
            if (c == '&' && oplen == 1) { opbuf[0] = '&'; opbuf[1] = '&'; opbuf[2] = 0; }
            if (c == '|' && oplen == 1) { opbuf[0] = '|'; opbuf[1] = '|'; opbuf[2] = 0; }
            t.kind = T_OP;
            t.text = arena_strdup(ar, opbuf);
            i += (size_t)oplen;
            prev_is_value = (c == ')' || c == ']');
        } else {
            i++; /* character matching no rule is skipped */
            continue;
        }
        t.end = (int)i;
        if (n >= cap) {
            cap = cap ? cap * 2 : 256;
            toks = (token_t *)realloc(toks, (size_t)cap * sizeof(token_t));
            if (!toks) break;
        }
        toks[n++] = t;
    }
    {
        token_t t;
        memset(&t, 0, sizeof(t));
        t.kind = T_EOF; t.text = arena_strdup(ar, "");
        t.pos = t.end = (int)len;
        if (n >= cap) {
            cap = cap ? cap * 2 : 256;
            toks = (token_t *)realloc(toks, (size_t)cap * sizeof(token_t));
        }
        if (toks) toks[n++] = t;
    }
    *out_n = n;
    return toks;
}

/* ------------------------------------------------------------------ */
/* parser (spec sections 1.4-1.6)                                      */

typedef struct {
    token_t *toks;
    int n, pos;
    arena_t *ar;
    int depth;
    int failed;
    int in_stmt;    /* skipping newlines is safe inside a statement range */
} parser_t;

static token_t *pk(parser_t *p) { return &p->toks[p->pos]; }
static token_t *pk_at(parser_t *p, int off) {
    int i = p->pos + off;
    if (i >= p->n) i = p->n - 1;
    return &p->toks[i];
}
static int is_op(token_t *t, const char *op) {
    return t->kind == T_OP && strcmp(t->text, op) == 0;
}
static void skip_nl(parser_t *p) {
    if (p->depth > 0 || p->in_stmt)
        while (pk(p)->kind == T_NL) p->pos++;
}
static expr_t *new_expr(parser_t *p, expr_kind_t k) {
    expr_t *e = (expr_t *)arena_alloc(p->ar, sizeof(expr_t));
    if (e) e->kind = k;
    return e;
}
static void args_push(parser_t *p, expr_t ***arr, int *n, int *cap, expr_t *e) {
    (void)p;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 4;
        expr_t **na = (expr_t **)arena_alloc(p->ar, (size_t)nc * sizeof(expr_t *));
        if (!na) return;
        if (*arr && *n) memcpy(na, *arr, (size_t)*n * sizeof(expr_t *));
        *arr = na; *cap = nc;
    }
    (*arr)[(*n)++] = e;
}

static expr_t *parse_expr(parser_t *p);

static expr_t *parse_primary(parser_t *p) {
    token_t *t = pk(p);
    expr_t *e;
    if (t->kind == T_STRING) {
        p->pos++;
        e = new_expr(p, E_LIT); e->lit_kind = 3; e->lit_str = t->text;
        return e;
    }
    if (t->kind == T_NUMBER) {
        p->pos++;
        e = new_expr(p, E_LIT); e->lit_kind = 2; e->lit_num = t->num;
        return e;
    }
    if (is_op(t, "(")) {
        p->pos++; p->depth++;
        e = parse_expr(p);
        skip_nl(p);
        if (is_op(pk(p), ")")) p->pos++;
        p->depth--;
        return e ? e : new_expr(p, E_LIT);
    }
    if (is_op(t, "[")) {
        int cap = 0;
        p->pos++; p->depth++;
        e = new_expr(p, E_ARRAY);
        while (pk(p)->kind != T_EOF && !is_op(pk(p), "]")) {
            skip_nl(p);
            if (is_op(pk(p), "]")) break;
            if (is_op(pk(p), ",")) { p->pos++; continue; }
            {
                expr_t *el = parse_expr(p);
                if (el) args_push(p, &e->args, &e->nargs, &cap, el);
            }
            skip_nl(p);
            if (is_op(pk(p), ",")) p->pos++;
        }
        if (is_op(pk(p), "]")) p->pos++;
        p->depth--;
        return e;
    }
    if (is_op(t, "{")) {
        int cap = 0;
        char **keys = NULL;
        p->pos++; p->depth++;
        e = new_expr(p, E_OBJECT);
        while (pk(p)->kind != T_EOF && !is_op(pk(p), "}")) {
            token_t *k;
            char *key;
            expr_t *val;
            skip_nl(p);
            if (is_op(pk(p), "}")) break;
            if (is_op(pk(p), ",")) { p->pos++; continue; }
            k = pk(p);
            if (k->kind == T_IDENT) {
                key = (k->text[0] == '$') ? k->text + 1 : k->text;
                p->pos++;
            } else if (k->kind == T_STRING || k->kind == T_NUMBER) {
                key = k->text; p->pos++;
            } else { key = "?"; p->pos++; }
            skip_nl(p);
            if (is_op(pk(p), ":")) p->pos++;
            skip_nl(p);
            val = parse_expr(p);
            if (val) {
                if (e->nargs >= cap) {
                    int nc = cap ? cap * 2 : 4;
                    char **nk = (char **)arena_alloc(p->ar, (size_t)nc * sizeof(char *));
                    expr_t **na = (expr_t **)arena_alloc(p->ar, (size_t)nc * sizeof(expr_t *));
                    if (nk && na) {
                        if (keys && e->nargs) {
                            memcpy(nk, keys, (size_t)e->nargs * sizeof(char *));
                            memcpy(na, e->args, (size_t)e->nargs * sizeof(expr_t *));
                        }
                        keys = nk; e->args = na; cap = nc;
                    }
                }
                if (keys && e->args) {
                    keys[e->nargs] = arena_strdup(p->ar, key);
                    e->args[e->nargs] = val;
                    e->nargs++;
                }
            }
            e->keys = keys;
            skip_nl(p);
            if (is_op(pk(p), ",")) p->pos++;
        }
        if (is_op(pk(p), "}")) p->pos++;
        p->depth--;
        return e;
    }
    if (t->kind == T_IDENT) {
        const char *txt = t->text;
        if (txt[0] == '@') {
            expr_t *call;
            p->pos++;
            if (!is_op(pk(p), "(")) {
                /* bare @name: treat as reference-like literal null */
                return new_expr(p, E_LIT);
            }
            call = new_expr(p, E_CALL);
            call->name = txt + 1;
            call->is_at = 1;
            p->pos++; p->depth++;
            {
                int cap = 0;
                while (pk(p)->kind != T_EOF && !is_op(pk(p), ")")) {
                    skip_nl(p);
                    if (is_op(pk(p), ")")) break;
                    if (is_op(pk(p), ",")) { p->pos++; continue; }
                    {
                        expr_t *a = parse_expr(p);
                        if (a) args_push(p, &call->args, &call->nargs, &cap, a);
                    }
                    skip_nl(p);
                    if (is_op(pk(p), ",")) p->pos++;
                }
            }
            if (is_op(pk(p), ")")) p->pos++;
            p->depth--;
            return call;
        }
        if (strcmp(txt, "true") == 0) {
            p->pos++; e = new_expr(p, E_LIT); e->lit_kind = 1; e->lit_bool = 1; return e;
        }
        if (strcmp(txt, "false") == 0) {
            p->pos++; e = new_expr(p, E_LIT); e->lit_kind = 1; e->lit_bool = 0; return e;
        }
        if (strcmp(txt, "null") == 0) {
            p->pos++; e = new_expr(p, E_LIT); e->lit_kind = 0; return e;
        }
        /* $name = expr inside an expression: binding assignment */
        if (txt[0] == '$' && is_op(pk_at(p, 1), "=")) {
            expr_t *asg = new_expr(p, E_ASSIGN);
            asg->name = txt;
            p->pos += 2;
            asg->a = parse_expr(p);
            return asg;
        }
        /* component call: uppercase head followed by '(' */
        if (isupper((unsigned char)txt[0]) && is_op(pk_at(p, 1), "(")) {
            expr_t *call = new_expr(p, E_CALL);
            call->name = txt;
            call->is_at = 0;
            p->pos += 2; p->depth++;
            {
                int cap = 0;
                while (pk(p)->kind != T_EOF && !is_op(pk(p), ")")) {
                    skip_nl(p);
                    if (is_op(pk(p), ")")) break;
                    if (is_op(pk(p), ",")) { p->pos++; continue; }
                    {
                        expr_t *a = parse_expr(p);
                        if (a) args_push(p, &call->args, &call->nargs, &cap, a);
                    }
                    skip_nl(p);
                    if (is_op(pk(p), ",")) p->pos++;
                }
            }
            if (is_op(pk(p), ")")) p->pos++;
            p->depth--;
            return call;
        }
        p->pos++;
        e = new_expr(p, E_REF); e->name = txt;
        return e;
    }
    /* unexpected token: consume and yield null (forgiving) */
    if (t->kind != T_EOF && t->kind != T_NL) p->pos++;
    p->failed = 1;
    return new_expr(p, E_LIT);
}

static expr_t *parse_postfix(parser_t *p) {
    expr_t *e = parse_primary(p);
    if (!e) return NULL;
    for (;;) {
        skip_nl(p);
        if (is_op(pk(p), ".")) {
            token_t *f;
            expr_t *m;
            p->pos++;
            f = pk(p);
            m = new_expr(p, E_MEMBER);
            m->a = e;
            if (f->kind == T_IDENT) {
                m->name = (f->text[0] == '$') ? f->text + 1 : f->text;
                /* $ in field position drops the prefix per key rules */
                p->pos++;
            } else if (f->kind == T_STRING || f->kind == T_NUMBER) {
                m->name = f->text; p->pos++;
            } else {
                m->name = "?";
            }
            e = m;
            continue;
        }
        if (is_op(pk(p), "[")) {
            expr_t *ix;
            p->pos++; p->depth++;
            ix = parse_expr(p);
            skip_nl(p);
            if (is_op(pk(p), "]")) p->pos++;
            p->depth--;
            {
                expr_t *m = new_expr(p, E_INDEX);
                m->a = e; m->b = ix; e = m;
            }
            continue;
        }
        break;
    }
    return e;
}

static expr_t *parse_unary(parser_t *p) {
    skip_nl(p);
    if (is_op(pk(p), "!") || is_op(pk(p), "-")) {
        char op = pk(p)->text[0];
        expr_t *e, *inner;
        p->pos++;
        inner = parse_unary(p);
        e = new_expr(p, E_UNARY);
        e->name = arena_strndup(p->ar, &op, 1);
        e->a = inner;
        return e;
    }
    return parse_postfix(p);
}

typedef expr_t *(*binfn)(parser_t *);

static expr_t *parse_binary(parser_t *p, binfn sub, const char *const *ops,
                            int nops) {
    expr_t *l = sub(p);
    if (!l) return NULL;
    for (;;) {
        int i, hit = -1;
        skip_nl(p);
        for (i = 0; i < nops; i++)
            if (is_op(pk(p), ops[i])) { hit = i; break; }
        if (hit < 0) break;
        {
            char *op = pk(p)->text;
            expr_t *r, *e;
            p->pos++;
            r = sub(p);
            e = new_expr(p, E_BINARY);
            e->name = op; e->a = l; e->b = r;
            l = e;
        }
    }
    return l;
}

static expr_t *parse_mul(parser_t *p) {
    static const char *const ops[] = {"*", "/", "%"};
    return parse_binary(p, parse_unary, ops, 3);
}
static expr_t *parse_add(parser_t *p) {
    static const char *const ops[] = {"+", "-"};
    return parse_binary(p, parse_mul, ops, 2);
}
static expr_t *parse_cmp(parser_t *p) {
    static const char *const ops[] = {">", "<", ">=", "<="};
    return parse_binary(p, parse_add, ops, 4);
}
static expr_t *parse_eq(parser_t *p) {
    static const char *const ops[] = {"==", "!="};
    return parse_binary(p, parse_cmp, ops, 2);
}
static expr_t *parse_and(parser_t *p) {
    static const char *const ops[] = {"&&"};
    return parse_binary(p, parse_eq, ops, 1);
}
static expr_t *parse_or(parser_t *p) {
    static const char *const ops[] = {"||"};
    return parse_binary(p, parse_and, ops, 1);
}

static expr_t *parse_expr(parser_t *p) {
    expr_t *cond = parse_or(p);
    int guard = 0;
    if (!cond) return NULL;
    while (guard++ < 64) {
        expr_t *t;
        skip_nl(p);
        if (!is_op(pk(p), "?")) break;
        /* only a single ternary level is consumed here; branches
         * recurse through parse_expr for right-associativity */
        p->pos++;
        t = new_expr(p, E_TERNARY);
        t->a = cond;
        t->b = parse_expr(p);
        skip_nl(p);
        if (is_op(pk(p), ":")) p->pos++;
        t->c = parse_expr(p);
        cond = t;
        break;
    }
    return cond;
}

/* Statement splitting (spec section 1.4). A newline ends a statement
 * at bracket depth zero unless the next line starts with '?' or a
 * ternary branch is still empty. The final statement is completed
 * only when a following token has arrived (or the stream ended). */
typedef struct { int start, end, completed; } range_t;

static int split_statements(token_t *toks, int n, int stream_ended,
                            range_t *out, int maxout) {
    int count = 0, start = 0, depth = 0, i;
    /* Ternary tracking at bracket depth zero (spec section 1.4 rule 3):
     * a ternary is open from '?' until the first complete operand
     * after its matching ':'. Phases: 1 = awaiting ':', 2 = awaiting
     * the operand after ':'. An operand counts as complete at a
     * newline once at least one token has followed the ':'. */
    int tphase[32];
    int tn = 0;
    int tokens_since_colon = 0;
    for (i = 0; i <= n; i++) {
        token_t *t = &toks[i];
        int at_eof = (i == n || t->kind == T_EOF);
        if (!at_eof && t->kind == T_OP) {
            if (strcmp(t->text, "(") == 0 || strcmp(t->text, "[") == 0 ||
                strcmp(t->text, "{") == 0) depth++;
            else if (strcmp(t->text, ")") == 0 || strcmp(t->text, "]") == 0 ||
                     strcmp(t->text, "}") == 0) { if (depth > 0) depth--; }
        }
        if (at_eof || (t->kind == T_NL && depth == 0)) {
            int end_stmt = at_eof;
            int completed = at_eof ? stream_ended : 1;
            if (!at_eof) {
                int j = i + 1, has_next = 0, next_is_q = 0;
                while (j < n && toks[j].kind == T_NL) j++;
                if (j < n && toks[j].kind != T_EOF) {
                    has_next = 1;
                    if (toks[j].kind == T_OP && strcmp(toks[j].text, "?") == 0)
                        next_is_q = 1;
                }
                if (tn > 0 && tphase[tn - 1] == 2 && tokens_since_colon > 0) {
                    tn--; /* operand after ':' complete: ternary closed */
                    tokens_since_colon = 0;
                }
                if (next_is_q || tn > 0) end_stmt = 0;
                else {
                    end_stmt = 1;
                    completed = has_next ? 1 : stream_ended;
                }
            }
            if (end_stmt) {
                int s0 = start, e0 = i;
                while (s0 < e0 && toks[s0].kind == T_NL) s0++;
                while (e0 > s0 && toks[e0 - 1].kind == T_NL) e0--;
                if (e0 > s0 && count < maxout) {
                    out[count].start = s0;
                    out[count].end = e0;
                    out[count].completed = completed;
                    count++;
                }
                start = i + 1;
            }
        }
        if (!at_eof && t->kind != T_NL && depth == 0 && t->kind == T_OP) {
            if (strcmp(t->text, "?") == 0) {
                if (tn < 32) tphase[tn++] = 1;
                tokens_since_colon = 0;
            } else if (strcmp(t->text, ":") == 0 && tn > 0 &&
                       tphase[tn - 1] == 1) {
                tphase[tn - 1] = 2;
                tokens_since_colon = 0;
            } else if (tn > 0 && tphase[tn - 1] == 2) {
                tokens_since_colon++;
            }
        } else if (!at_eof && t->kind != T_NL && depth == 0 && tn > 0 &&
                   tphase[tn - 1] == 2) {
            tokens_since_colon++;
        }
    }
    return count;
}

#define OUIL_MAX_STMTS 1024
#define OUIL_MAX_RANGES 2048

static int expr_is_call_named(expr_t *e, const char *name) {
    return e && e->kind == E_CALL && !e->is_at && e->name &&
           strcmp(e->name, name) == 0;
}

static void reparse(ouil_t *o) {
    char *prepared, *closed;
    int modified = 0, ntok = 0, nrange, ri;
    token_t *toks;
    range_t *ranges;

    clear_diags(o);
    arena_reset(&o->parse_arena);
    o->stmts = NULL;
    o->nstmts = 0;

    prepared = prepare_text(o->input ? o->input : "", o->input_len);
    closed = implicit_close(prepared, &modified);
    free(prepared);

    toks = lex_all(&o->parse_arena, closed, &ntok);
    free(closed);
    if (!toks) return;

    ranges = (range_t *)calloc(OUIL_MAX_RANGES, sizeof(range_t));
    nrange = split_statements(toks, ntok, o->ended, ranges, OUIL_MAX_RANGES);

    o->stmts = (stmt_t *)arena_alloc(&o->parse_arena,
                                     sizeof(stmt_t) * OUIL_MAX_STMTS);
    if (!o->stmts) { free(toks); free(ranges); return; }

    for (ri = 0; ri < nrange && o->nstmts < OUIL_MAX_STMTS; ri++) {
        parser_t p;
        token_t *head;
        stmt_t *st;
        memset(&p, 0, sizeof(p));
        p.toks = toks; p.n = ntok; p.ar = &o->parse_arena;
        p.pos = ranges[ri].start;
        p.in_stmt = 1;
        head = pk(&p);
        if (head->kind != T_IDENT || head->text[0] == '@') continue;
        {
            char *name = head->text;
            int is_state = (name[0] == '$');
            p.pos++;
            if (!is_op(pk(&p), "=")) continue; /* skipped line, no error */
            p.pos++;
            st = &o->stmts[o->nstmts];
            memset(st, 0, sizeof(*st));
            st->name = name;
            st->completed = ranges[ri].completed;
            st->expr = parse_expr(&p);
            if (!st->expr) continue;
            if (expr_is_call_named(st->expr, "Query")) st->kind = 2;
            else if (expr_is_call_named(st->expr, "Mutation")) st->kind = 3;
            else if (is_state) st->kind = 1;
            else st->kind = 0;
            o->nstmts++;
        }
    }

    /* Pending tail that needed implicit closing never replaces a
     * completed statement of the same name (spec section 4 rule 3). */
    if (!o->ended && modified && o->nstmts > 0) {
        stmt_t *last = &o->stmts[o->nstmts - 1];
        int i;
        if (!last->completed) {
            for (i = 0; i < o->nstmts - 1; i++) {
                if (o->stmts[i].completed &&
                    strcmp(o->stmts[i].name, last->name) == 0) {
                    o->nstmts--;
                    break;
                }
            }
        }
    }
    free(toks);
    free(ranges);
}

/* ------------------------------------------------------------------ */
/* library ("doomui") -- prop order follows the fixture LibrarySpec    */
/* plus documented extensions (Header, TextContent, Separator,         */
/* BarChart, Series, FormControl).                                     */

typedef struct {
    const char *name;
    const char *props[6];     /* positional prop names, NULL-padded */
    int required_mask;        /* bit i: prop i required */
    int nprops;
} comp_spec_t;

enum { PT_ANY, PT_STR, PT_NUM, PT_ARR, PT_ACTION, PT_COMP, PT_OBJ, PT_NUMSTR };

static const comp_spec_t COMPS[] = {
    {"Stack",       {"children", "direction"}, (1<<0), 2},
    {"Card",        {"title", "children"}, (1<<0), 2},
    {"Header",      {"title", "subtitle"}, (1<<0), 2},
    {"Text",        {"text", "variant"}, (1<<0), 2},
    {"TextContent", {"text"}, (1<<0), 1},
    {"Tag",         {"text", "color"}, (1<<0), 2},
    {"Metric",      {"label", "value"}, (1<<0)|(1<<1), 2},
    {"Button",      {"label", "action", "variant", "share"}, (1<<0), 4},
    {"Separator",   {0}, 0, 0},
    {"BarChart",    {"labels", "series", "variant", "height"}, (1<<0)|(1<<1), 4},
    {"Series",      {"category", "values"}, (1<<0)|(1<<1), 2},
    {"Table",       {"columns"}, (1<<0), 1},
    {"Col",         {"label", "data"}, (1<<0), 2},
    {"Form",        {"name", "children"}, (1<<0)|(1<<1), 2},
    {"FormControl", {"label", "control"}, (1<<0)|(1<<1), 2},
    {"Input",       {"name", "placeholder", "value", "rules"}, (1<<0), 4},
    {"Select",      {"name", "items", "value"}, (1<<0)|(1<<1), 3},
    {"SelectItem",  {"value", "label"}, (1<<0)|(1<<1), 2},
    /* Milestone 4 extensions: Row is a horizontal Stack, Progress is
     * a labelled value/max bar (used by voice threat/status cards).
     * Both are inventions of this client, like Header/TextContent. */
    {"Row",         {"children"}, (1<<0), 1},
    {"Progress",    {"label", "value", "max"}, (1<<0)|(1<<1), 3},
    {NULL, {0}, 0, 0}
};

static const comp_spec_t *find_comp(const char *name) {
    int i;
    for (i = 0; COMPS[i].name; i++)
        if (strcmp(COMPS[i].name, name) == 0) return &COMPS[i];
    return NULL;
}

static int prop_type(const char *comp, const char *prop) {
    if (strcmp(prop, "action") == 0 || strcmp(prop, "share") == 0) return PT_ACTION;
    if (strcmp(prop, "children") == 0 || strcmp(prop, "columns") == 0 ||
        strcmp(prop, "items") == 0 || strcmp(prop, "series") == 0 ||
        strcmp(prop, "labels") == 0 || strcmp(prop, "values") == 0 ||
        strcmp(prop, "data") == 0) return PT_ARR;
    if (strcmp(prop, "value") == 0 && strcmp(comp, "Metric") == 0)
        return PT_NUMSTR;
    if (strcmp(comp, "Progress") == 0 &&
        (strcmp(prop, "value") == 0 || strcmp(prop, "max") == 0))
        return PT_NUM;
    if (strcmp(prop, "height") == 0) return PT_NUM;
    if (strcmp(prop, "rules") == 0) return PT_OBJ;
    if (strcmp(prop, "control") == 0) return PT_COMP;
    return PT_STR;
}

static int type_ok(int pt, const value_t *v) {
    if (!v || v->kind == V_UNRESOLVED) return 0;
    switch (pt) {
        case PT_STR: return v->kind == V_STR || v->kind == V_NUM ||
                            v->kind == V_BOOL;
        case PT_NUM: return v->kind == V_NUM;
        case PT_NUMSTR: return v->kind == V_NUM || v->kind == V_STR;
        case PT_ARR: return v->kind == V_ARR;
        case PT_OBJ: return v->kind == V_OBJ;
        case PT_ACTION: return v->kind == V_ACTION || v->kind == V_ARR;
        case PT_COMP: return v->kind == V_COMP;
        default: return 1;
    }
}

/* ------------------------------------------------------------------ */
/* evaluator                                                           */

typedef struct {
    ouil_t *o;
    const char *stmt_name;
    int default_mode;      /* state-default evaluation (spec 5.1) */
    int depth;
    char *in_progress;     /* per-statement cycle guard (eval arena) */
    struct { const char *name; const value_t *val; } bind[32];
    int nbind;
} eval_ctx_t;

static value_t eval_expr(eval_ctx_t *ctx, expr_t *e, int value_pos);
static value_t eval_stmt_by_index(eval_ctx_t *ctx, int idx);
static void run_actions(ouil_t *o, const value_t *action);

static stmt_t *find_stmt(ouil_t *o, const char *name, int *idx_out) {
    int i;
    for (i = o->nstmts - 1; i >= 0; i--) {
        if (strcmp(o->stmts[i].name, name) == 0) {
            if (idx_out) *idx_out = i;
            return &o->stmts[i];
        }
    }
    return NULL;
}

static value_t member_of(ouil_t *o, eval_ctx_t *ctx, const value_t *v,
                         const char *field) {
    value_t nullv = ev_simple(o, V_NULL);
    int i;
    (void)ctx;
    if (!v || v->kind == V_NULL || v->kind == V_UNRESOLVED) return nullv;
    if (v->kind == V_COMP || v->kind == V_ACTION) return nullv;
    if (v->kind == V_OBJ) {
        const value_t *f = obj_get(v, field);
        return f ? value_copy_eval(o, f) : nullv;
    }
    if (v->kind == V_ARR) {
        value_t arr;
        if (strcmp(field, "length") == 0) {
            value_t r = ev_simple(o, V_NUM);
            r.num = v->len;
            return r;
        }
        arr = ev_simple(o, V_ARR);
        for (i = 0; i < v->len; i++) {
            const value_t *el = &v->items[i];
            /* Pluck element resolution: an array element read by an
             * integer field indexes (m.0 over [[1,2],[3,4]] -> [1,3]);
             * other fields recurse through member_of. */
            if (el->kind == V_ARR) {
                char *endp = NULL;
                long ix = strtol(field, &endp, 10);
                if (endp && *endp == 0 && ix >= 0 && ix < el->len) {
                    ev_arr_push(o, &arr,
                                value_copy_eval(o, &el->items[ix]));
                    continue;
                }
                if (endp && *endp == 0) {
                    ev_arr_push(o, &arr, nullv);
                    continue;
                }
            }
            ev_arr_push(o, &arr, member_of(o, ctx, el, field));
        }
        return arr;
    }
    if (v->kind == V_STR && strcmp(field, "length") == 0) {
        value_t r = ev_simple(o, V_NUM);
        r.num = (double)strlen(v->str ? v->str : "");
        return r;
    }
    return nullv;
}

static value_t field_path(ouil_t *o, eval_ctx_t *ctx, const value_t *v,
                          const char *path) {
    value_t cur = value_copy_eval(o, v);
    if (!path || !*path) return cur;
    /* split on dots, walking members one segment at a time */
    while (path && *path) {
        const char *next = strchr(path, '.');
        char *seg;
        if (!next) {
            return member_of(o, ctx, &cur, path);
        }
        seg = xstrndup(path, (size_t)(next - path));
        cur = member_of(o, ctx, &cur, seg);
        free(seg);
        path = next + 1;
    }
    return cur;
}

static action_call_t capture_action(ouil_t *o, eval_ctx_t *ctx,
                                    const char *name, expr_t *node) {
    action_call_t ac;
    int i;
    memset(&ac, 0, sizeof(ac));
    ac.name = arena_strdup(&o->eval_arena, name);
    ac.node = node;
    ac.env_len = ctx->nbind;
    if (ctx->nbind > 0) {
        ac.env_names = (char **)arena_alloc(&o->eval_arena,
            (size_t)ctx->nbind * sizeof(char *));
        ac.env_vals = (value_t *)arena_alloc(&o->eval_arena,
            (size_t)ctx->nbind * sizeof(value_t));
        for (i = 0; i < ctx->nbind; i++) {
            ac.env_names[i] = arena_strdup(&o->eval_arena, ctx->bind[i].name);
            ac.env_vals[i] = value_copy_eval(o, ctx->bind[i].val);
        }
    }
    return ac;
}

static value_t make_action(ouil_t *o, eval_ctx_t *ctx, const char *name,
                           expr_t *node) {
    value_t v = ev_simple(o, V_ACTION);
    v.actions = (action_call_t *)arena_alloc(&o->eval_arena,
                                             sizeof(action_call_t));
    if (v.actions) {
        v.actions[0] = capture_action(o, ctx, name, node);
        v.alen = v.acap = 1;
    }
    return v;
}

static int is_builtin_fn(const char *n) {
    static const char *const names[] = {
        "Count","First","Last","Sum","Avg","Min","Max","Filter","Sort",
        "Round","Abs","Floor","Ceil","Each", NULL};
    int i;
    for (i = 0; names[i]; i++) if (strcmp(names[i], n) == 0) return 1;
    return 0;
}

static int is_builtin_action(const char *n) {
    return strcmp(n, "Set") == 0 || strcmp(n, "Reset") == 0 ||
           strcmp(n, "Run") == 0 || strcmp(n, "ToAssistant") == 0 ||
           strcmp(n, "OpenUrl") == 0;
}

static value_t apply_math(ouil_t *o, const value_t *v, const char *fn,
                          double decimals) {
    value_t r;
    int i;
    if (v->kind == V_ARR) {
        r = ev_simple(o, V_ARR);
        for (i = 0; i < v->len; i++)
            ev_arr_push(o, &r, apply_math(o, &v->items[i], fn, decimals));
        return r;
    }
    r = ev_simple(o, V_NUM);
    {
        double x = to_number(v);
        if (strcmp(fn, "Abs") == 0) r.num = fabs(x);
        else if (strcmp(fn, "Floor") == 0) r.num = floor(x);
        else if (strcmp(fn, "Ceil") == 0) r.num = ceil(x);
        else {
            double p = pow(10.0, decimals);
            r.num = floor(x * p + 0.5) / p;
        }
    }
    return r;
}

static int parse_number_str(const char *s, double *out) {
    char *end = NULL;
    double d;
    if (!s || !*s) return 0;
    d = strtod(s, &end);
    if (end == s) return 0;
    if (out) *out = d;
    return 1;
}

/* Fold one UTF-8 char for locale-ish comparison; advances *pp. */
static int sort_fold_char(const unsigned char **pp) {
    const unsigned char *p = *pp;
    int c = *p;
    if (c >= 0x80) {
        unsigned cp = 0;
        if ((c & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
            cp = ((c & 0x1F) << 6) | (p[1] & 0x3F);
            *pp = p + 2;
        } else if ((c & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 &&
                   (p[2] & 0xC0) == 0x80) {
            cp = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) |
                 (p[2] & 0x3F);
            *pp = p + 3;
        } else {
            *pp = p + 1;
            return c;
        }
        /* Latin-1 letters fold to their base letter */
        if (cp >= 0xC0 && cp <= 0xFF && cp != 0xD7 && cp != 0xF7) {
            unsigned lo = (cp >= 0xC0 && cp <= 0xDE) ? cp + 0x20 : cp; /* to lowercase */
            if (lo >= 0xE0 && lo <= 0xE7) return 'a';
            if (lo == 0xE8 || lo == 0xE9 || lo == 0xEA || lo == 0xEB)
                return 'e';
            if (lo >= 0xEC && lo <= 0xEF) return 'i';
            if (lo == 0xF0) return 'd';
            if (lo == 0xF1) return 'n';
            if (lo >= 0xF2 && lo <= 0xF8) return 'o';
            if (lo == 0xF9 || lo == 0xFA || lo == 0xFB || lo == 0xFC)
                return 'u';
            if (lo == 0xFD || lo == 0xFF) return 'y';
            if (cp == 0xDF) return 's';
            return (int)cp;
        }
        return (int)cp;
    }
    *pp = p + 1;
    return tolower(c);
}

/* @Sort comparison: numeric when both look numeric, else string */
static int sort_cmp(ouil_t *o, const value_t *a, const value_t *b) {
    double da = 0, db = 0;
    int a_num = (a->kind == V_NUM) ||
                (a->kind == V_STR && parse_number_str(a->str, &da));
    int b_num = (b->kind == V_NUM) ||
                (b->kind == V_STR && parse_number_str(b->str, &db));
    if (a->kind == V_NUM) da = a->num;
    if (b->kind == V_NUM) db = b->num;
    if (a_num && b_num) return da < db ? -1 : da > db ? 1 : 0;
    {
        char *sa = to_string(o, a);
        char *sb = to_string(o, b);
        const unsigned char *pa = (const unsigned char *)sa;
        const unsigned char *pb = (const unsigned char *)sb;
        /* Simplified localeCompare("en") approximation: fold case and
         * common Latin-1 accents to their base letter. */
        for (;;) {
            int ca = sort_fold_char(&pa), cb = sort_fold_char(&pb);
            if (ca != cb) return ca < cb ? -1 : 1;
            if (!ca) break;
        }
        return 0;
    }
}

static value_t eval_arg(eval_ctx_t *ctx, expr_t *e) {
    return eval_expr(ctx, e, 0);
}

static value_t eval_builtin(eval_ctx_t *ctx, expr_t *e) {
    ouil_t *o = ctx->o;
    const char *n = e->name;
    value_t arg0 = ev_simple(o, V_NULL);
    value_t r;
    int i;
    if (strcmp(n, "Each") == 0) {
        value_t arr, out;
        char *var;
        if (e->nargs < 3) return ev_simple(o, V_ARR);
        arr = eval_arg(ctx, e->args[0]);
        if (arr.kind != V_ARR) return ev_simple(o, V_ARR);
        var = to_string(o, &(value_t){0});
        {
            value_t vn = eval_arg(ctx, e->args[1]);
            var = to_string(o, &vn);
        }
        out = ev_simple(o, V_ARR);
        for (i = 0; i < arr.len && ctx->nbind < 32; i++) {
            value_t t;
            ctx->bind[ctx->nbind].name = var;
            ctx->bind[ctx->nbind].val = &arr.items[i];
            ctx->nbind++;
            t = eval_expr(ctx, e->args[2], 1);
            ctx->nbind--;
            if (t.kind != V_UNRESOLVED) ev_arr_push(o, &out, t);
        }
        return out;
    }
    if (e->nargs > 0) arg0 = eval_arg(ctx, e->args[0]);

    if (strcmp(n, "Count") == 0) {
        r = ev_simple(o, V_NUM);
        r.num = arg0.kind == V_ARR ? arg0.len : 0;
        return r;
    }
    if (strcmp(n, "First") == 0) {
        if (arg0.kind == V_ARR && arg0.len > 0)
            return value_copy_eval(o, &arg0.items[0]);
        return ev_simple(o, V_NULL);
    }
    if (strcmp(n, "Last") == 0) {
        if (arg0.kind == V_ARR && arg0.len > 0)
            return value_copy_eval(o, &arg0.items[arg0.len - 1]);
        return ev_simple(o, V_NULL);
    }
    if (strcmp(n, "Sum") == 0 || strcmp(n, "Avg") == 0 ||
        strcmp(n, "Min") == 0 || strcmp(n, "Max") == 0) {
        double acc = 0;
        r = ev_simple(o, V_NUM);
        if (arg0.kind != V_ARR) return r;
        if (strcmp(n, "Min") == 0 || strcmp(n, "Max") == 0) {
            if (arg0.len == 0) return r;
            acc = to_number(&arg0.items[0]);
            for (i = 1; i < arg0.len; i++) {
                double x = to_number(&arg0.items[i]);
                if (strcmp(n, "Min") == 0 ? x < acc : x > acc) acc = x;
            }
            r.num = acc;
            return r;
        }
        for (i = 0; i < arg0.len; i++) acc += to_number(&arg0.items[i]);
        r.num = strcmp(n, "Avg") == 0
            ? (arg0.len ? acc / arg0.len : 0) : acc;
        return r;
    }
    if (strcmp(n, "Filter") == 0) {
        value_t out = ev_simple(o, V_ARR);
        char *field = "", *op = "==";
        value_t want = ev_simple(o, V_NULL);
        if (arg0.kind != V_ARR) return out;
        if (e->nargs > 1) { value_t f = eval_arg(ctx, e->args[1]); field = to_string(o, &f); }
        if (e->nargs > 2) { value_t f = eval_arg(ctx, e->args[2]); op = to_string(o, &f); }
        if (e->nargs > 3) want = eval_arg(ctx, e->args[3]);
        for (i = 0; i < arg0.len; i++) {
            value_t fv = field_path(o, ctx, &arg0.items[i], field);
            int keep = 0;
            if (strcmp(op, "==") == 0) keep = loose_equal(&fv, &want);
            else if (strcmp(op, "!=") == 0) keep = !loose_equal(&fv, &want);
            else if (strcmp(op, ">") == 0) keep = to_number(&fv) > to_number(&want);
            else if (strcmp(op, "<") == 0) keep = to_number(&fv) < to_number(&want);
            else if (strcmp(op, ">=") == 0) keep = to_number(&fv) >= to_number(&want);
            else if (strcmp(op, "<=") == 0) keep = to_number(&fv) <= to_number(&want);
            else if (strcmp(op, "contains") == 0) {
                char *hs = to_string(o, &fv);
                char *nd = to_string(o, &want);
                keep = strstr(hs, nd) != NULL;
            } else keep = 0;
            if (keep) ev_arr_push(o, &out, value_copy_eval(o, &arg0.items[i]));
        }
        return out;
    }
    if (strcmp(n, "Sort") == 0) {
        char *field = "";
        int desc = 0, j;
        value_t out;
        if (arg0.kind != V_ARR) return arg0;
        if (e->nargs > 1) { value_t f = eval_arg(ctx, e->args[1]); field = to_string(o, &f); }
        if (e->nargs > 2) {
            value_t f = eval_arg(ctx, e->args[2]);
            char *d = to_string(o, &f);
            desc = strcmp(d, "desc") == 0;
        }
        out = value_copy_eval(o, &arg0);
        /* stable insertion sort; arrays beyond 8192 keep input order
         * past the cap (bounded work for a framebuffer client) */
        {
            int lim = out.len < 8192 ? out.len : 8192;
            for (i = 1; i < lim; i++) {
                value_t key = out.items[i];
                value_t kf = field_path(o, ctx, &key, field);
                j = i - 1;
                while (j >= 0) {
                    value_t jf = field_path(o, ctx, &out.items[j], field);
                    int c = sort_cmp(o, &jf, &kf);
                    if (desc) c = -c;
                    if (c <= 0) break;
                    out.items[j + 1] = out.items[j];
                    j--;
                }
                out.items[j + 1] = key;
            }
        }
        return out;
    }
    if (strcmp(n, "Round") == 0 || strcmp(n, "Abs") == 0 ||
        strcmp(n, "Floor") == 0 || strcmp(n, "Ceil") == 0) {
        double dec = 0;
        if (e->nargs > 1) {
            value_t d = eval_arg(ctx, e->args[1]);
            dec = to_number(&d);
        }
        return apply_math(o, &arg0, n, dec);
    }
    return ev_simple(o, V_NULL);
}

static int enum_ok(const char *comp, const char *prop, const value_t *v) {
    const char *s;
    if (!v || v->kind != V_STR || !v->str) return 1;
    s = v->str;
    if (strcmp(comp, "Tag") == 0 && strcmp(prop, "color") == 0)
        return strcmp(s,"gray")==0||strcmp(s,"green")==0||strcmp(s,"red")==0||
               strcmp(s,"pink")==0||strcmp(s,"cyan")==0||strcmp(s,"gold")==0||
               strcmp(s,"blue")==0;
    if (strcmp(comp, "Text") == 0 && strcmp(prop, "variant") == 0)
        return strcmp(s,"body")==0||strcmp(s,"heading")==0;
    if (strcmp(comp, "Button") == 0 && strcmp(prop, "variant") == 0)
        return strcmp(s,"primary")==0||strcmp(s,"secondary")==0;
    if (strcmp(comp, "Stack") == 0 && strcmp(prop, "direction") == 0)
        return strcmp(s,"row")==0||strcmp(s,"column")==0;
    if (strcmp(comp, "BarChart") == 0 && strcmp(prop, "variant") == 0)
        return strcmp(s,"grouped")==0||strcmp(s,"stacked")==0;
    return 1;
}

static value_t eval_component(eval_ctx_t *ctx, expr_t *e) {
    ouil_t *o = ctx->o;
    const comp_spec_t *spec = find_comp(e->name);
    value_t comp;
    int i;
    if (!spec) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Unknown component %s", e->name);
        diag(o, "unknown-component", ctx->stmt_name, msg);
        return ev_simple(o, V_UNRESOLVED);
    }
    if (e->nargs > spec->nprops)
        diag(o, "excess-args", ctx->stmt_name, "extra arguments dropped");
    comp = ev_simple(o, V_COMP);
    comp.comp = arena_strdup(&o->eval_arena, e->name);
    for (i = 0; i < spec->nprops; i++) {
        const char *prop = spec->props[i];
        int required = (spec->required_mask >> i) & 1;
        value_t v;
        int present = i < e->nargs;
        int is_null_lit = present && e->args[i]->kind == E_LIT &&
                          e->args[i]->lit_kind == 0;
        if (!present || is_null_lit) {
            if (required) {
                if (!present && !o->ended) {
                    /* still streaming: prop may yet arrive */
                } else if (!present) {
                    diag(o, "missing-required", ctx->stmt_name, prop);
                } else {
                    diag(o, "null-required", ctx->stmt_name, prop);
                }
                if (present && is_null_lit && !o->ended) {
                    /* explicit null mid-stream: treat as not-yet */
                }
                return ev_simple(o, V_UNRESOLVED);
            }
            continue;
        }
        v = eval_expr(ctx, e->args[i], 1);
        if (v.kind == V_UNRESOLVED) {
            if (required) return v; /* not yet / broken: drop component */
            continue;
        }
        if (v.kind == V_NULL && !required) {
            continue;
        }
        if (!type_ok(prop_type(spec->name, prop), &v) ||
            !enum_ok(spec->name, prop, &v)) {
            diag(o, "type-mismatch", ctx->stmt_name, prop);
            if (required) return ev_simple(o, V_UNRESOLVED);
            continue;
        }
        /* component-slot validation: children/columns/items/series
         * arrays keep only component elements (spec errors fixture
         * 013); anything else is a type-mismatch and is dropped */
        if (prop_type(spec->name, prop) == PT_ARR &&
            (strcmp(prop, "children") == 0 || strcmp(prop, "columns") == 0 ||
             strcmp(prop, "items") == 0 || strcmp(prop, "series") == 0) &&
            v.kind == V_ARR) {
            value_t kept = ev_simple(o, V_ARR);
            int k2;
            for (k2 = 0; k2 < v.len; k2++) {
                value_t el = v.items[k2];
                if (el.kind == V_COMP) {
                    ev_arr_push(o, &kept, el);
                } else if (el.kind == V_NULL) {
                    ev_arr_push(o, &kept, el); /* explicit null kept */
                } else if (el.kind == V_ARR) {
                    /* flatten nested component arrays (@Each results) */
                    int k3;
                    for (k3 = 0; k3 < el.len; k3++) {
                        if (el.items[k3].kind == V_COMP)
                            ev_arr_push(o, &kept, el.items[k3]);
                        else if (el.items[k3].kind == V_NULL)
                            ev_arr_push(o, &kept, el.items[k3]);
                        else {
                            char idx[64];
                            snprintf(idx, sizeof(idx), "%s[%d][%d]",
                                     prop, k2, k3);
                            diag(o, "type-mismatch", ctx->stmt_name, idx);
                        }
                    }
                } else {
                    char idx[64];
                    snprintf(idx, sizeof(idx), "%s[%d]", prop, k2);
                    diag(o, "type-mismatch", ctx->stmt_name, idx);
                }
            }
            v = kept;
        }
        /* string props accept numbers/bools: store their string form */
        if (prop_type(spec->name, prop) == PT_STR && v.kind != V_STR) {
            value_t s = ev_simple(o, V_STR);
            s.str = to_string(o, &v);
            v = s;
        }
        /* two-way binding: $ref passed to Input.value / Select.value */
        if (((strcmp(spec->name, "Input") == 0) ||
             (strcmp(spec->name, "Select") == 0)) &&
            strcmp(prop, "value") == 0 &&
            e->args[i]->kind == E_REF && e->args[i]->name &&
            e->args[i]->name[0] == '$') {
            ev_obj_set(o, &comp, "\x01bind", (value_t){0});
            {
                value_t *bp = &comp.vals[comp.olen - 1];
                bp->kind = V_STR;
                bp->str = arena_strdup(&o->eval_arena, e->args[i]->name);
            }
        }
        ev_obj_set(o, &comp, prop, v);
    }
    return comp;
}

static value_t eval_call(eval_ctx_t *ctx, expr_t *e, int value_pos) {
    ouil_t *o = ctx->o;
    const char *n = e->name;
    if (!e->is_at && (strcmp(n, "Query") == 0 || strcmp(n, "Mutation") == 0)) {
        /* reserved: only valid as a whole statement right side */
        if (value_pos) {
            diag(o, "inline-reserved", ctx->stmt_name, n);
            return ev_simple(o, V_UNRESOLVED);
        }
        return ev_simple(o, V_NULL);
    }
    if (!e->is_at && strcmp(n, "Action") == 0) {
        value_t v = ev_simple(o, V_ACTION);
        int i;
        for (i = 0; i < e->nargs; i++) {
            value_t sub = eval_expr(ctx, e->args[i], 0);
            int j;
            if (sub.kind == V_ARR) {
                /* Action([a, b]): the array holds the actions */
                int k;
                for (k = 0; k < sub.len; k++) {
                    value_t el = sub.items[k];
                    int m;
                    if (el.kind != V_ACTION) continue;
                    for (m = 0; m < el.alen; m++) {
                        if (v.alen >= v.acap) {
                            int nc = v.acap ? v.acap * 2 : 4;
                            action_call_t *na = (action_call_t *)arena_alloc(
                                &o->eval_arena, (size_t)nc * sizeof(action_call_t));
                            if (!na) break;
                            if (v.actions && v.alen)
                                memcpy(na, v.actions, (size_t)v.alen * sizeof(action_call_t));
                            v.actions = na; v.acap = nc;
                        }
                        v.actions[v.alen++] = el.actions[m];
                    }
                }
                continue;
            }
            if (sub.kind != V_ACTION) continue;
            for (j = 0; j < sub.alen; j++) {
                if (v.alen >= v.acap) {
                    int nc = v.acap ? v.acap * 2 : 4;
                    action_call_t *na = (action_call_t *)arena_alloc(
                        &o->eval_arena, (size_t)nc * sizeof(action_call_t));
                    if (!na) break;
                    if (v.actions && v.alen)
                        memcpy(na, v.actions, (size_t)v.alen * sizeof(action_call_t));
                    v.actions = na; v.acap = nc;
                }
                v.actions[v.alen++] = sub.actions[j];
            }
        }
        return v;
    }
    if (e->is_at) {
        if (strcmp(n, "Action") == 0) {
            expr_t *tmp = e;
            tmp->is_at = 0;
            return eval_call(ctx, tmp, value_pos);
        }
        if (ctx->default_mode && (is_builtin_action(n) ||
                                  !is_builtin_fn(n)))
            return ev_simple(o, V_NULL); /* actions/library fns: null in defaults */
        if (is_builtin_action(n)) {
            if (ctx->default_mode) return ev_simple(o, V_NULL);
            return make_action(o, ctx, n, e);
        }
        if (is_builtin_fn(n)) return eval_builtin(ctx, e);
        if (strcmp(n, "CopyToClipboard") == 0 ||
            strcmp(n, "EquipWeapon") == 0 || strcmp(n, "TrackTarget") == 0 ||
            strcmp(n, "ToggleAutomap") == 0 || strcmp(n, "ToggleRadar") == 0 ||
            strcmp(n, "CloseVisor") == 0) {
            /* custom actions declared by this library: the host
             * receives them as custom events (spec sections 2.5,
             * 6.3); the DOOM adapter dispatches the game actions
             * to OUIL_GameExec */
            if (ctx->default_mode) return ev_simple(o, V_NULL);
            return make_action(o, ctx, n, e);
        }
        {
            int fi;
            for (fi = 0; fi < o->ncustom_fns; fi++) {
                const struct ouil_custom_fn *fn = &o->custom_fns[fi];
                if (strcmp(fn->name, n) != 0) continue;
                if (e->nargs > fn->nparams) {
                    diag(o, "excess-args", ctx->stmt_name, "extra arguments dropped");
                }
                if (e->nargs < fn->required_count) {
                    diag(o, "missing-required", ctx->stmt_name, fn->name);
                    return ev_simple(o, V_NULL);
                }
                {
                    int use = e->nargs < fn->nparams ? e->nargs : fn->nparams;
                    int ai;
                    value_t av[8];
                    const char *argv[8];
                    char num_bufs[8][64];
                    char out_buf[4096];
                    for (ai = 0; ai < use; ai++) {
                        av[ai] = eval_expr(ctx, e->args[ai], 1);
                    }
                    for (ai = 0; ai < use; ai++) {
                        vkind_t k = av[ai].kind;
                        if (ai < fn->required_count && (k == V_NULL || k == V_UNRESOLVED)) {
                            return ev_simple(o, V_NULL);
                        }
                        if (k != V_NULL && k != V_UNRESOLVED && fn->param_types[ai] != OUIL_T_ANY) {
                            int want = fn->param_types[ai];
                            int ok = (want == OUIL_T_STR && k == V_STR) ||
                                     (want == OUIL_T_NUM && k == V_NUM) ||
                                     (want == OUIL_T_BOOL && k == V_BOOL) ||
                                     (want == OUIL_T_ARR && k == V_ARR) ||
                                     (want == OUIL_T_OBJ && k == V_OBJ);
                            if (!ok) {
                                diag(o, "type-mismatch", ctx->stmt_name, fn->name);
                                return ev_simple(o, V_NULL);
                            }
                        }
                        if (k == V_STR) {
                            argv[ai] = av[ai].str ? av[ai].str : "";
                        } else if (k == V_NUM) {
                            snprintf(num_bufs[ai], sizeof(num_bufs[ai]), "%.15g", av[ai].num);
                            argv[ai] = num_bufs[ai];
                        } else if (k == V_BOOL) {
                            argv[ai] = av[ai].boolean ? "true" : "false";
                        } else {
                            argv[ai] = NULL;
                        }
                    }
                    out_buf[0] = 0;
                    if (fn->cb && fn->cb(use, argv, out_buf, sizeof(out_buf), fn->ud)) {
                        value_t rv = ev_simple(o, V_STR);
                        rv.str = arena_strdup(&o->eval_arena, out_buf);
                        return rv;
                    }
                    return ev_simple(o, V_NULL);
                }
            }
        }
        {
            char msg[128];
            snprintf(msg, sizeof(msg), "Unknown function @%s", n);
            diag(o, "unknown-function", ctx->stmt_name, msg);
        }
        return ev_simple(o, V_NULL);
    }
    if (ctx->default_mode) return ev_simple(o, V_NULL);
    return eval_component(ctx, e);
}

static value_t eval_ref(eval_ctx_t *ctx, const char *name) {
    ouil_t *o = ctx->o;
    int i, idx = -1;
    stmt_t *st;
    for (i = ctx->nbind - 1; i >= 0; i--) {
        if (strcmp(ctx->bind[i].name, name) == 0)
            return value_copy_eval(o, ctx->bind[i].val);
    }
    st = find_stmt(o, name, &idx);
    if (st) return eval_stmt_by_index(ctx, idx);
    if (name[0] == '$') {
        state_entry_t *e = store_find(o, name, 1);
        if (e && e->has_value) return value_copy_eval(o, &e->val);
        return ev_simple(o, V_NULL);
    }
    return ev_simple(o, V_UNRESOLVED);
}

static value_t eval_expr(eval_ctx_t *ctx, expr_t *e, int value_pos) {
    ouil_t *o = ctx->o;
    value_t r;
    if (!e) return ev_simple(o, V_NULL);
    if (++ctx->depth > 400) { ctx->depth--; return ev_simple(o, V_NULL); }
    switch (e->kind) {
        case E_LIT:
            r = ev_simple(o, e->lit_kind == 1 ? V_BOOL :
                               e->lit_kind == 2 ? V_NUM :
                               e->lit_kind == 3 ? V_STR : V_NULL);
            r.boolean = e->lit_bool;
            r.num = e->lit_num;
            if (e->lit_kind == 3)
                r.str = arena_strdup(&o->eval_arena,
                                     e->lit_str ? e->lit_str : "");
            break;
        case E_REF:
            r = eval_ref(ctx, e->name);
            break;
        case E_ASSIGN: {
            value_t v = eval_expr(ctx, e->a, 0);
            if (e->name && e->name[0] == '$' && !ctx->default_mode)
                store_set(o, e->name, &v, 1, 0);
            r = v;
            break;
        }
        case E_ARRAY: {
            int i;
            r = ev_simple(o, V_ARR);
            for (i = 0; i < e->nargs; i++) {
                value_t el = eval_expr(ctx, e->args[i], 1);
                if (el.kind != V_UNRESOLVED) ev_arr_push(o, &r, el);
            }
            break;
        }
        case E_OBJECT: {
            int i;
            r = ev_simple(o, V_OBJ);
            for (i = 0; i < e->nargs; i++) {
                value_t v = eval_expr(ctx, e->args[i], 0);
                if (v.kind == V_UNRESOLVED) v = ev_simple(o, V_NULL);
                ev_obj_set(o, &r, e->keys[i], v);
            }
            break;
        }
        case E_CALL:
            r = eval_call(ctx, e, value_pos);
            break;
        case E_UNARY: {
            value_t v = eval_expr(ctx, e->a, 0);
            if (e->name && e->name[0] == '!') {
                r = ev_simple(o, V_BOOL);
                r.boolean = !truthy(&v);
            } else {
                r = ev_simple(o, V_NUM);
                r.num = -to_number(&v);
            }
            break;
        }
        case E_BINARY: {
            const char *op = e->name;
            if (strcmp(op, "&&") == 0) {
                value_t l = eval_expr(ctx, e->a, 0);
                r = truthy(&l) ? eval_expr(ctx, e->b, 0) : l;
                break;
            }
            if (strcmp(op, "||") == 0) {
                value_t l = eval_expr(ctx, e->a, 0);
                r = truthy(&l) ? l : eval_expr(ctx, e->b, 0);
                break;
            }
            {
                value_t l = eval_expr(ctx, e->a, 0);
                value_t rr = eval_expr(ctx, e->b, 0);
                if (strcmp(op, "+") == 0 &&
                    (l.kind == V_STR || rr.kind == V_STR)) {
                    char *ls = to_string(o, &l);
                    char *rs = to_string(o, &rr);
                    r = ev_simple(o, V_STR);
                    r.str = (char *)arena_alloc(&o->eval_arena,
                        strlen(ls) + strlen(rs) + 1);
                    if (r.str) strcpy(r.str, ls), strcat(r.str, rs);
                    break;
                }
                if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0) {
                    int eq = loose_equal(&l, &rr);
                    r = ev_simple(o, V_BOOL);
                    r.boolean = strcmp(op, "==") == 0 ? eq : !eq;
                    break;
                }
                r = ev_simple(o, (strcmp(op, ">") == 0 ||
                                  strcmp(op, "<") == 0 ||
                                  strcmp(op, ">=") == 0 ||
                                  strcmp(op, "<=") == 0) ? V_BOOL : V_NUM);
                if (strcmp(op, "+") == 0) r.num = to_number(&l) + to_number(&rr);
                else if (strcmp(op, "-") == 0) r.num = to_number(&l) - to_number(&rr);
                else if (strcmp(op, "*") == 0) r.num = to_number(&l) * to_number(&rr);
                else if (strcmp(op, "/") == 0)
                    r.num = to_number(&rr) == 0 ? 0 : to_number(&l) / to_number(&rr);
                else if (strcmp(op, "%") == 0)
                    r.num = to_number(&rr) == 0 ? 0 : fmod(to_number(&l), to_number(&rr));
                else if (strcmp(op, ">") == 0) r.boolean = to_number(&l) > to_number(&rr);
                else if (strcmp(op, "<") == 0) r.boolean = to_number(&l) < to_number(&rr);
                else if (strcmp(op, ">=") == 0) r.boolean = to_number(&l) >= to_number(&rr);
                else if (strcmp(op, "<=") == 0) r.boolean = to_number(&l) <= to_number(&rr);
            }
            break;
        }
        case E_TERNARY: {
            value_t c = eval_expr(ctx, e->a, 0);
            r = eval_expr(ctx, truthy(&c) ? e->b : e->c, value_pos);
            break;
        }
        case E_MEMBER: {
            value_t v = eval_expr(ctx, e->a, 0);
            r = member_of(o, ctx, &v, e->name ? e->name : "");
            break;
        }
        case E_INDEX: {
            value_t v = eval_expr(ctx, e->a, 0);
            value_t ix = eval_expr(ctx, e->b, 0);
            r = ev_simple(o, V_NULL);
            if (v.kind == V_ARR) {
                int i = (int)to_number(&ix);
                if (ix.kind == V_STR && ix.str &&
                    strcmp(ix.str, "length") == 0) {
                    r = ev_simple(o, V_NUM); r.num = v.len;
                } else if (i >= 0 && i < v.len)
                    r = value_copy_eval(o, &v.items[i]);
            } else if (v.kind == V_OBJ) {
                char *k = to_string(o, &ix);
                const value_t *f = obj_get(&v, k);
                if (f) r = value_copy_eval(o, f);
            } else if (v.kind == V_STR) {
                int i = (int)to_number(&ix);
                const char *s = v.str ? v.str : "";
                if (i >= 0 && s[i]) {
                    r = ev_simple(o, V_STR);
                    r.str = arena_strndup(&o->eval_arena, s + i, 1);
                }
            }
            break;
        }
        default:
            r = ev_simple(o, V_NULL);
            break;
    }
    ctx->depth--;
    return r;
}

static value_t eval_stmt_by_index(eval_ctx_t *ctx, int idx) {
    ouil_t *o = ctx->o;
    stmt_t *st = &o->stmts[idx];
    const char *save_stmt;
    value_t r;
    if (ctx->depth > 380) return ev_simple(o, V_NULL);
    if (!ctx->in_progress) {
        ctx->in_progress = (char *)arena_alloc(&o->eval_arena,
                                               (size_t)o->nstmts + 1);
        if (!ctx->in_progress) return ev_simple(o, V_NULL);
    }
    if (ctx->in_progress[idx]) return ev_simple(o, V_UNRESOLVED);
    ctx->in_progress[idx] = 1;
    save_stmt = ctx->stmt_name;
    ctx->stmt_name = st->name;
    if (st->kind == 2) {
        /* Query: no host tools in this client; result is its default */
        if (st->expr->nargs > 2) r = eval_expr(ctx, st->expr->args[2], 0);
        else r = ev_simple(o, V_NULL);
        if (r.kind == V_UNRESOLVED) r = ev_simple(o, V_NULL);
    } else if (st->kind == 3) {
        int i, status = 0;
        const char *sname = "idle";
        for (i = 0; i < o->nmuts; i++)
            if (strcmp(o->muts[i].name, st->name) == 0) status = o->muts[i].status;
        if (status == 1) sname = "success";
        else if (status == 2) sname = "error";
        r = ev_simple(o, V_OBJ);
        {
            value_t sv = ev_simple(o, V_STR);
            value_t nv = ev_simple(o, V_NULL);
            sv.str = arena_strdup(&o->eval_arena, sname);
            ev_obj_set(o, &r, "status", sv);
            ev_obj_set(o, &r, "data", nv);
            ev_obj_set(o, &r, "error", nv);
        }
    } else if (st->kind == 1) {
        state_entry_t *e = store_find(o, st->name, 1);
        if (e && e->has_value) r = value_copy_eval(o, &e->val);
        else if (e) r = value_copy_eval(o, &e->deflt);
        else r = ev_simple(o, V_NULL);
    } else {
        r = eval_expr(ctx, st->expr, 0);
    }
    ctx->stmt_name = save_stmt;
    ctx->in_progress[idx] = 0;
    return r;
}

/* State defaults (spec 5.1): evaluated in default mode, applied only
 * when the user has not produced a value; an incomplete default is
 * replaced when its completed statement arrives. */
static void init_state_defaults(ouil_t *o) {
    int i;
    for (i = 0; i < o->nstmts; i++) {
        stmt_t *st = &o->stmts[i];
        state_entry_t *e;
        eval_ctx_t ctx;
        value_t dv;
        int completed;
        if (st->kind != 1) continue;
        e = store_find(o, st->name, 1);
        if (!e) continue;
        memset(&ctx, 0, sizeof(ctx));
        ctx.o = o;
        ctx.default_mode = 1;
        ctx.stmt_name = st->name;
        dv = eval_expr(&ctx, st->expr, 0);
        if (dv.kind == V_UNRESOLVED) dv = ev_simple(o, V_NULL);
        /* keep the latest default for @Reset */
        value_free_tree(&e->deflt);
        e->deflt = value_copy_persistent(&dv);
        completed = st->completed || o->ended;
        if (!e->user_touched && !e->host_touched &&
            (!e->def_seen || (!e->def_completed && completed))) {
            value_free_tree(&e->val);
            e->val = value_copy_persistent(&dv);
            e->has_value = 1;
        }
        e->def_seen = 1;
        if (completed) e->def_completed = 1;
        (void)completed;
    }
}

/* ------------------------------------------------------------------ */
/* actions (spec section 6.3)                                          */

static void run_one_action(ouil_t *o, action_call_t *ac) {
    eval_ctx_t ctx;
    expr_t *node = ac->node;
    int i;
    char line[1024];
    memset(&ctx, 0, sizeof(ctx));
    ctx.o = o;
    for (i = 0; i < ac->env_len && i < 32; i++) {
        ctx.bind[i].name = ac->env_names[i];
        ctx.bind[i].val = &ac->env_vals[i];
    }
    ctx.nbind = ac->env_len < 32 ? ac->env_len : 32;

    if (strcmp(ac->name, "Set") == 0) {
        if (node->nargs >= 2 && node->args[0]->kind == E_REF &&
            node->args[0]->name && node->args[0]->name[0] == '$') {
            value_t v = eval_expr(&ctx, node->args[1], 0);
            store_set(o, node->args[0]->name, &v, 1, 0);
            snprintf(line, sizeof(line), "set\t%s", node->args[0]->name);
            push_event(o, line);
        }
        return;
    }
    if (strcmp(ac->name, "Reset") == 0) {
        for (i = 0; i < node->nargs; i++) {
            expr_t *a = node->args[i];
            if (a->kind == E_REF && a->name && a->name[0] == '$') {
                state_entry_t *e = store_find(o, a->name, 1);
                if (e) {
                    value_free_tree(&e->val);
                    e->val = value_copy_persistent(&e->deflt);
                    e->has_value = 1;
                }
                snprintf(line, sizeof(line), "reset\t%s", a->name);
                push_event(o, line);
            }
        }
        return;
    }
    if (strcmp(ac->name, "Run") == 0) {
        if (node->nargs >= 1 && node->args[0]->kind == E_REF &&
            node->args[0]->name) {
            const char *target = node->args[0]->name;
            stmt_t *st = find_stmt(o, target, NULL);
            if (st && st->kind == 3) {
                int j, found = 0;
                for (j = 0; j < o->nmuts; j++)
                    if (strcmp(o->muts[j].name, target) == 0) {
                        o->muts[j].status = 1; found = 1;
                    }
                if (!found && o->nmuts < 256) {
                    if (o->nmuts >= o->muts_cap) {
                        o->muts_cap = o->muts_cap ? o->muts_cap * 2 : 16;
                        o->muts = (mutation_rt_t *)realloc(o->muts,
                            (size_t)o->muts_cap * sizeof(mutation_rt_t));
                    }
                    if (o->muts) {
                        o->muts[o->nmuts].name = xstrdup(target);
                        o->muts[o->nmuts].status = 1;
                        o->nmuts++;
                    }
                }
            }
            snprintf(line, sizeof(line), "run\t%s", target);
            push_event(o, line);
        }
        return;
    }
    if (strcmp(ac->name, "ToAssistant") == 0) {
        char *msg = "";
        if (node->nargs >= 1) {
            value_t v = eval_expr(&ctx, node->args[0], 0);
            msg = to_string(o, &v);
        }
        if (node->nargs >= 2) {
            value_t v = eval_expr(&ctx, node->args[1], 0);
            char *cx = to_string(o, &v);
            snprintf(line, sizeof(line), "continue_conversation\t%s\t%s",
                     msg, cx);
        } else {
            snprintf(line, sizeof(line), "continue_conversation\t%s", msg);
        }
        push_event(o, line);
        return;
    }
    if (strcmp(ac->name, "OpenUrl") == 0) {
        char *url = "";
        if (node->nargs >= 1) {
            value_t v = eval_expr(&ctx, node->args[0], 0);
            url = to_string(o, &v);
        }
        snprintf(line, sizeof(line), "open_url\t%s", url);
        push_event(o, line);
        return;
    }
    /* custom action: host event with evaluated args */
    {
        size_t off;
        snprintf(line, sizeof(line), "custom\t%s", ac->name);
        off = strlen(line);
        for (i = 0; i < node->nargs && off < sizeof(line) - 64; i++) {
            value_t v = eval_expr(&ctx, node->args[i], 0);
            char *s = to_string(o, &v);
            off += (size_t)snprintf(line + off, sizeof(line) - off,
                                    "\t%s", s);
        }
        push_event(o, line);
    }
}

static void run_actions(ouil_t *o, const value_t *action) {
    int i;
    if (!action || action->kind != V_ACTION) return;
    for (i = 0; i < action->alen; i++)
        run_one_action(o, &action->actions[i]);
}

/* ------------------------------------------------------------------ */
/* entry (spec section 2.2) + evaluation entry for the renderer        */

static value_t eval_root_value(ouil_t *o, int *is_comp) {
    eval_ctx_t ctx;
    int i, idx = -1;
    stmt_t *root_stmt = find_stmt(o, "root", &idx);
    *is_comp = 0;
    memset(&ctx, 0, sizeof(ctx));
    ctx.o = o;
    ctx.stmt_name = "root";
    if (root_stmt && root_stmt->kind == 0) {
        value_t v = eval_stmt_by_index(&ctx, idx);
        if (v.kind == V_COMP) *is_comp = 1;
        return v;
    }
    /* fallback: first value statement calling the library root (Stack) */
    for (i = 0; i < o->nstmts; i++) {
        stmt_t *st = &o->stmts[i];
        if (st->kind != 0) continue;
        if (expr_is_call_named(st->expr, "Stack")) {
            value_t v = eval_stmt_by_index(&ctx, i);
            if (v.kind == V_COMP) *is_comp = 1;
            return v;
        }
    }
    return ev_simple(o, V_NULL);
}

/* ------------------------------------------------------------------ */
/* public API                                                          */

ouil_t *ouil_new(void) {
    ouil_t *o = (ouil_t *)calloc(1, sizeof(ouil_t));
    if (!o) return NULL;
    o->input = (char *)malloc(1024);
    if (o->input) o->input[0] = 0;
    snprintf(o->mode, sizeof(o->mode), "LIVE");
    o->focus = 0;
    return o;
}

void ouil_free(ouil_t *o) {
    int i;
    if (!o) return;
    free(o->input);
    arena_reset(&o->parse_arena);
    arena_reset(&o->eval_arena);
    /* o->stmts is parse-arena owned */
    for (i = 0; i < o->nstore; i++) {
        free(o->store[i].name);
        value_free_tree(&o->store[i].val);
        value_free_tree(&o->store[i].deflt);
    }
    free(o->store);
    for (i = 0; i < o->nmuts; i++) free(o->muts[i].name);
    free(o->muts);
    for (i = 0; i < o->nevents; i++) free(o->events[i]);
    for (i = 0; i < o->nerrors; i++) free(o->errors[i]);
    for (i = 0; i < o->ninter; i++) {
        free(o->inter[i].label);
        free(o->inter[i].bind);
    }
    free(o->inter);
    free(o);
}

void ouil_feed(ouil_t *o, const char *data, size_t len) {
    size_t room;
    if (!o || !data) return;
    if (o->ended) { /* chunks after the signal are a new stream */
        o->ended = 0;
        o->input_len = 0;
        if (o->input) o->input[0] = 0;
        o->oversized = 0;
    }
    room = OUIL_MAX_INPUT - o->input_len;
    if (len > room) {
        /* keep the retained prefix, report oversized, never crash */
        o->input = (char *)realloc(o->input, o->input_len + room + 1);
        if (o->input) {
            memcpy(o->input + o->input_len, data, room);
            o->input_len += room;
            o->input[o->input_len] = 0;
        }
        o->oversized = 1;
        reparse(o);
        diag(o, "oversized-input", "?", "input exceeds 1MiB cap; tail dropped");
        return;
    }
    o->input = (char *)realloc(o->input, o->input_len + len + 1);
    if (!o->input) { o->input_len = 0; return; }
    memcpy(o->input + o->input_len, data, len);
    o->input_len += len;
    o->input[o->input_len] = 0;
    reparse(o);
}

void ouil_end_stream(ouil_t *o) {
    if (!o) return;
    o->ended = 1;
    reparse(o);
}

int ouil_oversized(const ouil_t *o) { return o ? o->oversized : 0; }
int ouil_at_stream_end(const ouil_t *o) { return o ? o->ended : 0; }
size_t ouil_input_bytes(const ouil_t *o) { return o ? o->input_len : 0; }

void ouil_set_mode(ouil_t *o, const char *mode) {
    if (!o) return;
    snprintf(o->mode, sizeof(o->mode), "%s", mode ? mode : "LIVE");
}

void ouil_set_hud_mode(ouil_t *o, int hud) {
    if (!o) return;
    o->hud_mode = hud ? 1 : 0;
}

int ouil_hud_mode(const ouil_t *o) { return o ? o->hud_mode : 0; }

int ouil_event_count(const ouil_t *o) { return o ? o->nevents : 0; }
const char *ouil_event_line(const ouil_t *o, int index) {
    if (!o || index < 0 || index >= o->nevents) return NULL;
    return o->events[index];
}
const char *ouil_last_event(const ouil_t *o) {
    if (!o || o->nevents == 0) return NULL;
    return o->events[o->nevents - 1];
}

int ouil_error_count(const ouil_t *o) { return o ? o->nerrors : 0; }
const char *ouil_error_line(const ouil_t *o, int index) {
    if (!o || index < 0 || index >= o->nerrors) return NULL;
    return o->errors[index];
}

int ouil_state_get_string(const ouil_t *o, const char *name,
                          char *buf, size_t cap) {
    state_entry_t *e;
    e = store_find((ouil_t *)o, name, 0);
    if (!e || !buf || cap == 0) return 0;
    buf[0] = 0;
    if (!e->has_value) {
        value_t v = e->deflt;
        if (v.kind == V_STR && v.str) snprintf(buf, cap, "%s", v.str);
        else if (v.kind == V_NUM) num_to_string(v.num, buf, cap);
        return 1;
    }
    if (e->val.kind == V_STR && e->val.str) snprintf(buf, cap, "%s", e->val.str);
    else if (e->val.kind == V_NUM) num_to_string(e->val.num, buf, cap);
    else if (e->val.kind == V_BOOL) snprintf(buf, cap, "%s",
                                             e->val.boolean ? "true" : "false");
    return 1;
}

int ouil_state_kind(const ouil_t *o, const char *name) {
    state_entry_t *e = store_find((ouil_t *)o, name, 0);
    if (!e) return -1;
    return (int)(e->has_value ? e->val.kind : e->deflt.kind);
}

int ouil_state_count(const ouil_t *o) { return o ? o->nstore : 0; }

const char *ouil_state_name(const ouil_t *o, int index) {
    if (!o || index < 0 || index >= o->nstore) return NULL;
    return o->store[index].name;
}

int ouil_state_get_number(const ouil_t *o, const char *name, double *out) {
    state_entry_t *e = store_find((ouil_t *)o, name, 0);
    if (!e || !out) return 0;
    *out = to_number(e->has_value ? &e->val : &e->deflt);
    return 1;
}

/* Host setters (ouil.h): write one live $variable. The value is
 * copied persistently; the entry is marked host_touched so the
 * declared-default pass never clobbers it, while user_touched and
 * every unrelated entry are left exactly as they were. */
static void host_set_value(ouil_t *o, const char *name, value_t *v) {
    char buf[96];
    state_entry_t *e;
    if (!o || !name || !*name) return;
    if (name[0] != '$') {
        snprintf(buf, sizeof(buf), "$%s", name);
        name = buf;
    }
    store_set(o, name, v, 0, 0);
    e = store_find(o, name, 0);
    if (e) e->host_touched = 1;
}

void ouil_state_set_number(ouil_t *o, const char *name, double val) {
    value_t v;
    memset(&v, 0, sizeof(v));
    v.kind = V_NUM;
    v.num = val;
    host_set_value(o, name, &v);
}

void ouil_state_set_string(ouil_t *o, const char *name, const char *val) {
    value_t v;
    memset(&v, 0, sizeof(v));
    v.kind = V_STR;
    v.str = (char *)(val ? val : "");
    host_set_value(o, name, &v);
}

void ouil_state_set_bool(ouil_t *o, const char *name, int val) {
    value_t v;
    memset(&v, 0, sizeof(v));
    v.kind = V_BOOL;
    v.boolean = val ? 1 : 0;
    host_set_value(o, name, &v);
}

/* ------------------------------------------------------------------ */
/* interaction                                                         */

int ouil_interactive_count(const ouil_t *o) { return o ? o->ninter : 0; }

const char *ouil_interactive_label(const ouil_t *o, int index) {
    if (!o || index < 0 || index >= o->ninter) return "";
    return o->inter[index].label ? o->inter[index].label : "";
}

int ouil_focus_index(const ouil_t *o) { return o ? o->focus : 0; }

void ouil_clamp_focus(ouil_t *o) {
    if (!o) return;
    if (o->ninter == 0) { o->focus = 0; return; }
    if (o->focus < 0) o->focus = 0;
    if (o->focus >= o->ninter) o->focus = o->ninter - 1;
}

int ouil_hit(ouil_t *o, int x, int y) {
    int i;
    if (!o) return -1;
    for (i = 0; i < o->ninter; i++) {
        if (x >= o->inter[i].x0 && x < o->inter[i].x1 &&
            y >= o->inter[i].y0 && y < o->inter[i].y1)
            return i;
    }
    return -1;
}

static void cycle_select(ouil_t *o, int idx, int dir) {
    struct ouil_interactive *it = &o->inter[idx];
    int i, cur = -1, n;
    state_entry_t *e;
    value_t v;
    if (!it->bind || it->nsel == 0) return;
    e = store_find(o, it->bind, 1);
    if (e && e->has_value && e->val.kind == V_STR && e->val.str) {
        for (i = 0; i < it->nsel; i++)
            if (strcmp(it->sel_vals[i], e->val.str) == 0) cur = i;
    }
    n = it->nsel;
    cur = ((cur + dir) % n + n) % n;
    v = ev_simple(o, V_STR);
    v.str = arena_strdup(&o->eval_arena, it->sel_vals[cur]);
    store_set(o, it->bind, &v, 1, 0);
}

int ouil_activate(ouil_t *o, int index) {
    struct ouil_interactive *it;
    if (!o || index < 0 || index >= o->ninter) return 0;
    it = &o->inter[index];
    o->focus = index;
    if (it->kind == 1) {
        cycle_select(o, index, 1);
        return 1;
    }
    if (it->kind == 2) return 1;
    if (it->action.kind == V_ACTION && it->action.alen > 0) {
        run_actions(o, &it->action);
        return 1;
    }
    return 0;
}

void ouil_scroll(ouil_t *o, int lines) {
    if (!o) return;
    o->scroll += lines * 12;
    if (o->scroll < 0) o->scroll = 0;
}

int ouil_key(ouil_t *o, int key, int ch) {
    int n;
    if (!o) return 0;
    n = o->ninter;
    switch (key) {
        case OUIL_KEY_UP:
            if (n > 0) o->focus = ((o->focus - 1) % n + n) % n;
            return 1;
        case OUIL_KEY_DOWN:
            if (n > 0) o->focus = (o->focus + 1) % n;
            return 1;
        case OUIL_KEY_LEFT:
            if (n > 0 && o->inter[o->focus].kind == 1) {
                cycle_select(o, o->focus, -1);
                return 1;
            }
            ouil_scroll(o, -3);
            return 1;
        case OUIL_KEY_RIGHT:
            if (n > 0 && o->inter[o->focus].kind == 1) {
                cycle_select(o, o->focus, 1);
                return 1;
            }
            ouil_scroll(o, 3);
            return 1;
        case OUIL_KEY_ENTER:
            if (n > 0) return ouil_activate(o, o->focus);
            return 1;
        case OUIL_KEY_PGUP: ouil_scroll(o, -10); return 1;
        case OUIL_KEY_PGDN: ouil_scroll(o, 10); return 1;
        case OUIL_KEY_HOME: o->scroll = 0; return 1;
        case OUIL_KEY_END: o->scroll = 1 << 28; return 1;
        case OUIL_KEY_ESCAPE: return 1;
        case OUIL_KEY_BACKSPACE:
            if (n > 0 && o->inter[o->focus].kind == 2 &&
                o->inter[o->focus].bind) {
                struct ouil_interactive *it = &o->inter[o->focus];
                state_entry_t *e = store_find(o, it->bind, 1);
                if (e && e->has_value && e->val.kind == V_STR && e->val.str) {
                    value_t v = ev_simple(o, V_STR);
                    size_t L = strlen(e->val.str);
                    v.str = arena_strndup(&o->eval_arena, e->val.str,
                                          L ? L - 1 : 0);
                    store_set(o, it->bind, &v, 1, 0);
                }
                return 1;
            }
            return 0;
        case OUIL_KEY_CHAR:
            if (n > 0 && o->inter[o->focus].kind == 2 &&
                o->inter[o->focus].bind && ch >= 32 && ch < 127) {
                struct ouil_interactive *it = &o->inter[o->focus];
                state_entry_t *e = store_find(o, it->bind, 1);
                const char *cur = (e && e->has_value && e->val.kind == V_STR &&
                                   e->val.str) ? e->val.str : "";
                value_t v = ev_simple(o, V_STR);
                size_t L = strlen(cur);
                if (L < 120) {
                    v.str = (char *)arena_alloc(&o->eval_arena, L + 2);
                    if (v.str) {
                        strcpy(v.str, cur);
                        v.str[L] = (char)ch;
                        v.str[L + 1] = 0;
                        store_set(o, it->bind, &v, 1, 0);
                    }
                }
                return 1;
            }
            return 0;
        default:
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/* renderer-facing internals                                           */

const ouil_value_t *ouil_prepare_root(ouil_t *o, int *is_comp) {
    value_t v;
    ouil_value_t *impl;
    int i;
    if (!o) return NULL;
    arena_reset(&o->eval_arena);
    for (i = 0; i < o->ninter; i++) {
        free(o->inter[i].label);
        free(o->inter[i].bind);
    }
    o->ninter = 0;
    o->root_cache = NULL;
    init_state_defaults(o);
    v = eval_root_value(o, is_comp);
    o->root_is_comp = *is_comp;
    if (o->ended && o->nstmts > 0) {
        int has_root = find_stmt(o, "root", NULL) != NULL;
        if (!*is_comp) {
            if (has_root)
                diag(o, "no-root", "root", "root is not a component");
            else
                diag(o, "no-root", "?", "no root statement");
        } else if (!has_root) {
            diag(o, "no-root", "?", "no root statement; first Stack call is entry");
        }
    }
    impl = (ouil_value_t *)arena_alloc(&o->eval_arena, sizeof(ouil_value_t));
    if (impl) impl->v = v;
    o->root_cache = impl;
    o->frame++;
    return impl;
}

void ouil_register_interactive(ouil_t *o, int x0, int y0, int x1, int y1,
                               const char *label, const ouil_value_t *action,
                               int kind, const char *bind,
                               const ouil_value_t *sel_items) {
    struct ouil_interactive *it;
    if (!o) return;
    if (o->ninter >= o->inter_cap) {
        int nc = o->inter_cap ? o->inter_cap * 2 : 16;
        o->inter = (struct ouil_interactive *)realloc(o->inter,
            (size_t)nc * sizeof(struct ouil_interactive));
        if (!o->inter) return;
        o->inter_cap = nc;
    }
    it = &o->inter[o->ninter];
    memset(it, 0, sizeof(*it));
    it->x0 = x0; it->y0 = y0; it->x1 = x1; it->y1 = y1;
    it->label = xstrdup(label ? label : "");
    it->kind = kind;
    it->bind = bind ? xstrdup(bind) : NULL;
    if (action) it->action = action->v;
    else it->action.kind = V_NULL;
    it->nsel = 0;
    if (sel_items && sel_items->v.kind == V_ARR) {
        int i, n = sel_items->v.len;
        it->sel_vals = (char **)arena_alloc(&o->eval_arena,
            (size_t)(n > 0 ? n : 1) * sizeof(char *));
        it->sel_labels = (char **)arena_alloc(&o->eval_arena,
            (size_t)(n > 0 ? n : 1) * sizeof(char *));
        for (i = 0; i < n; i++) {
            const value_t *item = &sel_items->v.items[i];
            if (item->kind == V_COMP) {
                const value_t *vv = obj_get(item, "value");
                const value_t *lv = obj_get(item, "label");
                it->sel_vals[it->nsel] = vv ? to_string(o, vv) : "";
                it->sel_labels[it->nsel] = lv ? to_string(o, lv) : "";
                it->nsel++;
            }
        }
    }
    o->ninter++;
}

int ouil_scroll_y(const ouil_t *o) { return o ? o->scroll : 0; }
void ouil_set_scroll_y(ouil_t *o, int y) { if (o) o->scroll = y < 0 ? 0 : y; }
int ouil_frame_counter(const ouil_t *o) { return o ? o->frame : 0; }

const char *ouil_mode_str(const ouil_t *o) { return o ? o->mode : "LIVE"; }

int ouil_focus_rect(const ouil_t *o, int *x0, int *y0, int *x1, int *y1) {
    if (!o || o->ninter == 0 || o->focus < 0 || o->focus >= o->ninter)
        return 0;
    if (x0) *x0 = o->inter[o->focus].x0;
    if (y0) *y0 = o->inter[o->focus].y0;
    if (x1) *x1 = o->inter[o->focus].x1;
    if (y1) *y1 = o->inter[o->focus].y1;
    return 1;
}

int ouil_focused_kind(const ouil_t *o) {
    if (!o || o->ninter == 0 || o->focus < 0 || o->focus >= o->ninter)
        return -1;
    return o->inter[o->focus].kind;
}

const char *ouil_focused_bind(const ouil_t *o) {
    if (!o || o->ninter == 0 || o->focus < 0 || o->focus >= o->ninter)
        return NULL;
    return o->inter[o->focus].bind;
}

int ouil_value_kind(const ouil_value_t *v) { return v ? (int)v->v.kind : 0; }
const char *ouil_value_str(const ouil_value_t *v) {
    return (v && v->v.str) ? v->v.str : "";
}
double ouil_value_num(const ouil_value_t *v) { return v ? v->v.num : 0; }
int ouil_value_bool(const ouil_value_t *v) { return v ? v->v.boolean : 0; }
const char *ouil_value_comp(const ouil_value_t *v) {
    return (v && v->v.comp) ? v->v.comp : "";
}
int ouil_value_len(const ouil_value_t *v) {
    return (v && v->v.kind == V_ARR) ? v->v.len : 0;
}
const ouil_value_t *ouil_value_item(const ouil_value_t *v, int i) {
    if (!v || v->v.kind != V_ARR || i < 0 || i >= v->v.len) return NULL;
    return (const ouil_value_t *)&v->v.items[i];
}
int ouil_value_olen(const ouil_value_t *v) {
    return (v && (v->v.kind == V_OBJ || v->v.kind == V_COMP)) ? v->v.olen : 0;
}
const char *ouil_value_key(const ouil_value_t *v, int i) {
    if (!v || i < 0 || i >= v->v.olen) return "";
    return v->v.keys[i] ? v->v.keys[i] : "";
}
const ouil_value_t *ouil_value_get(const ouil_value_t *v, const char *key) {
    const value_t *f;
    if (!v) return NULL;
    f = obj_get(&v->v, key);
    return (const ouil_value_t *)f;
}
char *ouil_value_tostring(ouil_t *o, const ouil_value_t *v) {
    return to_string(o, v ? &v->v : NULL);
}

/* ------------------------------------------------------------------ */
/* debug tree dump (tests)                                             */

static ouil_t *dump_o;
static void dump_into(const value_t *v, char *buf, size_t cap, size_t *off) {
    char tmp[64];
    int i;
    if (*off >= cap) return;
    switch (v->kind) {
        case V_NULL: case V_UNRESOLVED:
            *off += (size_t)snprintf(buf + *off, cap - *off, "null");
            break;
        case V_BOOL:
            *off += (size_t)snprintf(buf + *off, cap - *off, "%s",
                                     v->boolean ? "true" : "false");
            break;
        case V_NUM:
            num_to_string(v->num, tmp, sizeof(tmp));
            *off += (size_t)snprintf(buf + *off, cap - *off, "%s", tmp);
            break;
        case V_STR: {
            size_t n = 0;
            const char *s = v->str ? v->str : "";
            *off += (size_t)snprintf(buf + *off, cap - *off, "\"");
            for (; s[n] && *off + 2 < cap; n++) {
                char c = s[n];
                if (c == '"' || c == '\\') {
                    buf[(*off)++] = '\\'; buf[*off] = 0;
                }
                if (c == '\n') { memcpy(buf + *off, "\\n", 2); *off += 2; }
                else if (c == '\t') { memcpy(buf + *off, "\\t", 2); *off += 2; }
                else buf[(*off)++] = c;
                buf[*off] = 0;
            }
            if (*off < cap)
                *off += (size_t)snprintf(buf + *off, cap - *off, "\"");
            break;
        }
        case V_ARR:
            *off += (size_t)snprintf(buf + *off, cap - *off, "[");
            for (i = 0; i < v->len; i++) {
                if (i) *off += (size_t)snprintf(buf + *off, cap - *off, ",");
                dump_into(&v->items[i], buf, cap, off);
            }
            if (*off < cap)
                *off += (size_t)snprintf(buf + *off, cap - *off, "]");
            break;
        case V_OBJ:
            *off += (size_t)snprintf(buf + *off, cap - *off, "{");
            for (i = 0; i < v->olen; i++) {
                value_t ks;
                if (i) *off += (size_t)snprintf(buf + *off, cap - *off, ",");
                memset(&ks, 0, sizeof(ks));
                ks.kind = V_STR; ks.str = v->keys[i];
                dump_into(&ks, buf, cap, off);
                if (*off < cap)
                    *off += (size_t)snprintf(buf + *off, cap - *off, ":");
                dump_into(&v->vals[i], buf, cap, off);
            }
            if (*off < cap)
                *off += (size_t)snprintf(buf + *off, cap - *off, "}");
            break;
        case V_COMP: {
            const value_t *bindv = obj_get(v, "\x01bind");
            *off += (size_t)snprintf(buf + *off, cap - *off, "%s(",
                                     v->comp ? v->comp : "?");
            for (i = 0; i < v->olen; i++) {
                if (((unsigned char)v->keys[i][0]) < 32) continue;
                if (i) *off += (size_t)snprintf(buf + *off, cap - *off, ",");
                *off += (size_t)snprintf(buf + *off, cap - *off, "%s=",
                                         v->keys[i]);
                if (bindv && strcmp(v->keys[i], "value") == 0) {
                    *off += (size_t)snprintf(buf + *off, cap - *off,
                        "{\"$binding\":\"%s\"}",
                        bindv->str ? bindv->str : "");
                } else {
                    dump_into(&v->vals[i], buf, cap, off);
                }
            }
            if (*off < cap)
                *off += (size_t)snprintf(buf + *off, cap - *off, ")");
            break;
        }
        case V_ACTION: {
            int ai;
            *off += (size_t)snprintf(buf + *off, cap - *off, "Action[");
            for (ai = 0; ai < v->alen; ai++) {
                action_call_t *ac = &v->actions[ai];
                int aj;
                if (ai) *off += (size_t)snprintf(buf + *off, cap - *off, ",");
                *off += (size_t)snprintf(buf + *off, cap - *off, "%s(",
                                         ac->name);
                for (aj = 0; aj < ac->node->nargs; aj++) {
                    expr_t *arg = ac->node->args[aj];
                    if (aj) *off += (size_t)snprintf(buf + *off, cap - *off, ",");
                    if (arg->kind == E_REF) {
                        *off += (size_t)snprintf(buf + *off, cap - *off,
                            "\"%s\"", arg->name ? arg->name : "");
                    } else {
                        /* evaluated in the captured @Each environment */
                        ouil_t *oo = dump_o;
                        eval_ctx_t dctx;
                        value_t av;
                        memset(&dctx, 0, sizeof(dctx));
                        dctx.o = oo;
                        for (int ei = 0; ei < ac->env_len && ei < 32; ei++) {
                            dctx.bind[ei].name = ac->env_names[ei];
                            dctx.bind[ei].val = &ac->env_vals[ei];
                        }
                        dctx.nbind = ac->env_len < 32 ? ac->env_len : 32;
                        av = eval_expr(&dctx, arg, 0);
                        dump_into(&av, buf, cap, off);
                    }
                }
                if (*off < cap)
                    *off += (size_t)snprintf(buf + *off, cap - *off, ")");
            }
            if (*off < cap)
                *off += (size_t)snprintf(buf + *off, cap - *off, "]");
            break;
        }
    }
}

int ouil_dump_tree(ouil_t *o, char *buf, size_t cap) {
    int is_comp = 0;
    const ouil_value_t *root;
    size_t off = 0;
    if (!o || !buf || cap == 0) return 0;
    buf[0] = 0;
    dump_o = o;
    root = ouil_prepare_root(o, &is_comp);
    if (root && is_comp) dump_into(&root->v, buf, cap, &off);
    else if (root) {
        if (cap > 4) { memcpy(buf, "null", 5); off = 4; }
    }
    return (int)off;
}

/* ------------------------------------------------------------------ */
/* incremental editing merge (spec section 7)                          */

typedef struct {
    char *name;        /* statement name */
    char *text;        /* raw statement source (prepared text slice) */
    int is_state;
    int is_null;       /* name = null (deletes in a patch) */
    int *refs;         /* referenced statement names are resolved by
                          scanning token idents directly at GC time */
    token_t *toks;
    int tok_start, tok_end;
} merge_stmt_t;

static int collect_stmts(const char *prepared, merge_stmt_t **out) {
    arena_t ar;
    token_t *toks;
    int ntok = 0, nrange, i, n = 0, cap = 0;
    range_t *ranges;
    memset(&ar, 0, sizeof(ar));
    toks = lex_all(&ar, prepared, &ntok);
    ranges = (range_t *)calloc(OUIL_MAX_RANGES, sizeof(range_t));
    nrange = split_statements(toks, ntok, 1, ranges, OUIL_MAX_RANGES);
    *out = NULL;
    for (i = 0; i < nrange; i++) {
        parser_t p;
        token_t *head;
        merge_stmt_t ms;
        memset(&p, 0, sizeof(p));
        p.toks = toks; p.n = ntok; p.ar = &ar; p.pos = ranges[i].start;
        p.in_stmt = 1;
        head = pk(&p);
        if (head->kind != T_IDENT || head->text[0] == '@') continue;
        memset(&ms, 0, sizeof(ms));
        ms.name = xstrdup(head->text);
        ms.is_state = (head->text[0] == '$');
        p.pos++;
        if (!is_op(pk(&p), "=")) { free(ms.name); continue; }
        p.pos++;
        ms.is_null = (pk(&p)->kind == T_IDENT &&
                      strcmp(pk(&p)->text, "null") == 0 &&
                      (pk_at(&p, 1)->kind == T_NL ||
                       pk_at(&p, 1)->kind == T_EOF));
        ms.toks = toks;
        ms.tok_start = ranges[i].start;
        ms.tok_end = ranges[i].end;
        {
            int s0 = toks[ranges[i].start].pos;
            int e0 = toks[ranges[i].end - 1].end;
            ms.text = xstrndup(prepared + s0, (size_t)(e0 - s0));
        }
        if (n >= cap) {
            cap = cap ? cap * 2 : 16;
            *out = (merge_stmt_t *)realloc(*out, (size_t)cap * sizeof(merge_stmt_t));
        }
        (*out)[n++] = ms;
    }
    free(ranges);
    arena_reset(&ar);
    /* NOTE: token texts were arena-owned and are now freed; names and
     * texts above are private copies. GC below rescans by keeping a
     * private token copy per statement instead: see merge_gc_scan. */
    (void)toks;
    return n;
}

static int stmt_refs_name(merge_stmt_t *ms, const char *prepared,
                          const char *name) {
    /* rescan the statement's own prepared slice for an identifier
     * token equal to name (strings/comments already excluded by the
     * lexer in collect_stmts' counterpart: here we rescan raw text
     * with a fresh lexer over the slice, skipping the LHS token) */
    arena_t ar;
    token_t *toks;
    int ntok = 0, i, found = 0;
    memset(&ar, 0, sizeof(ar));
    toks = lex_all(&ar, ms->text, &ntok);
    for (i = 1; i < ntok; i++) { /* skip LHS name token */
        if (toks[i].kind == T_IDENT && strcmp(toks[i].text, name) == 0) {
            found = 1;
            break;
        }
    }
    arena_reset(&ar);
    free(toks);
    (void)prepared;
    return found;
}

void ouil_merge_patch(ouil_t *o, const char *patch, size_t len) {
    char *base_prep, *patch_prep;
    merge_stmt_t *base = NULL, *pat = NULL;
    int nbase, npat, i, j;
    sbuf_t merged = {0};
    if (!o || !patch) return;
    base_prep = prepare_text(o->input ? o->input : "", o->input_len);
    patch_prep = prepare_text(patch, len);
    nbase = collect_stmts(base_prep, &base);
    npat = collect_stmts(patch_prep, &pat);

    /* start from base (later base duplicates win by replacement) */
    for (i = 0; i < nbase; i++) {
        merge_stmt_t *m = &base[i];
        int dup = -1;
        for (j = 0; j < i; j++)
            if (strcmp(base[j].name, m->name) == 0) dup = j;
        if (dup >= 0) {
            free(base[dup].text);
            base[dup].text = m->text; m->text = NULL;
            base[dup].is_state = m->is_state;
            base[dup].is_null = 0;
        }
    }
    /* apply patch */
    for (i = 0; i < npat; i++) {
        merge_stmt_t *m = &pat[i];
        int at = -1;
        for (j = 0; j < nbase; j++)
            if (base[j].text && strcmp(base[j].name, m->name) == 0) at = j;
        if (m->is_null) {
            if (at >= 0) { free(base[at].text); base[at].text = NULL; }
            continue;
        }
        if (at >= 0) {
            free(base[at].text);
            base[at].text = m->text; m->text = NULL;
            base[at].is_state = m->is_state;
        } else {
            /* append as a new base entry */
            base = (merge_stmt_t *)realloc(base,
                (size_t)(nbase + 1) * sizeof(merge_stmt_t));
            base[nbase] = *m;
            memset(m, 0, sizeof(*m));
            nbase++;
        }
    }

    /* garbage-collect statements root cannot reach, when a root
     * statement exists (spec section 7); state declarations stay */
    {
        int has_root = 0, changed = 1;
        char *keep = (char *)calloc((size_t)(nbase > 0 ? nbase : 1), 1);
        for (i = 0; i < nbase; i++)
            if (base[i].text && strcmp(base[i].name, "root") == 0)
                has_root = 1;
        if (has_root) {
            for (i = 0; i < nbase; i++)
                if (base[i].text &&
                    (base[i].is_state ||
                     strcmp(base[i].name, "root") == 0))
                    keep[i] = 1;
            while (changed) {
                changed = 0;
                for (i = 0; i < nbase; i++) {
                    if (!base[i].text || !keep[i]) continue;
                    for (j = 0; j < nbase; j++) {
                        if (!base[j].text || keep[j]) continue;
                        if (stmt_refs_name(&base[i], base_prep,
                                           base[j].name)) {
                            keep[j] = 1;
                            changed = 1;
                        }
                    }
                }
            }
            for (i = 0; i < nbase; i++)
                if (base[i].text && !keep[i]) {
                    free(base[i].text);
                    base[i].text = NULL;
                }
        }
        free(keep);
    }

    for (i = 0; i < nbase; i++) {
        if (base[i].text) {
            sb_puts(&merged, base[i].text);
            sb_putc(&merged, '\n');
        }
        free(base[i].name);
        free(base[i].text);
    }
    free(base);
    for (i = 0; i < npat; i++) {
        free(pat[i].name);
        free(pat[i].text);
    }
    free(pat);
    free(base_prep);
    free(patch_prep);

    free(o->input);
    o->input = merged.buf ? merged.buf : xstrdup("");
    o->input_len = strlen(o->input);
    o->oversized = o->input_len >= OUIL_MAX_INPUT;
    o->ended = 1;
    reparse(o);
}











int ouil_register_fn(ouil_t *o, const char *name,
                     int nparams, const int *param_types, int required_count,
                     ouil_custom_fn_t cb, void *ud) {
    struct ouil_custom_fn *fn;
    int i;
    if (!o || !name || !name[0] || !cb) return -1;
    if (nparams < 0 || nparams > 8 || required_count < 0 || required_count > nparams) return -1;
    for (i = 0; i < o->ncustom_fns; i++) {
        if (strcmp(o->custom_fns[i].name, name) == 0) {
            fn = &o->custom_fns[i];
            goto fill;
        }
    }
    if (o->ncustom_fns >= 16) return -1;
    fn = &o->custom_fns[o->ncustom_fns++];
fill:
    snprintf(fn->name, sizeof(fn->name), "%s", name);
    fn->nparams = nparams;
    fn->required_count = required_count;
    for (i = 0; i < nparams; i++)
        fn->param_types[i] = param_types ? param_types[i] : OUIL_T_ANY;
    fn->cb = cb;
    fn->ud = ud;
    return 0;
}
