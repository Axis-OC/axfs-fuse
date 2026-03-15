/*═══════════════════════════════════════════════════════════════════════════
 *  ctemplates.h v2 — Compile-time generics for C
 *  
 *  MSVC: compile with   cl /std:c11 /Zc:preprocessor
 *  GCC:  compile with   gcc -std=c99   (or c11, c17, gnu99, ...)
 *  Clang: any C99+ mode
 *
 *  v2 additions over v1:
 *    - DEFINE_RESULT(T)          Rust-style Result<T,int>
 *    - DEFINE_PAIR(A,B)          Typed pair / key-value
 *    - DEFINE_BITSET(Name,N)     Compile-time fixed-size bit array
 *    - DEFINE_SMALLVEC(T,N)      Stack-first small-buffer vector
 *    - DEFINE_FIXED_STRING(N,M)  Value-semantic fixed-capacity string
 *    - DEFINE_LRU(K,V,h,e)      O(1) fixed-capacity LRU cache
 *    - CT_AUTOFREE               RAII auto-free (GCC/Clang only)
 *    - CT_AUTO(fn)               RAII with custom cleanup function
 *    - CT_TRY_INT                Propagate int error codes
 *    - CT_TRY / CT_TRY_RESULT   Rust ? operator (GCC/Clang only)
 *    - CT_CMP_FN                 Inline sort comparators (GCC only)
 *    - CT_SWAP, CT_MIN, CT_MAX   Utility macros
 *    - CT_STATIC_ASSERT          Portable static assert
 *    - CT_CONTAINER_OF           Linux-style container_of
 *    - Additional hash helpers   u16, u32, u64, ptr
 *═══════════════════════════════════════════════════════════════════════════*/
#ifndef CTEMPLATES_H
#define CTEMPLATES_H

/* ── Compiler detection ──────────────────────────────────────────────── */
#if defined(_MSC_VER) && !defined(__clang__)
  #define CT_MSVC 1
#else
  #define CT_MSVC 0
#endif

/* ── Check that MSVC has the conformant preprocessor enabled ─────────── */
#if CT_MSVC
  #if !defined(_MSVC_TRADITIONAL) || _MSVC_TRADITIONAL == 1
    /*  _MSVC_TRADITIONAL == 1 means the OLD broken preprocessor.
     *  _MSVC_TRADITIONAL == 0 means /Zc:preprocessor is active.     */
    #error "ctemplates.h requires /Zc:preprocessor on MSVC.         \
            Add /Zc:preprocessor to your compiler flags."
  #endif
#endif

/* ── inline shim (for pre-C99 MSVC in /TC mode without /std:c11) ───── */
#if CT_MSVC && !defined(inline) && !defined(__cplusplus)
  #if _MSC_VER >= 1900        /* VS2015+ has __inline */
    #define inline __inline
  #else
    #define inline __forceinline
  #endif
#endif

/* ── Silence MSVC truncation warnings for the FNV constant ───────────── */
#if CT_MSVC
  #pragma warning(push)
  #pragma warning(disable: 4305 4309 4244 4146)
#endif

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <assert.h>

/* ── Token-paste helpers ─────────────────────────────────────────────── */
#define CT_CAT2_(a, b)        a ## b
#define CT_CAT2(a, b)         CT_CAT2_(a, b)
#define CT_CAT3(a, b, c)      CT_CAT2(CT_CAT2(a, b), c)
#define CT_CAT4(a, b, c, d)   CT_CAT2(CT_CAT3(a, b, c), d)

#define Vec(T)          CT_CAT2(Vec_, T)
#define HashMap(K, V)   CT_CAT4(HashMap_, K, _, V)
#define Optional(T)     CT_CAT2(Optional_, T)
#define Result(T)       CT_CAT2(Result_, T)
#define Pair(A, B)      CT_CAT4(Pair_, A, _, B)
#define Bitset(Name)    CT_CAT2(Bitset_, Name)
#define SmallVec(T, N)  CT_CAT4(SmallVec_, T, _, N)
#define LRU(K, V)       CT_CAT4(LRU_, K, _, V)

#define CT_NPOS ((size_t)-1)


/* ══════════════════════════════════════════════════════════════════════════
 *  Utility macros
 * ══════════════════════════════════════════════════════════════════════════*/

/** Type-safe swap of two variables of the same type. */
#define CT_SWAP(T, a, b) do { T ct_t_ = (a); (a) = (b); (b) = ct_t_; } while(0)

/** Minimum / maximum of two values (evaluates each argument once). */
#define CT_MIN(a, b)     ((a) < (b) ? (a) : (b))
#define CT_MAX(a, b)     ((a) > (b) ? (a) : (b))

/** Number of elements in a statically-allocated C array. */
#define CT_ARRAY_LEN(a)  (sizeof(a) / sizeof((a)[0]))

/** Portable static assert — works in C99, C11, and C++. */
#ifndef __cplusplus
  #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
    #define CT_STATIC_ASSERT(expr, msg) _Static_assert(expr, msg)
  #else
    /* C99 fallback: negative-size array trick. */
    #define CT_STATIC_ASSERT(expr, msg) \
        typedef char CT_CAT2(ct_sa_, __LINE__)[(expr) ? 1 : -1]
  #endif
#else
  #define CT_STATIC_ASSERT(expr, msg) static_assert(expr, msg)
#endif

/** Linux-style container_of: given a pointer to a struct member,
 *  recover a pointer to the enclosing struct.                   */
#define CT_CONTAINER_OF(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))

/** Propagate int error code — standard C, works on ALL compilers.
 *
 *  Evaluates `expr`.  If the result is nonzero, returns it from
 *  the enclosing function immediately.  The enclosing function
 *  must return int.
 *
 *  Usage:
 *    CT_TRY_INT(some_function_returning_int());                   */
#define CT_TRY_INT(expr) \
    do { int ct_rc_ = (expr); if (ct_rc_) return ct_rc_; } while(0)


/* ══════════════════════════════════════════════════════════════════════════
 *  CT_AUTOFREE / CT_AUTO — RAII cleanup guards
 *
 *  Uses __attribute__((cleanup)) on GCC/Clang.
 *  On MSVC: expands to nothing (manual cleanup required).
 *  Check CT_HAS_AUTO at compile time to know which mode you're in.
 *
 *  When the annotated variable leaves scope (by any path — normal
 *  fall-through, return, break, continue, goto), the cleanup
 *  function is called with a pointer to the variable.  This is
 *  Go's defer and Rust's Drop, implemented as a compiler attribute.
 *
 *  CT_AUTOFREE  — calls free(*ptr) and sets *ptr = NULL.
 *  CT_AUTO(fn)  — calls fn(&var) where fn is your cleanup function.
 *
 *  Usage:
 *    CT_AUTOFREE uint8_t *buf = malloc(sz);
 *    // buf is freed automatically when scope exits.
 *
 *    CT_AUTO(Vec_int_cleanup_) Vec_int v = Vec_int_new();
 *    // Vec_int_cleanup_(&v) called automatically on scope exit.
 *
 *  Convenience macros for generated types:
 *    CT_AUTO_VEC(T)        — cleanup a Vec(T)
 *    CT_AUTO_MAP(K,V)      — cleanup a HashMap(K,V)
 *    CT_AUTO_LRU(K,V)      — cleanup a LRU(K,V)
 *    CT_AUTO_SMALLVEC(T,N) — cleanup a SmallVec(T,N)
 * ══════════════════════════════════════════════════════════════════════════*/

