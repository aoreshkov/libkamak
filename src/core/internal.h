/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Internal helpers shared by libkamak sources. Not installed. Every symbol here
 * uses the kamak__ prefix and has hidden visibility.
 *
 * This header must stay freestanding-clean: no OS or stdio headers.
 */
#ifndef KAMAK_INTERNAL_H
#define KAMAK_INTERNAL_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "kamak/core.h"

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32) && !defined(__CYGWIN__)
#  define KAMAK__HIDDEN __attribute__((visibility("hidden")))
#else
#  define KAMAK__HIDDEN /* PE/COFF: symbols are not exported without dllexport */
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define KAMAK__LIKELY(x) __builtin_expect(!!(x), 1)
#  define KAMAK__UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#  define KAMAK__LIKELY(x) (x)
#  define KAMAK__UNLIKELY(x) (x)
#endif

/* MSVC's C mode has no max_align_t; double has its strictest fundamental alignment. */
#if defined(_MSC_VER) && !defined(__clang__)
typedef double kamak__max_align_t;
#else
typedef max_align_t kamak__max_align_t;
#endif

#define KAMAK__ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Internal invariant check. Traps in debug builds; compiled out with NDEBUG. */
#ifdef NDEBUG
#  define KAMAK__ASSERT(cond) ((void)0)
#elif defined(__GNUC__) || defined(__clang__)
#  define KAMAK__ASSERT(cond) ((cond) ? (void)0 : __builtin_trap())
#elif defined(_MSC_VER)
#  define KAMAK__ASSERT(cond) ((cond) ? (void)0 : __debugbreak())
#else
#  define KAMAK__ASSERT(cond) ((void)0)
#endif

/* Propagates a non-OK status. */
#define KAMAK__TRY(expr)                                                                           \
    do {                                                                                           \
        kamak_status kamak__try_status_ = (expr);                                                  \
        if (kamak__try_status_ != KAMAK_OK) {                                                      \
            return kamak__try_status_;                                                             \
        }                                                                                          \
    } while (0)

/* ---- Checked size arithmetic. Each returns true on overflow. ---- */

#if defined(__has_include)
#  if __has_include(<stdckdint.h>) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#    include <stdckdint.h>
#    define KAMAK__HAVE_STDCKDINT 1
#  endif
#endif

static inline bool kamak__add_overflow(size_t a, size_t b, size_t *r)
{
#if defined(KAMAK__HAVE_STDCKDINT)
    return ckd_add(r, a, b);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, r);
#else
    *r = a + b;
    return *r < a;
#endif
}

static inline bool kamak__mul_overflow(size_t a, size_t b, size_t *r)
{
#if defined(KAMAK__HAVE_STDCKDINT)
    return ckd_mul(r, a, b);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, r);
#else
    if (a != 0 && b > SIZE_MAX / a) {
        return true;
    }
    *r = a * b;
    return false;
#endif
}

/* ---- Allocation through an kamak_allocator (NULL means the default). ---- */

static inline const kamak_allocator *kamak__alloc_or_default(const kamak_allocator *a)
{
    return a != NULL ? a : kamak_allocator_default();
}

/* Returns NULL for size 0, like a failed allocation, so callers handle one case. */
static inline void *kamak__malloc(const kamak_allocator *a, size_t size)
{
    if (size == 0) {
        return NULL;
    }
    a = kamak__alloc_or_default(a);
    return a->alloc_fn(a->ctx, size);
}

static inline void *kamak__calloc(const kamak_allocator *a, size_t count, size_t size)
{
    size_t total;
    if (kamak__mul_overflow(count, size, &total)) {
        return NULL;
    }
    void *p = kamak__malloc(a, total);
    if (p != NULL) {
        memset(p, 0, total);
    }
    return p;
}

/* @p count elements of @p size bytes, uninitialized; NULL if the size overflows. */
static inline void *kamak__malloc_n(const kamak_allocator *a, size_t count, size_t size)
{
    size_t total;
    return kamak__mul_overflow(count, size, &total) ? NULL : kamak__malloc(a, total);
}

/* @p len bytes and a terminating NUL; NULL if the size overflows. */
static inline char *kamak__malloc_str(const kamak_allocator *a, size_t len)
{
    size_t total;
    return kamak__add_overflow(len, 1, &total) ? NULL : (char *)kamak__malloc(a, total);
}

