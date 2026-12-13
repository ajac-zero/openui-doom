/*
 * ouil_internal.h -- shared declarations between ouil.c (parser /
 * evaluator) and ouil_render.c (layout / framebuffer painter).
 * Not a public API; hosts use ouil.h only.
 */
#ifndef OUIL_INTERNAL_H
#define OUIL_INTERNAL_H

#include "ouil.h"
#include <stddef.h>

/* arena (defined in ouil.c) */
typedef struct blk blk_t;
struct blk { blk_t *next; };
typedef struct {
    blk_t *head;
    size_t used, cap;
} arena_t;

/* values */
typedef enum {
    V_NULL = 0, V_BOOL, V_NUM, V_STR, V_ARR, V_OBJ, V_COMP, V_ACTION,
    V_UNRESOLVED
} vkind_t;

typedef struct value value_t;
typedef struct action_call action_call_t;
typedef struct expr expr_t;

struct action_call {
    char *name;
    expr_t *node;
    char **env_names;
    value_t *env_vals;
    int env_len;
};

struct value {
    vkind_t kind;
    int boolean;
    double num;
    char *str;
    value_t *items; int len, cap;
    char **keys; value_t *vals; int olen, ocap;
    char *comp;
    action_call_t *actions; int alen, acap;
};

/* opaque view of a value_t for the renderer (first member layout) */
typedef struct ouil_value ouil_value_t;
struct ouil_value { value_t v; };

/* kind codes mirror vkind_t */
int ouil_value_kind(const ouil_value_t *v);
const char *ouil_value_str(const ouil_value_t *v);      /* V_STR or "" */
double ouil_value_num(const ouil_value_t *v);
int ouil_value_bool(const ouil_value_t *v);
const char *ouil_value_comp(const ouil_value_t *v);     /* component type */
int ouil_value_len(const ouil_value_t *v);              /* array length */
const ouil_value_t *ouil_value_item(const ouil_value_t *v, int i);
int ouil_value_olen(const ouil_value_t *v);
const char *ouil_value_key(const ouil_value_t *v, int i);
const ouil_value_t *ouil_value_get(const ouil_value_t *v, const char *key);
char *ouil_value_tostring(ouil_t *o, const ouil_value_t *v);

/* render preparation: resets the eval arena, clears the interactive
 * registry, applies state defaults, evaluates the entry component.
 * Returns the root value (valid until the next prepare). */
const ouil_value_t *ouil_prepare_root(ouil_t *o, int *is_comp);

/* interactive registration (renderer -> core) */
void ouil_register_interactive(ouil_t *o, int x0, int y0, int x1, int y1,
                               const char *label, const ouil_value_t *action,
                               int kind, const char *bind,
                               const ouil_value_t *sel_items);
int ouil_scroll_y(const ouil_t *o);
void ouil_set_scroll_y(ouil_t *o, int y);
int ouil_frame_counter(const ouil_t *o);
void ouil_clamp_focus(ouil_t *o);
int ouil_focused_kind(const ouil_t *o);   /* -1 none, 0/1/2 as in ouil.c */
const char *ouil_mode_str(const ouil_t *o);
int ouil_focus_rect(const ouil_t *o, int *x0, int *y0, int *x1, int *y1);
const char *ouil_focused_bind(const ouil_t *o);

#endif