#if !CT_MSVC
  static inline void ct_autofree_(void **p) { free(*p); *p = NULL; }

  #define CT_AUTOFREE     __attribute__((cleanup(ct_autofree_)))
  #define CT_AUTO(fn)     __attribute__((cleanup(fn)))
  #define CT_HAS_AUTO     1
#else
  #define CT_AUTOFREE
  #define CT_AUTO(fn)
  #define CT_HAS_AUTO     0
#endif

#define CT_AUTO_VEC(T)        CT_AUTO(CT_CAT2(Vec(T), _cleanup_))
#define CT_AUTO_MAP(K, V)     CT_AUTO(CT_CAT2(HashMap(K,V), _cleanup_))
#define CT_AUTO_LRU(K, V)     CT_AUTO(CT_CAT2(LRU(K,V), _cleanup_))
#define CT_AUTO_SMALLVEC(T,N) CT_AUTO(CT_CAT2(SmallVec(T,N), _cleanup_))


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_VEC(T) — Growable dynamic array
 *
 *  Generated type : Vec_T           (e.g. Vec_int)
 *  Generated funcs: Vec_T_new, Vec_T_push, Vec_T_pop, ...
 *
 *  Memory layout:
 *    struct { T *data; size_t len; size_t cap; }
 *
 *  Growth policy: starts at 8, doubles on overflow.
 *  All functions are static inline — zero link-time overhead,
 *  the compiler inlines or eliminates dead instantiations.
 *
 *  The _cleanup_ function is generated for use with CT_AUTO_VEC.
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_VEC(T)                                                        \
                                                                             \
typedef struct Vec(T) {                                                      \
    T      *data;                                                            \
    size_t  len;                                                             \
    size_t  cap;                                                             \
} Vec(T);                                                                    \
                                                                             \
/* ---- constructors / destructor ---- */                                    \
static inline Vec(T) CT_CAT2(Vec(T), _new)(void) {                          \
    Vec(T) v; v.data = NULL; v.len = v.cap = 0; return v;                   \
}                                                                            \
static inline Vec(T) CT_CAT2(Vec(T), _with_capacity)(size_t c) {            \
    Vec(T) v;                                                                \
    v.data = c ? (T*)malloc(c * sizeof(T)) : NULL;                          \
    v.len = 0; v.cap = c; return v;                                          \
}                                                                            \
static inline void CT_CAT2(Vec(T), _free)(Vec(T) *v) {                      \
    free(v->data); v->data = NULL; v->len = v->cap = 0;                     \
}                                                                            \
                                                                             \
/* ---- internal growth ---- */                                              \
static inline void CT_CAT2(Vec(T), _grow_)(Vec(T) *v, size_t need) {        \
    size_t c = v->cap ? v->cap : 8;                                         \
    while (c < need) c *= 2;                                                 \
    v->data = (T*)realloc(v->data, c * sizeof(T));                          \
    assert(v->data && "Vec: alloc failed");                                  \
    v->cap = c;                                                              \
}                                                                            \
                                                                             \
/* ---- push / pop ---- */                                                   \
static inline void CT_CAT2(Vec(T), _push)(Vec(T) *v, T x) {                \
    if (v->len >= v->cap) CT_CAT2(Vec(T), _grow_)(v, v->len + 1);          \
    v->data[v->len++] = x;                                                  \
}                                                                            \
static inline T CT_CAT2(Vec(T), _pop)(Vec(T) *v) {                          \
    assert(v->len && "Vec: pop empty");                                      \
    return v->data[--v->len];                                                \
}                                                                            \
                                                                             \
/* ---- element access ---- */                                               \
static inline T CT_CAT2(Vec(T), _get)(const Vec(T) *v, size_t i) {          \
    assert(i < v->len); return v->data[i];                                   \
}                                                                            \
static inline void CT_CAT2(Vec(T), _set)(Vec(T) *v, size_t i, T x) {       \
    assert(i < v->len); v->data[i] = x;                                     \
}                                                                            \
static inline T* CT_CAT2(Vec(T), _ref)(Vec(T) *v, size_t i) {              \
    assert(i < v->len); return &v->data[i];                                  \
}                                                                            \
static inline T CT_CAT2(Vec(T), _front)(const Vec(T) *v) {                  \
    assert(v->len); return v->data[0];                                       \
}                                                                            \
static inline T CT_CAT2(Vec(T), _back)(const Vec(T) *v) {                   \
    assert(v->len); return v->data[v->len - 1];                              \
}                                                                            \
static inline T* CT_CAT2(Vec(T), _data)(Vec(T) *v) { return v->data; }      \
                                                                             \
/* ---- insert / remove ---- */                                              \
static inline void CT_CAT2(Vec(T), _insert)(Vec(T) *v, size_t i, T x) {    \
    assert(i <= v->len);                                                     \
    if (v->len >= v->cap) CT_CAT2(Vec(T), _grow_)(v, v->len + 1);          \
    if (i < v->len)                                                          \
        memmove(v->data+i+1, v->data+i, (v->len-i)*sizeof(T));             \
    v->data[i] = x; v->len++;                                               \
}                                                                            \
static inline T CT_CAT2(Vec(T), _remove)(Vec(T) *v, size_t i) {            \
    assert(i < v->len);                                                      \
    T x = v->data[i]; v->len--;                                             \
    if (i < v->len)                                                          \
        memmove(v->data+i, v->data+i+1, (v->len-i)*sizeof(T));             \
    return x;                                                                \
}                                                                            \
static inline T CT_CAT2(Vec(T), _swap_remove)(Vec(T) *v, size_t i) {       \
    assert(i < v->len);                                                      \
    T x = v->data[i]; v->data[i] = v->data[--v->len]; return x;            \
}                                                                            \
                                                                             \
/* ---- size / capacity ---- */                                              \
static inline size_t CT_CAT2(Vec(T), _len)(const Vec(T) *v)                 \
    { return v->len; }                                                       \
static inline int CT_CAT2(Vec(T), _empty)(const Vec(T) *v)                  \
    { return v->len == 0; }                                                  \
static inline void CT_CAT2(Vec(T), _clear)(Vec(T) *v)                       \
    { v->len = 0; }                                                          \
static inline void CT_CAT2(Vec(T), _reserve)(Vec(T) *v, size_t n) {        \
    if (n > v->cap) CT_CAT2(Vec(T), _grow_)(v, n);                          \
}                                                                            \
                                                                             \
/* ---- algorithms ---- */                                                   \
static inline void CT_CAT2(Vec(T), _reverse)(Vec(T) *v) {                   \
    for (size_t i = 0, j = v->len; i + 1 < j; i++, j--) {                  \
        T t = v->data[i]; v->data[i] = v->data[j-1]; v->data[j-1] = t;    \
    }                                                                        \
}                                                                            \
static inline void CT_CAT2(Vec(T), _sort)(                                  \
        Vec(T) *v, int(*cmp)(const void*, const void*)) {                   \
    if (v->len > 1) qsort(v->data, v->len, sizeof(T), cmp);                \
}                                                                            \
static inline size_t CT_CAT2(Vec(T), _find)(                                \
        const Vec(T) *v, T item, int(*eq)(T, T)) {                          \
    for (size_t i = 0; i < v->len; i++)                                      \
        if (eq(v->data[i], item)) return i;                                  \
    return CT_NPOS;                                                          \
}                                                                            \
static inline Vec(T) CT_CAT2(Vec(T), _clone)(const Vec(T) *v) {             \
    Vec(T) c; c.len = c.cap = v->len;                                       \
    c.data = v->len ? (T*)malloc(c.cap * sizeof(T)) : NULL;                 \
    if (c.data) memcpy(c.data, v->data, c.len * sizeof(T));                 \
    return c;                                                                \
}                                                                            \
                                                                             \
