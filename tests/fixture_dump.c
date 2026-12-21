/* fixture_dump.c -- stdin -> evaluated tree dump for conformance runs.
 * Modes: batch (whole stdin), --chunks (uint32le framed chunks),
 * --merge PATCHFILE (stdin is base program, then merge patch file). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ouil.h"
#include <ctype.h>

static int fn_upper(int argc, const char *const *argv,
                    char *out_buf, size_t out_cap, void *ud) {
    size_t i = 0;
    const char *s = (argc > 0 && argv[0]) ? argv[0] : "";
    (void)ud;
    while (s[i] && i + 1 < out_cap) {
        out_buf[i] = (char)toupper((unsigned char)s[i]);
        i++;
    }
    out_buf[i] = 0;
    return 1;
}


static char *read_all(FILE *f, size_t *out_len) {
    size_t cap = 65536, len = 0;
    char *buf = (char *)malloc(cap);
    size_t r;
    if (!buf) { *out_len = 0; return NULL; }
    while ((r = fread(buf + len, 1, cap - len, f)) > 0) {
        len += r;
        if (len == cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
    }
    *out_len = len;
    return buf;
}

int main(int argc, char **argv) {
    ouil_t *o = ouil_new();
    static char tree[262144];
    int i;
    if (!o) return 2;
    { int pt[1] = { OUIL_T_STR }; ouil_register_fn(o, "Upper", 1, pt, 1, fn_upper, NULL); }
    if (argc > 1 && strcmp(argv[1], "--chunks") == 0) {
        unsigned char hdr[4];
        while (fread(hdr, 1, 4, stdin) == 4) {
            unsigned len = hdr[0] | (hdr[1] << 8) | (hdr[2] << 16) |
                           ((unsigned)hdr[3] << 24);
            char *chunk = (char *)malloc(len ? len : 1);
            if (len && fread(chunk, 1, len, stdin) != len) { free(chunk); break; }
            ouil_feed(o, chunk, len);
            free(chunk);
        }
        ouil_end_stream(o);
    } else if (argc > 2 && strcmp(argv[1], "--merge") == 0) {
        size_t len, plen;
        char *base = read_all(stdin, &len);
        FILE *pf = fopen(argv[2], "rb");
        char *patch = pf ? read_all(pf, &plen) : NULL;
        if (pf) fclose(pf);
        ouil_feed(o, base, len);
        ouil_end_stream(o);
        if (patch) ouil_merge_patch(o, patch, plen);
        free(base); free(patch);
    } else {
        size_t len;
        char *all = read_all(stdin, &len);
        ouil_feed(o, all, len);
        ouil_end_stream(o);
        free(all);
    }
    ouil_dump_tree(o, tree, sizeof(tree));
    printf("TREE %s\n", tree);
    for (i = 0; i < ouil_error_count(o); i++)
        printf("ERR %s\n", ouil_error_line(o, i));
    for (i = 0; i < ouil_state_count(o); i++) {
        const char *name = ouil_state_name(o, i);
        char val[4096];
        val[0] = 0;
        if (name) ouil_state_get_string(o, name, val, sizeof(val));
        printf("STATE %s\t%d\t%s\n", name ? name : "?", name ? ouil_state_kind(o, name) : -1, val);
    }
    ouil_free(o);
    return 0;
}