/*
 * A bump allocator. Allocations are released all at once by kamak__arena_reset()
 * or kamak__arena_destroy(). Not thread-safe.
 */
typedef struct kamak__arena kamak__arena;

/*
 * Creates an arena.
 *
 * @param alloc      Backing allocator (NULL for the default). Must outlive the arena.
 * @param block_size Preferred size of each backing block; 0 selects 4 KiB.
 * @param max_bytes  Cap on the total size of the backing blocks, with their
 *                   headers; 0 means unlimited. Allocations beyond the cap
 *                   fail. The arena object itself, a few dozen bytes that also
 *                   come from @p alloc, is not counted.
 * @param out        Receives the arena.
 */
KAMAK_NODISCARD KAMAK__HIDDEN kamak_status kamak__arena_create(const kamak_allocator *alloc,
                                                               size_t block_size, size_t max_bytes,
                                                               kamak__arena **out);

/* Destroys @p arena and every allocation made from it. */
KAMAK__HIDDEN void kamak__arena_destroy(kamak__arena *arena);

/*
 * Allocates @p size bytes aligned to @p align: a power of two no greater than
 * `alignof(max_align_t)`, or 0 for that maximum. Returns NULL on exhaustion, on
 * overflow, on any other @p align, or if @p size is 0.
 */
KAMAK__HIDDEN void *kamak__arena_alloc(kamak__arena *arena, size_t size, size_t align);

/* Copies @p s into the arena and NUL-terminates it. Returns {NULL, 0} on failure. */
KAMAK__HIDDEN kamak_str kamak__arena_strdup(kamak__arena *arena, kamak_str s);

/* Releases all allocations but keeps the first block for reuse. */
KAMAK__HIDDEN void kamak__arena_reset(kamak__arena *arena);

/* Total size of the backing blocks (for limits and metrics); see kamak__arena_create(). */
KAMAK__HIDDEN size_t kamak__arena_footprint(const kamak__arena *arena);

/* @p count elements of @p size bytes from @p arena; NULL if the size overflows. */
static inline void *kamak__arena_alloc_n(kamak__arena *arena, size_t count, size_t size)
{
    size_t total;
    return kamak__mul_overflow(count, size, &total) ? NULL : kamak__arena_alloc(arena, total, 0);
}

static inline void *kamak__realloc(const kamak_allocator *a, void *ptr, size_t old_size,
                                   size_t new_size)
{
    if (ptr == NULL) {
        return kamak__malloc(a, new_size);
    }
    if (new_size == 0) {
        return NULL;
    }
    a = kamak__alloc_or_default(a);
    return a->realloc_fn(a->ctx, ptr, old_size, new_size);
}

static inline void kamak__free(const kamak_allocator *a, void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    a = kamak__alloc_or_default(a);
    a->free_fn(a->ctx, ptr);
}

/* Validates the struct_size header of a public option struct. */
#define KAMAK__OPTS_VALID(p, type)                                                                 \
    ((p) != NULL && (p)->struct_size >= offsetof(type, struct_size) + sizeof(uint32_t) &&          \
     (p)->struct_size <= sizeof(type))

/* The status for a struct KAMAK__OPTS_VALID refused: one larger than this build knows comes from a
 * caller compiled against a newer libkamak. */
#define KAMAK__OPTS_ERROR(p, type)                                                                 \
    ((p) != NULL && (p)->struct_size > sizeof(type) ? KAMAK_ERR_UNSUPPORTED                        \
                                                    : KAMAK_ERR_INVALID_ARGUMENT)

/* An extensible struct the library fills in (such as a transport from its constructor): the caller
 * sets its struct_size first, which must at least cover the struct_size member. */
#define KAMAK__OUT_VALID(p) ((p) != NULL && (p)->struct_size >= sizeof(uint32_t))

/* Writes the first min(caller's struct_size, @p size) bytes of @p src to @p out, a struct that
 * KAMAK__OUT_VALID accepted, and sets its struct_size (the first member) to that count. An older
 * caller's shorter struct is never written past its end. */
static inline void kamak__out_copy(void *out, const void *src, size_t size)
{
    uint32_t have;
    memcpy(&have, out, sizeof have);
    uint32_t n = have < size ? have : (uint32_t)size;
    memcpy(out, src, n);
    memcpy(out, &n, sizeof n);
}

/* An optional kamak_json_error may be written: all members of its first version (0.4.0) are there.
 * A larger one comes from a newer caller, who gets the members known here. */