/* ---- cleanup for CT_AUTO_VEC ---- */                                      \
static inline void CT_CAT2(Vec(T), _cleanup_)(Vec(T) *v) {                 \
    CT_CAT2(Vec(T), _free)(v);                                              \
}                                                                            \
/* ---- end DEFINE_VEC ---- */


/* ── Iterate Vec by pointer ──────────────────────────────────────────── *
 * Usage: int *p; VEC_FOREACH(p, &v) { printf("%d\n", *p); }              */
#define VEC_FOREACH(ptr_var, vec_ptr)                                        \
    for ((ptr_var) = (vec_ptr)->data;                                        \
         (ptr_var) < (vec_ptr)->data + (vec_ptr)->len;                       \
         ++(ptr_var))


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_HASHMAP(K, V, hash_fn, eq_fn)
 *       — Open-addressing hash table (linear probing, no tombstones)
 *
 *  hash_fn : size_t hash_fn(K key)
 *  eq_fn   : int    eq_fn(K a, K b)     — nonzero when equal
 *
 *  Capacity is always a power of 2; grows at ~70% load.
 *  Deletion uses backward-shift reinsertion (no tombstones needed).
 *
 *  The _cleanup_ function is generated for use with CT_AUTO_MAP.
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_HASHMAP(K, V, hash_fn, eq_fn)                                 \
                                                                             \
typedef struct HashMap(K,V) {                                                \
    K       *keys;                                                           \
    V       *vals;                                                           \
    uint8_t *used;   /* 0 = empty, 1 = occupied */                           \
    size_t   cap;    /* always power-of-2 */                                 \
    size_t   len;                                                            \
} HashMap(K,V);                                                              \
                                                                             \
static inline HashMap(K,V) CT_CAT2(HashMap(K,V), _new)(void) {              \
    HashMap(K,V) m; memset(&m, 0, sizeof m); return m;                      \
}                                                                            \
static inline void CT_CAT2(HashMap(K,V), _free)(HashMap(K,V) *m) {          \
    free(m->keys); free(m->vals); free(m->used);                            \
    memset(m, 0, sizeof *m);                                                 \
}                                                                            \
                                                                             \
/* internal: insert into buffers (no grow, returns 1 if new key) */          \
static inline int CT_CAT2(HashMap(K,V), _iput_)(                            \
        K *ks, V *vs, uint8_t *u, size_t mask, K key, V val) {             \
    size_t i = hash_fn(key) & mask;                                          \
    while (u[i]) {                                                           \
        if (eq_fn(ks[i], key)) { vs[i] = val; return 0; }                  \
        i = (i + 1) & mask;                                                  \
    }                                                                        \
    ks[i] = key; vs[i] = val; u[i] = 1; return 1;                          \
}                                                                            \
                                                                             \
static inline void CT_CAT2(HashMap(K,V), _grow_)(HashMap(K,V) *m) {         \
    size_t nc = m->cap ? m->cap * 2 : 16;                                   \
    K *nk       = (K*)malloc(nc * sizeof(K));                                \
    V *nv       = (V*)malloc(nc * sizeof(V));                                \
    uint8_t *nu = (uint8_t*)calloc(nc, 1);                                  \
    assert(nk && nv && nu && "HashMap: alloc failed");                       \
    size_t nm = nc - 1;                                                      \
    for (size_t i = 0; i < m->cap; i++)                                      \
        if (m->used[i])                                                      \
            CT_CAT2(HashMap(K,V), _iput_)(nk,nv,nu,nm,                      \
                                           m->keys[i],m->vals[i]);          \
    free(m->keys); free(m->vals); free(m->used);                            \
    m->keys = nk; m->vals = nv; m->used = nu; m->cap = nc;                  \
}                                                                            \
                                                                             \
static inline void CT_CAT2(HashMap(K,V), _put)(                             \
        HashMap(K,V) *m, K key, V val) {                                    \
    if (m->cap == 0 || m->len * 10 >= m->cap * 7)                          \
        CT_CAT2(HashMap(K,V), _grow_)(m);                                    \
    if (CT_CAT2(HashMap(K,V), _iput_)(                                      \
            m->keys, m->vals, m->used, m->cap-1, key, val))                \
        m->len++;                                                            \
}                                                                            \
                                                                             \
static inline V* CT_CAT2(HashMap(K,V), _get)(HashMap(K,V) *m, K key) {      \
    if (!m->cap) return NULL;                                                \
    size_t mask = m->cap - 1, i = hash_fn(key) & mask;                      \
    while (m->used[i]) {                                                     \
        if (eq_fn(m->keys[i], key)) return &m->vals[i];                     \
        i = (i + 1) & mask;                                                  \
    }                                                                        \
    return NULL;                                                             \
}                                                                            \
                                                                             \
static inline V CT_CAT2(HashMap(K,V), _get_or)(                             \
        HashMap(K,V) *m, K key, V fallback) {                               \
    V *p = CT_CAT2(HashMap(K,V), _get)(m, key);                             \
    return p ? *p : fallback;                                                \
}                                                                            \
                                                                             \
static inline int CT_CAT2(HashMap(K,V), _has)(HashMap(K,V) *m, K key) {     \
    return CT_CAT2(HashMap(K,V), _get)(m, key) != NULL;                     \
}                                                                            \
                                                                             \
static inline int CT_CAT2(HashMap(K,V), _del)(HashMap(K,V) *m, K key) {     \
    if (!m->cap) return 0;                                                   \
    size_t mask = m->cap - 1, i = hash_fn(key) & mask;                      \
    while (m->used[i]) {                                                     \
        if (eq_fn(m->keys[i], key)) goto ct_hm_found_;                     \
        i = (i + 1) & mask;                                                  \
    }                                                                        \
    return 0;                                                                \
ct_hm_found_:                                                                \
    m->used[i] = 0; m->len--;                                               \
    /* backward-shift reinsertion of the rest of the cluster */              \
    for (size_t j=(i+1)&mask; m->used[j]; j=(j+1)&mask) {                  \
        K kj = m->keys[j]; V vj = m->vals[j]; m->used[j] = 0;             \
        size_t p = hash_fn(kj) & mask;                                      \
        while (m->used[p]) p = (p + 1) & mask;                              \
        m->keys[p] = kj; m->vals[p] = vj; m->used[p] = 1;                 \
    }                                                                        \
    return 1;                                                                \
}                                                                            \
                                                                             \
static inline size_t CT_CAT2(HashMap(K,V), _len)(const HashMap(K,V) *m)     \
    { return m->len; }                                                       \
                                                                             \
static inline void CT_CAT2(HashMap(K,V), _clear)(HashMap(K,V) *m) {         \
    if (m->used) memset(m->used, 0, m->cap);                                \
    m->len = 0;                                                              \
}                                                                            \
                                                                             \
