/*
 * wyaml - small, self-contained YAML 1.1 reader/writer for WakaWaka.
 *
 * Behaves like PyYAML's yaml.safe_load / yaml.safe_load_all for parsing and
 * yaml.dump(v, default_flow_style=False, allow_unicode=True) for emitting.
 * Plain C99, no dependencies, no global mutable state (thread-safe).
 */
#ifndef WYAML_H
#define WYAML_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { WY_NULL, WY_BOOL, WY_INT, WY_FLOAT, WY_STR, WY_SEQ, WY_MAP } wy_type;

typedef struct wy_node {
    wy_type type;
    int b;                 /* WY_BOOL */
    long long i;           /* WY_INT */
    double f;              /* WY_FLOAT */
    char *s; size_t slen;  /* WY_STR (NUL-terminated too) */
    size_t n;              /* WY_SEQ / WY_MAP item count */
    struct wy_node **items;/* WY_SEQ items, or WY_MAP values */
    struct wy_node **keys; /* WY_MAP keys (scalars normally; any node allowed) */
} wy_node;

/* Parse. If all_docs != 0 returns a WY_SEQ of every document (like safe_load_all),
   else the single document (like safe_load; empty input -> WY_NULL, more than one
   document is an error exactly as in PyYAML).
   On error returns NULL and sets *err (if err != NULL) to a malloc'd message
   including line/column (caller frees). */
wy_node *wy_parse(const char *text, size_t len, int all_docs, char **err);

/* Emit block-style YAML like yaml.dump(v, default_flow_style=False, allow_unicode=True).
   Returns malloc'd NUL-terminated text (NULL on out-of-memory), *outlen set if non-NULL. */
char *wy_emit(const wy_node *node, size_t *outlen);

/* Free a tree (NULL is allowed). */
void wy_free(wy_node *node);

/* Helpers for building trees. wy_new/wy_new_str return NULL on out-of-memory. */
wy_node *wy_new(wy_type t);
wy_node *wy_new_str(const char *s, size_t len);
/* Appends; the container takes ownership of item (freed on out-of-memory). */
void wy_seq_push(wy_node *seq, wy_node *item);
/* Appends the pair without a duplicate check (the emitter writes every pair);
   the map takes ownership of key and val (freed on out-of-memory). */
void wy_map_put(wy_node *map, wy_node *key, wy_node *val);

#ifdef __cplusplus
}
#endif

#endif /* WYAML_H */