#define KAMAK__JSON_ERROR_OK(err)                                                                  \
    ((err) == NULL ||                                                                              \
     (err)->struct_size >= offsetof(kamak_json_error, message) + sizeof(err)->message)

/* Copies the struct_size bytes of @p in into @p out and fills in the default of each limit that is
 * 0 (NULL @p in: all of them). Fails as KAMAK__OPTS_ERROR would for a bad struct_size. */
struct kamak_json_limits;
kamak_status kamak__json_limits_resolve(const struct kamak_json_limits *in,
                                        struct kamak_json_limits *out);

/* A JSON number as the backend holds it: a signed or unsigned 64-bit integer, or a double. */
typedef enum kamak__num_kind { KAMAK__NUM_SINT, KAMAK__NUM_UINT, KAMAK__NUM_REAL } kamak__num_kind;
typedef struct kamak__num {
    kamak__num_kind kind;
    int64_t i;  /* KAMAK__NUM_SINT: a negative value; non-negative ones are KAMAK__NUM_UINT */
    uint64_t u; /* KAMAK__NUM_UINT */
    double d;   /* KAMAK__NUM_REAL: always finite */
} kamak__num;

/* Reads number @p v exactly. Returns false if @p v is not a number. */
struct kamak_json;
KAMAK__HIDDEN bool kamak__json_get_num(const struct kamak_json *v, kamak__num *out);

/* Writes number @p v as kamak_json_write() does (the shortest text that reads back as the same
 * double) to @p out. Returns its length, without a NUL; 0 if @p v is no number or does not fit
 * in @p cap bytes. */
enum { KAMAK__NUM_TEXT = 40 }; /* enough for any number */
KAMAK__HIDDEN size_t kamak__json_num_text(const struct kamak_json *v, char *out, size_t cap);

/* Like kamak_json_mut_obj_put(), but does not look for a member with that name: for copying the
 * members of an object that has each name once, without a quadratic search. */
struct kamak_json_builder;
struct kamak_json_mut;
KAMAK__HIDDEN kamak_status kamak__json_mut_obj_add(struct kamak_json_builder *b,
                                                   struct kamak_json_mut *obj, kamak_str key,
                                                   struct kamak_json_mut *value);

/* The offset of the first byte that is not valid UTF-8, or SIZE_MAX if all of @p s is. */
KAMAK__HIDDEN size_t kamak__utf8_error(kamak_str s);

/* The length of the longest start of @p s (valid UTF-8) that has at most @p cap bytes and does not
 * end inside a character. */
KAMAK__HIDDEN size_t kamak__utf8_cut(kamak_str s, size_t cap);

/* Bytes of a JSON Pointer shown in a message: a member name may be as long as a message. */
#define KAMAK__POINTER_SHOWN 256u

/* Like kamak_json_obj_iter_next(), but gives the member name as a string value of the same
 * document, so it can be passed where a value is expected. */
struct kamak_json_iter;
KAMAK__HIDDEN const struct kamak_json *
kamak__json_obj_iter_next_name(struct kamak_json_iter *it, const struct kamak_json **name);

/* A copy of object @p obj without its member @p key, as a document of its own. */
struct kamak_json_doc;
KAMAK__HIDDEN kamak_status kamak__json_without(const struct kamak_json *obj, kamak_str key,
                                               const kamak_allocator *alloc,
                                               struct kamak_json_doc **out);

/*
 * Line framing (stdio, SSE): a serialised message holds a CR or LF byte only as whitespace inside
 * a raw JSON value (kamak_json_mut_raw()), since JSON strings cannot contain one. Transports that
 * frame messages by line write each such byte as a space.
 */

/* Replaces each CR and LF byte of @p p with a space. */
KAMAK__HIDDEN void kamak__blank_newlines(char *p, size_t len);

/* A transport's byte sink, as in kamak_stdio_options.write_fn and kamak_http_responder.write. */
typedef kamak_status (*kamak__write_fn)(void *ctx, const void *data, size_t len);

/* Writes @p msg through @p write in pieces, each CR or LF byte as a space. Stops at the first
 * failed write and returns its status. */
KAMAK__HIDDEN kamak_status kamak__write_blanking_newlines(kamak__write_fn write, void *ctx,
                                                          kamak_str msg);

#endif /* KAMAK_INTERNAL_H */