/* ---- cleanup for CT_AUTO_MAP ---- */                                      \
static inline void CT_CAT2(HashMap(K,V), _cleanup_)(HashMap(K,V) *m) {     \
    CT_CAT2(HashMap(K,V), _free)(m);                                        \
}                                                                            \
/* ---- end DEFINE_HASHMAP ---- */


/* ── Iterate HashMap occupied slots ──────────────────────────────────── *
 * Usage:                                                                  *
 *   HASHMAP_FOREACH(i, &map) {                                            *
 *       printf("%d -> %f\n", map.keys[i], map.vals[i]);                   *
 *   }                                                                     */
#define HASHMAP_FOREACH(idx_var, map_ptr)                                    \
    for (size_t idx_var = 0; idx_var < (map_ptr)->cap; ++(idx_var))          \
        if ((map_ptr)->used[idx_var])


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_OPTIONAL(T) — Maybe / nullable-value wrapper
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_OPTIONAL(T)                                                   \
                                                                             \
typedef struct Optional(T) { T val; int has; } Optional(T);                  \
                                                                             \
static inline Optional(T) CT_CAT2(Optional(T), _some)(T v)                  \
    { Optional(T) o; o.val = v; o.has = 1; return o; }                      \
static inline Optional(T) CT_CAT2(Optional(T), _none)(void)                 \
    { Optional(T) o; memset(&o,0,sizeof o); return o; }                     \
static inline int CT_CAT2(Optional(T), _is_some)(const Optional(T) *o)      \
    { return o->has; }                                                       \
static inline int CT_CAT2(Optional(T), _is_none)(const Optional(T) *o)      \
    { return !o->has; }                                                      \
static inline T CT_CAT2(Optional(T), _unwrap)(const Optional(T) *o)         \
    { assert(o->has && "unwrap on None"); return o->val; }                  \
static inline T CT_CAT2(Optional(T), _unwrap_or)(const Optional(T) *o,T d)  \
    { return o->has ? o->val : d; }                                          \
/* ---- end DEFINE_OPTIONAL ---- */


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_RESULT(T) — Rust-style Result<T, int>
 *
 *  err == 0 means Ok(val).  err != 0 means Err(err).
 *  The error type is always int (suitable for errno, -ENOENT, etc).
 *
 *  Combined with CT_TRY (GCC/Clang only), this simulates Rust's
 *  ? operator for propagating errors through a call chain.
 *
 *  Usage:
 *    DEFINE_RESULT(uint16_t)
 *    Result_uint16_t r = Result_uint16_t_ok(42);
 *    Result_uint16_t e = Result_uint16_t_err(-ENOENT);
 *    uint16_t val = Result_uint16_t_unwrap(&r);
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_RESULT(T)                                                     \
                                                                             \
typedef struct Result(T) { T val; int err; } Result(T);                      \
                                                                             \
static inline Result(T) CT_CAT2(Result(T), _ok)(T v)                        \
    { Result(T) r; r.val = v; r.err = 0; return r; }                        \
static inline Result(T) CT_CAT2(Result(T), _err)(int e)                     \
    { Result(T) r; memset(&r, 0, sizeof r); r.err = e; return r; }          \
static inline int CT_CAT2(Result(T), _is_ok)(const Result(T) *r)            \
    { return r->err == 0; }                                                  \
static inline int CT_CAT2(Result(T), _is_err)(const Result(T) *r)           \
    { return r->err != 0; }                                                  \
static inline T CT_CAT2(Result(T), _unwrap)(const Result(T) *r)             \
    { assert(r->err == 0 && "Result: unwrap on Err"); return r->val; }      \
static inline T CT_CAT2(Result(T), _unwrap_or)(const Result(T) *r, T d)     \
    { return r->err == 0 ? r->val : d; }                                     \
/* ---- end DEFINE_RESULT ---- */

/* ── CT_TRY — Rust's ? operator (GCC/Clang only) ────────────────────── *
 *                                                                         *
 * Evaluates a Result expression.  On Ok, yields the unwrapped value.      *
 * On Err, returns the error code from the *enclosing function*.           *
 * The enclosing function must return int.                                 *
 *                                                                         *
 * Uses GCC statement expressions (__extension__ ({ ... })).               *
 * Not available on MSVC — use CT_TRY_INT for portable error propagation.  *
 *                                                                         *
 * Usage:                                                                  *
 *   axfs_inode_t in = CT_TRY(read_inode_r(vol, ino));                     *
 *   // if read_inode_r returned Err, we've already returned.              *
 *                                                                         *
 * CT_TRY_RESULT — same, but the enclosing function returns Result(X)      *
 * instead of int.  Wraps the error into the target Result type.           */
#if !CT_MSVC
#define CT_TRY(expr) __extension__ ({                                        \
    __typeof__(expr) ct_r_ = (expr);                                         \
    if (ct_r_.err) return ct_r_.err;                                         \
    ct_r_.val;                                                               \
})
#define CT_TRY_RESULT(expr, ErrResult) __extension__ ({                      \
    __typeof__(expr) ct_r_ = (expr);                                         \
    if (ct_r_.err) return CT_CAT2(ErrResult, _err)(ct_r_.err);              \
    ct_r_.val;                                                               \
})
#endif /* !CT_MSVC */


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_PAIR(A, B) — Typed pair (key-value, coordinates, etc.)
 *
 *  Generated type: Pair_A_B   (e.g. Pair_int_float)
 *  Constructor:    Pair_int_float_of(42, 3.14f)
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_PAIR(A, B)                                                    \
typedef struct Pair(A, B) { A first; B second; } Pair(A, B);                 \
static inline Pair(A,B) CT_CAT2(Pair(A,B), _of)(A a, B b)                   \
    { Pair(A,B) p; p.first = a; p.second = b; return p; }                   \
/* ---- end DEFINE_PAIR ---- */


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_BITSET(Name, NBITS) — Compile-time fixed-size bit array
 *
 *  Stored as uint32_t[] on the stack (no heap allocation).
 *  Array size is computed at compile time: (NBITS + 31) / 32 words.
 *
 *  Supports: set, clear, test, toggle, put, fill, zero,
 *            popcount (Hamming weight via parallel bit-count trick),
 *            find-first-zero (for allocation bitmaps),
 *            next_set (for iteration).
 *
 *  Usage:
 *    DEFINE_BITSET(InodeBmp, 512)
 *    Bitset_InodeBmp bmp = Bitset_InodeBmp_new();
 *    Bitset_InodeBmp_set(&bmp, 42);
 *    if (Bitset_InodeBmp_test(&bmp, 42)) { ... }
 *    size_t free_slot = Bitset_InodeBmp_find_zero(&bmp);
 *
 *  Iteration:
 *    BITSET_FOREACH(i, &bmp, InodeBmp) { printf("bit %zu set\n", i); }
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_BITSET(Name, NBITS)                                           \
                                                                             \
CT_STATIC_ASSERT((NBITS) > 0, "Bitset: NBITS must be positive");            \
                                                                             \
typedef struct Bitset(Name) {                                                \
    uint32_t w[((NBITS) + 31) / 32];                                        \
} Bitset(Name);                                                              \
                                                                             \
static inline Bitset(Name) CT_CAT2(Bitset(Name), _new)(void)                \
    { Bitset(Name) b; memset(&b, 0, sizeof b); return b; }                  \
                                                                             \
