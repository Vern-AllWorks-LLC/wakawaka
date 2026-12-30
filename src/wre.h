/* wre.h — small backtracking regex engine for WakaWaka (Python `re` subset).
 * Plain C99, no global mutable state: a compiled wre may be shared between
 * threads. Subjects and patterns are UTF-8; offsets are byte offsets. */
#ifndef WAKA_WRE_H
#define WAKA_WRE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wre wre;

/* WRE_VERBOSE is an extension (same as Python re.X / inline (?x)). */
enum { WRE_ICASE = 1, WRE_MULTILINE = 2, WRE_DOTALL = 4, WRE_VERBOSE = 8 };

/* Compile. On error returns NULL and sets *err to a malloc'd message
 * (caller frees). err may be NULL. */
wre *wre_compile(const char *pat, size_t len, int flags, char **err);
void wre_free(wre *re);
/* number of capture groups (not counting group 0) */
int  wre_ngroups(const wre *re);
/* named group (?P<name>..) or (?<name>..) -> index, -1 if none */
int  wre_group_index(const wre *re, const char *name);
/* Try to match starting at byte offset `start`.
 * mode 0 = search (scan forward from start), 1 = anchored match at start
 * (like re.match), 2 = fullmatch (must consume to end).
 * caps must have room for 2*(ngroups+1) entries; filled with byte offsets,
 * -1 for unmatched groups.
 * Returns 1 on match, 0 on no match, -1 if the backtracking step limit was
 * exceeded (or memory ran out). */
int  wre_exec(const wre *re, const char *s, size_t len, size_t start, int mode,
              ptrdiff_t *caps);

#ifdef __cplusplus
}
#endif

#endif