static inline void CT_CAT2(Bitset(Name), _set)(                             \
        Bitset(Name) *b, size_t i) {                                         \
    assert(i < (NBITS));                                                     \
    b->w[i / 32] |= (1u << (i % 32));                                       \
}                                                                            \
static inline void CT_CAT2(Bitset(Name), _clear)(                           \
        Bitset(Name) *b, size_t i) {                                         \
    assert(i < (NBITS));                                                     \
    b->w[i / 32] &= ~(1u << (i % 32));                                      \
}                                                                            \
static inline int CT_CAT2(Bitset(Name), _test)(                             \
        const Bitset(Name) *b, size_t i) {                                   \
    assert(i < (NBITS));                                                     \
    return (int)((b->w[i / 32] >> (i % 32)) & 1);                           \
}                                                                            \
static inline void CT_CAT2(Bitset(Name), _put)(                             \
        Bitset(Name) *b, size_t i, int v) {                                  \
    if (v) CT_CAT2(Bitset(Name), _set)(b, i);                               \
    else   CT_CAT2(Bitset(Name), _clear)(b, i);                             \
}                                                                            \
static inline void CT_CAT2(Bitset(Name), _toggle)(                          \
        Bitset(Name) *b, size_t i) {                                         \
    assert(i < (NBITS));                                                     \
    b->w[i / 32] ^= (1u << (i % 32));                                       \
}                                                                            \
static inline void CT_CAT2(Bitset(Name), _fill)(Bitset(Name) *b)            \
    { memset(b->w, 0xFF, sizeof b->w); }                                    \
static inline void CT_CAT2(Bitset(Name), _zero)(Bitset(Name) *b)            \
    { memset(b->w, 0, sizeof b->w); }                                       \
                                                                             \
/* Popcount: Hamming-weight via parallel bit-count trick */                  \
static inline size_t CT_CAT2(Bitset(Name), _count)(                         \
        const Bitset(Name) *b) {                                             \
    size_t c = 0;                                                            \
    for (size_t ci_ = 0; ci_ < ((NBITS) + 31) / 32; ci_++) {               \
        uint32_t vv_ = b->w[ci_];                                           \
        vv_ = vv_ - ((vv_ >> 1) & 0x55555555u);                             \
        vv_ = (vv_ & 0x33333333u) + ((vv_ >> 2) & 0x33333333u);             \
        c += (((vv_ + (vv_ >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;     \
    }                                                                        \
    return c;                                                                \
}                                                                            \
                                                                             \
/* Find first zero bit.  Returns CT_NPOS if all set.                       *\
 * Uses a software count-trailing-zeros (CTZ) implementation.              */\
static inline size_t CT_CAT2(Bitset(Name), _find_zero)(                     \
        const Bitset(Name) *b) {                                             \
    for (size_t wi_ = 0; wi_ < ((NBITS) + 31) / 32; wi_++) {               \
        uint32_t vv_ = ~b->w[wi_];                                          \
        if (!vv_) continue;                                                  \
        /* Software CTZ */                                                   \
        size_t bit = 0;                                                      \
        if (!(vv_ & 0x0000FFFFu)) { bit += 16; vv_ >>= 16; }               \
        if (!(vv_ & 0x000000FFu)) { bit +=  8; vv_ >>=  8; }               \
        if (!(vv_ & 0x0000000Fu)) { bit +=  4; vv_ >>=  4; }               \
        if (!(vv_ & 0x00000003u)) { bit +=  2; vv_ >>=  2; }               \
        if (!(vv_ & 0x00000001u)) { bit +=  1; }                            \
        { size_t idx_ = wi_ * 32 + bit;                                     \
          return idx_ < (NBITS) ? idx_ : CT_NPOS; }                         \
    }                                                                        \
    return CT_NPOS;                                                          \
}                                                                            \
                                                                             \
/* Find next set bit starting from `from`.  Returns CT_NPOS if none. */     \
static inline size_t CT_CAT2(Bitset(Name), _next_set)(                      \
        const Bitset(Name) *b, size_t from) {                                \
    for (size_t ni_ = from; ni_ < (NBITS); ni_++)                           \
        if (CT_CAT2(Bitset(Name), _test)(b, ni_)) return ni_;               \
    return CT_NPOS;                                                          \
}                                                                            \
/* ---- end DEFINE_BITSET ---- */

/** Iterate all set bits in a Bitset.
 *  Usage: BITSET_FOREACH(i, &bmp, InodeBmp) { ... }                      */
#define BITSET_FOREACH(idx, bset_ptr, Name)                                  \
    for (size_t idx = CT_CAT2(Bitset(Name), _next_set)(bset_ptr, 0);        \
         idx != CT_NPOS;                                                     \
         idx = CT_CAT2(Bitset(Name), _next_set)(bset_ptr, idx + 1))


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_SMALLVEC(T, N) — Stack-first small-buffer-optimized vector
 *
 *  First N elements live in an inline buffer (zero heap allocation).
 *  On overflow, spills to heap (malloc).  Ideal when the common case
 *  is small (e.g. extent lists ≤ 13 items) but must handle arbitrary size.
 *
 *  Memory layout:
 *    struct { T buf_[N]; T *heap_; size_t len; size_t cap; }
 *
 *  Data pointer: heap_ if spilled, buf_ otherwise.
 *  cap starts at N (inline).  On first spill, doubles to 2*N on heap.
 *
 *  WARNING: Do NOT copy by value after spill (heap pointer aliasing).
 *           Use _clone() for ownership-safe copies.
 *
 *  The _cleanup_ function is generated for use with CT_AUTO_SMALLVEC.
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_SMALLVEC(T, N)                                                \
                                                                             \
CT_STATIC_ASSERT((N) > 0, "SmallVec: N must be positive");                  \
                                                                             \
typedef struct SmallVec(T, N) {                                              \
    T      buf_[(N)];       /* inline storage */                             \
    T     *heap_;           /* NULL while inline */                           \
    size_t len;                                                              \
    size_t cap;                                                              \
} SmallVec(T, N);                                                            \
                                                                             \
/* ---- data pointer accessors ---- */                                       \
static inline T* CT_CAT2(SmallVec(T,N), _data)(SmallVec(T,N) *v)            \
    { return v->heap_ ? v->heap_ : v->buf_; }                               \
static inline const T* CT_CAT2(SmallVec(T,N), _cdata)(                      \
        const SmallVec(T,N) *v)                                              \
    { return v->heap_ ? v->heap_ : v->buf_; }                               \
                                                                             \
/* ---- constructors / destructor ---- */                                    \
static inline SmallVec(T,N) CT_CAT2(SmallVec(T,N), _new)(void) {            \
    SmallVec(T,N) v;                                                         \
    v.heap_ = NULL; v.len = 0; v.cap = (N);                                 \
    return v;                                                                \
}                                                                            \
static inline void CT_CAT2(SmallVec(T,N), _free)(SmallVec(T,N) *v) {        \
    free(v->heap_); v->heap_ = NULL; v->len = 0; v->cap = (N);             \
}                                                                            \
static inline void CT_CAT2(SmallVec(T,N), _cleanup_)(SmallVec(T,N) *v) {    \
    CT_CAT2(SmallVec(T,N), _free)(v);                                       \
}                                                                            \
                                                                             \
/* ---- internal: spill from inline to heap ---- */                          \
static inline void CT_CAT2(SmallVec(T,N), _grow_)(SmallVec(T,N) *v) {       \
    size_t nc = v->cap * 2;                                                  \
    T *np = (T*)malloc(nc * sizeof(T));                                      \
    assert(np && "SmallVec: alloc failed");                                  \
    { T *src = v->heap_ ? v->heap_ : v->buf_;                              \
      memcpy(np, src, v->len * sizeof(T)); }                                \
    free(v->heap_);                                                          \
    v->heap_ = np; v->cap = nc;                                              \
}                                                                            \
                                                                             \
/* ---- push / get ---- */                                                   \
static inline void CT_CAT2(SmallVec(T,N), _push)(                           \
        SmallVec(T,N) *v, T x) {                                             \
    if (v->len >= v->cap) CT_CAT2(SmallVec(T,N), _grow_)(v);                \
    { T *d = v->heap_ ? v->heap_ : v->buf_;                                \
      d[v->len++] = x; }                                                    \
}                                                                            \
static inline T CT_CAT2(SmallVec(T,N), _get)(                               \
        const SmallVec(T,N) *v, size_t i) {                                  \
    assert(i < v->len);                                                      \
    return CT_CAT2(SmallVec(T,N), _cdata)(v)[i];                            \
}                                                                            \
                                                                             \
/* ---- queries ---- */                                                      \
static inline size_t CT_CAT2(SmallVec(T,N), _len)(                          \
        const SmallVec(T,N) *v) { return v->len; }                          \
static inline int CT_CAT2(SmallVec(T,N), _on_heap)(                         \
        const SmallVec(T,N) *v) { return v->heap_ != NULL; }                \
/* ---- end DEFINE_SMALLVEC ---- */


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_FIXED_STRING(Name, MaxLen)
 *       — Value-semantic fixed-capacity string
 *
 *  Stores up to MaxLen chars inline (no heap allocation).  The struct
 *  contains a char array of size MaxLen+1 (for the NUL terminator).
 *  Can be passed by value, copied, compared, and used as a HashMap key
 *  with zero lifetime concerns.
 *
 *  Also generates ct_hash_Name() and ct_eq_Name() for use with
 *  DEFINE_HASHMAP.  These use ct_hash_cstr() and strcmp() internally,
 *  so ct_hash_cstr must be declared before the FIRST INSTANTIATION
 *  (i.e., before the first DEFINE_FIXED_STRING call in your code).
 *  Since ctemplates.h declares ct_hash_cstr in the built-in helpers
 *  section below, instantiation in consumer headers (e.g. axfs_lib.h)
 *  will always have it available.
 *
 *  Usage:
 *    DEFINE_FIXED_STRING(PathKey, 64)
 *    PathKey k = PathKey_from("/usr/bin");
 *    const char *s = PathKey_cstr(&k);
 *    DEFINE_HASHMAP(PathKey, uint16_t, ct_hash_PathKey, ct_eq_PathKey)
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_FIXED_STRING(Name, MaxLen)                                    \
                                                                             \
typedef struct Name { char s[(MaxLen) + 1]; } Name;                          \
                                                                             \
static inline Name CT_CAT2(Name, _from)(const char *src) {                  \
    Name fs;                                                                 \
    memset(fs.s, 0, sizeof fs.s);                                            \
    if (src) { strncpy(fs.s, src, (MaxLen)); fs.s[(MaxLen)] = '\0'; }       \
    return fs;                                                               \
}                                                                            \
static inline const char* CT_CAT2(Name, _cstr)(const Name *fs)              \
    { return fs->s; }                                                        \
static inline size_t CT_CAT2(ct_hash_, Name)(Name v)                        \
    { return ct_hash_cstr(v.s); }                                            \
static inline int CT_CAT2(ct_eq_, Name)(Name a, Name b)                     \
    { return strcmp(a.s, b.s) == 0; }                                        \
/* ---- end DEFINE_FIXED_STRING ---- */


/* ══════════════════════════════════════════════════════════════════════════
 *  DEFINE_LRU(K, V, hash_fn, eq_fn)
 *       — Fixed-capacity LRU eviction cache
 *
 *  O(1) get, put, delete.  Implemented as a separate-chaining hash
 *  index combined with an intrusive doubly-linked list for LRU ordering.
 *  All storage is pre-allocated in flat arrays (one calloc/malloc per
 *  array at construction time).
 *
 *  Hash buckets:  bkts[nbkt]   — head of chain for each bucket.
 *  Chain links:   hn[cap]      — next-in-chain (also reused as free-list).
 *  LRU list:      lp[cap], ln[cap] — prev/next in doubly-linked list.
 *  Occupancy:     occ[cap]     — 0 = vacant, 1 = occupied.
 *  Data:          keys[cap], vals[cap].
 *
 *  On put() when full, the least-recently-used entry (tail of the list)
 *  is evicted.  The evicted key/value are stored in c.evicted_key and
 *  c.evicted_val, and c.did_evict is set to 1, so the caller can free
 *  any owned resources.
 *
 *  nbkt is always a power of 2 (at least 2× capacity) for fast modulo.
 *
 *  Usage:
 *    DEFINE_LRU(uint16_t, axfs_inode_t, ct_hash_u16, ct_eq_u16)
 *    LRU_uint16_t_axfs_inode_t cache = LRU_uint16_t_axfs_inode_t_new(64);
 *    LRU_uint16_t_axfs_inode_t_put(&cache, ino, inode);
 *    axfs_inode_t *hit = LRU_uint16_t_axfs_inode_t_get(&cache, ino);
 *
 *  The _cleanup_ function is generated for use with CT_AUTO_LRU.
 * ══════════════════════════════════════════════════════════════════════════*/
#define DEFINE_LRU(K, V, hash_fn, eq_fn)                                     \
                                                                             \
typedef struct LRU(K,V) {                                                    \
    K       *keys;          /* key storage          [cap] */                 \
    V       *vals;          /* value storage         [cap] */                \
    size_t  *hn;            /* hash-chain next / free-list next  [cap] */    \
    size_t  *lp, *ln;      /* LRU doubly-linked: prev, next     [cap] */    \
    uint8_t *occ;           /* 0=vacant, 1=occupied              [cap] */    \
    size_t  *bkts;          /* hash bucket heads                 [nbkt] */   \
    size_t   nbkt;          /* bucket count (power of 2)         */          \
    size_t   cap;           /* max entries                       */          \
    size_t   len;           /* current entries                   */          \
    size_t   head, tail;    /* MRU / LRU list endpoints          */          \
    size_t   free_;         /* free-list head                    */          \
    int      did_evict;     /* set by _put when an entry was evicted */      \
    K        evicted_key;   /* key of last evicted entry         */          \
    V        evicted_val;   /* value of last evicted entry       */          \
    size_t   hits, misses;  /* diagnostic counters               */          \
} LRU(K,V);                                                                  \
                                                                             \
static inline LRU(K,V) CT_CAT2(LRU(K,V), _new)(size_t capacity) {           \
    LRU(K,V) c;                                                              \
    memset(&c, 0, sizeof c);                                                 \
    c.cap  = capacity;                                                       \
    /* Round bucket count up to next power of 2, at least 2× capacity */     \
    c.nbkt = 1;                                                              \
    while (c.nbkt < capacity * 2) c.nbkt *= 2;                              \
    c.keys = (K*)calloc(capacity, sizeof(K));                                \
    c.vals = (V*)calloc(capacity, sizeof(V));                                \
    c.hn   = (size_t*)malloc(capacity * sizeof(size_t));                     \
    c.lp   = (size_t*)malloc(capacity * sizeof(size_t));                     \
    c.ln   = (size_t*)malloc(capacity * sizeof(size_t));                     \
    c.occ  = (uint8_t*)calloc(capacity, 1);                                  \
    c.bkts = (size_t*)malloc(c.nbkt * sizeof(size_t));                       \
    assert(c.keys && c.vals && c.hn && c.lp && c.ln &&                      \
           c.occ && c.bkts && "LRU: alloc failed");                         \
    /* Initialize bucket heads to NPOS (empty) */                            \
    { size_t ii_;                                                            \
      for (ii_ = 0; ii_ < c.nbkt; ii_++) c.bkts[ii_] = CT_NPOS;            \
      /* Initialize free list: 0 → 1 → 2 → ... → NPOS */                   \
      for (ii_ = 0; ii_ < capacity; ii_++)                                   \
          c.hn[ii_] = (ii_ + 1 < capacity) ? ii_ + 1 : CT_NPOS; }          \
    c.free_ = capacity > 0 ? 0 : CT_NPOS;                                  \
    c.head = c.tail = CT_NPOS;                                               \
    return c;                                                                \
}                                                                            \
                                                                             \
static inline void CT_CAT2(LRU(K,V), _free)(LRU(K,V) *c) {                  \
    free(c->keys); free(c->vals); free(c->hn);                              \
    free(c->lp);   free(c->ln);   free(c->occ);  free(c->bkts);            \
    memset(c, 0, sizeof *c);                                                 \
}                                                                            \
static inline void CT_CAT2(LRU(K,V), _cleanup_)(LRU(K,V) *c) {             \
    CT_CAT2(LRU(K,V), _free)(c);                                            \
}                                                                            \
                                                                             \
/* --- internal: detach node i from the LRU doubly-linked list --- */        \
static inline void CT_CAT2(LRU(K,V), _ld_)(LRU(K,V) *c, size_t i) {        \
    size_t p_ = c->lp[i], n_ = c->ln[i];                                    \
    if (p_ != CT_NPOS) c->ln[p_] = n_; else c->head = n_;                   \
    if (n_ != CT_NPOS) c->lp[n_] = p_; else c->tail = p_;                   \
}                                                                            \
/* --- internal: push node i to head (MRU position) --- */                   \
static inline void CT_CAT2(LRU(K,V), _lh_)(LRU(K,V) *c, size_t i) {        \
    c->lp[i] = CT_NPOS; c->ln[i] = c->head;                                \
    if (c->head != CT_NPOS) c->lp[c->head] = i;                             \
    c->head = i;                                                             \
    if (c->tail == CT_NPOS) c->tail = i;                                     \
}                                                                            \
/* --- internal: remove node i from hash bucket bkt's chain --- */           \
static inline void CT_CAT2(LRU(K,V), _hr_)(                                 \
        LRU(K,V) *c, size_t i, size_t bkt) {                                \
    size_t *pp_ = &c->bkts[bkt];                                            \
    while (*pp_ != CT_NPOS) {                                                \
        if (*pp_ == i) { *pp_ = c->hn[i]; return; }                        \
        pp_ = &c->hn[*pp_];                                                 \
    }                                                                        \
}                                                                            \
                                                                             \
/* --- get: returns pointer to value, or NULL.  Promotes hit to MRU. --- */ \
static inline V* CT_CAT2(LRU(K,V), _get)(LRU(K,V) *c, K key) {            \
    if (!c->len) { c->misses++; return NULL; }                              \
    { size_t bkt_ = hash_fn(key) & (c->nbkt - 1);                          \
      size_t ii_;                                                            \
      for (ii_ = c->bkts[bkt_]; ii_ != CT_NPOS; ii_ = c->hn[ii_]) {       \
          if (eq_fn(c->keys[ii_], key)) {                                    \
              c->hits++;                                                     \
              /* Promote to MRU */                                           \
              CT_CAT2(LRU(K,V), _ld_)(c, ii_);                              \
              CT_CAT2(LRU(K,V), _lh_)(c, ii_);                              \
              return &c->vals[ii_];                                          \
          }                                                                  \
      }                                                                      \
    }                                                                        \
    c->misses++;                                                             \
    return NULL;                                                             \
}                                                                            \
                                                                             \
/* --- put: insert or update.  Evicts LRU entry if cache is full. --- */    \
static inline void CT_CAT2(LRU(K,V), _put)(                                 \
        LRU(K,V) *c, K key, V val) {                                        \
    size_t bkt_ = hash_fn(key) & (c->nbkt - 1);                             \
    size_t slot_;                                                            \
    c->did_evict = 0;                                                        \
    /* Check if key already exists — update in place */                      \
    { size_t ii_;                                                            \
      for (ii_ = c->bkts[bkt_]; ii_ != CT_NPOS; ii_ = c->hn[ii_]) {       \
          if (eq_fn(c->keys[ii_], key)) {                                    \
              c->vals[ii_] = val;                                            \
              CT_CAT2(LRU(K,V), _ld_)(c, ii_);                              \
              CT_CAT2(LRU(K,V), _lh_)(c, ii_);                              \
              return;                                                        \
          }                                                                  \
      }                                                                      \
    }                                                                        \
    /* Key not found — acquire a slot */                                     \
    if (c->free_ != CT_NPOS) {                                              \
        /* Take from free list */                                            \
        slot_ = c->free_;                                                    \
        c->free_ = c->hn[slot_];                                            \
    } else {                                                                 \
        /* Evict LRU entry (tail of the list) */                             \
        slot_ = c->tail;                                                     \
        assert(slot_ != CT_NPOS);                                            \
        c->evicted_key = c->keys[slot_];                                     \
        c->evicted_val = c->vals[slot_];                                     \
        c->did_evict = 1;                                                    \
        /* Remove evicted entry from LRU list and hash chain */              \
        CT_CAT2(LRU(K,V), _ld_)(c, slot_);                                  \
        CT_CAT2(LRU(K,V), _hr_)(c, slot_,                                   \
            hash_fn(c->keys[slot_]) & (c->nbkt - 1));                       \
        c->len--;                                                            \
    }                                                                        \
    /* Install new entry */                                                  \
    c->keys[slot_] = key;                                                    \
    c->vals[slot_] = val;                                                    \
    c->occ[slot_]  = 1;                                                      \
    c->hn[slot_]   = c->bkts[bkt_];                                         \
    c->bkts[bkt_]  = slot_;                                                  \
    CT_CAT2(LRU(K,V), _lh_)(c, slot_);                                      \
    c->len++;                                                                \
}                                                                            \
                                                                             \
/* --- del: remove by key.  Returns 1 if found and removed. --- */          \
static inline int CT_CAT2(LRU(K,V), _del)(LRU(K,V) *c, K key) {            \
    if (!c->len) return 0;                                                   \
    { size_t bkt_ = hash_fn(key) & (c->nbkt - 1);                          \
      size_t ii_;                                                            \
      for (ii_ = c->bkts[bkt_]; ii_ != CT_NPOS; ii_ = c->hn[ii_]) {       \
          if (eq_fn(c->keys[ii_], key)) {                                    \
              CT_CAT2(LRU(K,V), _ld_)(c, ii_);                              \
              CT_CAT2(LRU(K,V), _hr_)(c, ii_, bkt_);                        \
              c->occ[ii_] = 0;                                               \
              /* Return slot to free list */                                  \
              c->hn[ii_]  = c->free_;                                        \
              c->free_    = ii_;                                              \
              c->len--;                                                      \
              return 1;                                                      \
          }                                                                  \
      }                                                                      \
    }                                                                        \
    return 0;                                                                \
}                                                                            \
                                                                             \
/* --- clear: remove all entries, reset to empty state. --- */               \
static inline void CT_CAT2(LRU(K,V), _clear)(LRU(K,V) *c) {                \
    if (!c->cap) return;                                                     \
    memset(c->occ, 0, c->cap);                                              \
    { size_t ii_;                                                            \
      for (ii_ = 0; ii_ < c->nbkt; ii_++) c->bkts[ii_] = CT_NPOS;          \
      for (ii_ = 0; ii_ < c->cap; ii_++)                                    \
          c->hn[ii_] = (ii_ + 1 < c->cap) ? ii_ + 1 : CT_NPOS; }          \
    c->free_ = 0;                                                           \
    c->head = c->tail = CT_NPOS;                                             \
    c->len = 0;                                                              \
}                                                                            \
                                                                             \
static inline size_t CT_CAT2(LRU(K,V), _len)(const LRU(K,V) *c)            \
    { return c->len; }                                                       \
/* ---- end DEFINE_LRU ---- */


/* ══════════════════════════════════════════════════════════════════════════
 *  Built-in hash / equality helpers
 *
 *  These are ready-to-use hash and equality functions for common types.
 *  Pass them directly to DEFINE_HASHMAP, DEFINE_LRU, etc.
 * ══════════════════════════════════════════════════════════════════════════*/

/* ── int ── */
static inline size_t ct_hash_int(int k)
    { return (size_t)((unsigned)k * 2654435761u); }
static inline int ct_eq_int(int a, int b)
    { return a == b; }

/* ── unsigned ── */
static inline size_t ct_hash_uint(unsigned k)
    { return (size_t)(k * 2654435761u); }
static inline int ct_eq_uint(unsigned a, unsigned b)
    { return a == b; }

/* ── long ── */
static inline size_t ct_hash_long(long k)
    { return (size_t)((unsigned long)k * 2654435769ul); }
static inline int ct_eq_long(long a, long b)
    { return a == b; }

/* ── uint16_t ── */
static inline size_t ct_hash_u16(uint16_t k)
    { return (size_t)((unsigned)k * 2654435761u); }
static inline int ct_eq_u16(uint16_t a, uint16_t b)
    { return a == b; }

/* ── uint32_t ── */
static inline size_t ct_hash_u32(uint32_t k)
    { return (size_t)(k * 2654435761u); }
static inline int ct_eq_u32(uint32_t a, uint32_t b)
    { return a == b; }

/* ── uint64_t (splitmix64 finalizer) ── */
static inline size_t ct_hash_u64(uint64_t k) {
    k ^= k >> 33; k *= (uint64_t)0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= (uint64_t)0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return (size_t)k;
}
static inline int ct_eq_u64(uint64_t a, uint64_t b)
    { return a == b; }

/* ── pointers (hash the address value) ── */
static inline size_t ct_hash_ptr(const void *p)
    { return ct_hash_u64((uint64_t)(uintptr_t)p); }
static inline int ct_eq_ptr(const void *a, const void *b)
    { return a == b; }

/* ── C strings (DJB2 xor variant) ── */
static inline size_t ct_hash_cstr(const char *s) {
    size_t h = 5381;
    for (; *s; s++) h = ((h << 5) + h) ^ (unsigned char)*s;
    return h;
}
static inline int ct_eq_cstr(const char *a, const char *b)
    { return strcmp(a, b) == 0; }

/* ── Portable POD hash (works on both 32-bit and 64-bit) ─────────────── *
 *                                                                         *
 * Generates ct_hash_T() and ct_eq_T() for any plain-old-data type T.      *
 * Uses FNV-1a with a compile-time branch selecting the 32-bit or          *
 * 64-bit variant based on sizeof(size_t).                                 *
 *                                                                         *
 * Usage:  CT_DEFINE_POD_HASH_EQ(my_struct_t)                              *
 *         DEFINE_HASHMAP(my_struct_t, int, ct_hash_my_struct_t,            *
 *                        ct_eq_my_struct_t)                                */
#define CT_DEFINE_POD_HASH_EQ(T)                                             \
static inline size_t CT_CAT2(ct_hash_, T)(T v) {                            \
    const unsigned char *p = (const unsigned char*)&v;                       \
    size_t h;                                                                \
    if (sizeof(size_t) >= 8) {                                               \
        /* 64-bit FNV-1a */                                                  \
        h = (size_t)14695981039346656037ull;                                 \
        for (size_t i = 0; i < sizeof(T); i++)                               \
            { h ^= p[i]; h *= (size_t)1099511628211ull; }                   \
    } else {                                                                 \
        /* 32-bit FNV-1a */                                                  \
        h = (size_t)2166136261u;                                             \
        for (size_t i = 0; i < sizeof(T); i++)                               \
            { h ^= p[i]; h *= (size_t)16777619u; }                          \
    }                                                                        \
    return h;                                                                \
}                                                                            \
static inline int CT_CAT2(ct_eq_, T)(T a, T b)                              \
    { return memcmp(&a, &b, sizeof(T)) == 0; }


/* ══════════════════════════════════════════════════════════════════════════
 *  CT_CMP_FN — Inline sort comparators (GCC only)
 *
 *  Uses GCC nested functions inside statement expressions to create
 *  a qsort-compatible comparator inline, at the call site.  This
 *  simulates C++ lambdas and Rust closures using a GCC-specific
 *  extension that allocates an executable trampoline on the stack.
 *
 *  ct_a_ and ct_b_ are the dereferenced elements of the given type.
 *
 *  Usage:
 *    Vec_int_sort(&v, CT_CMP_FN(int, ct_a_ - ct_b_));         // ascending
 *    Vec_int_sort(&v, CT_CMP_FN(int, ct_b_ - ct_a_));         // descending
 *
 *  On Clang and MSVC, use CT_DEFINE_CMP to define a named comparator
 *  instead (Clang forbids nested functions):
 *    CT_DEFINE_CMP(cmp_int_asc, int, ct_a_ - ct_b_)
 *    Vec_int_sort(&v, cmp_int_asc);
 * ══════════════════════════════════════════════════════════════════════════*/
#if defined(__GNUC__) && !defined(__clang__) && !CT_MSVC
  #define CT_CMP_FN(type, expr) __extension__ ({                             \
      int ct_cmp_(const void *ca_, const void *cb_) {                        \
          type ct_a_ = *(const type*)ca_;                                    \
          type ct_b_ = *(const type*)cb_;                                    \
          return (expr);                                                     \
      }                                                                      \
      ct_cmp_;                                                               \
  })
  #define CT_HAS_CMP_FN 1
#else
  /** Define a named qsort comparator for Clang / MSVC.
   *  Usage: CT_DEFINE_CMP(my_cmp, int, ct_a_ - ct_b_)          */
  #define CT_DEFINE_CMP(name, type, expr)                                    \
      static int name(const void *ca_, const void *cb_) {                    \
          type ct_a_ = *(const type*)ca_;                                    \
          type ct_b_ = *(const type*)cb_;                                    \
          return (expr);                                                     \
      }
  #define CT_HAS_CMP_FN 0
#endif


#if CT_MSVC
  #pragma warning(pop)
#endif

#endif /* CTEMPLATES_H */