// [runtime.c]
// The "Unity Build" approach: Include the C files directly.
#ifdef _WIN32
#include "win_compat.h"   // Windows headers in the right order, POSIX shims
#endif
#include <math.h>
// Thread-aware GC (`async` tasks run on threads): must precede <gc.h>.
#define GC_THREADS
#include <pthread.h>
#include <gc.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
// Executables built with `-o` call GC_malloc through the runtime
// (Compiler.cpp renames it with the CRT names), so they link runtime.lib only.
__declspec(dllexport) void* quirk_crt_GC_malloc(size_t n) { return GC_malloc(n); }
#endif

// --- HIJACK MACROS ---
#define malloc(x) GC_malloc(x)
#define realloc(x, y) GC_realloc(x, y)
// GC_malloc does not zero-initialize; use a helper to preserve calloc semantics
static void* __gc_calloc(size_t n, size_t s) {
    void* p = GC_malloc(n * s);
    if (p) memset(p, 0, n * s);
    return p;
}
#define calloc(x, y) __gc_calloc((x), (y))
#define free(x)
// `strdup` lives in libc and bypasses Boehm — each call is a permanent
// leak when paired with our macro-no-op `free`. Route it through GC by
// copying via GC_malloc.
static char* __gc_strdup(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    // Text: pointer-free memory the GC doesn't scan.
    char* out = (char*)GC_malloc_atomic(n + 1);
    if (out) memcpy(out, s, n + 1);
    return out;
}
#define strdup(s) __gc_strdup(s)

#include "types.h"  // NOTE: make_safe_cstr is defined inline in types.h
                    //       sys.c no longer needs its own definition.

// Note: Ensure these paths match your actual directory structure
// string.c allocates text: its `malloc` is pointer-free (GC_malloc_atomic,
// zeroed like GC_malloc) so the collector doesn't scan string bytes for
// pointers; its few pointer arrays call GC_malloc directly.
static void* __gc_text_alloc(size_t n) {
    void* p = GC_malloc_atomic(n);
    if (p) memset(p, 0, n);
    return p;
}
#undef malloc
#define malloc(x) __gc_text_alloc(x)
#include "core/string.c"
#undef malloc
#define malloc(x) GC_malloc(x)
#include "core/primitives.c"
#include "core/list.c"
#include "core/map.c"
#include "core/any.c"
#include "core/tuple.c"
#include "core/set.c"
#include "core/queue.c"
#include "core/bytes.c"
#include "core/callable.c"
#include "core/exceptions.c"
#include "core/task.c"

#include "core/embed.c"
#include "libs/file.c"
#include "libs/sys.c"
#include "libs/net.c"
#include "libs/web.c"
#include "libs/live.c"
#include "libs/math.c"
#include "libs/fs.c"
#include "libs/time.c"
#include "libs/regex.c"
#include "libs/crypto.c"
#include "libs/random.c"
#include "libs/debug.c"
#include "libs/process.c"
#include "libs/pty.c"
#include "libs/window.c"
#include "libs/sqlite.c"

#include "libs/encoding/json.c"
#include "libs/encoding/base64.c"
#include "libs/encoding/hex.c"

extern void Random_init(void);

#ifdef _WIN32
// Programs print UTF-8; the Windows console decodes with its legacy code
// page unless told otherwise. For executables built with `-o` (under
// quirk the driver already did this). Restored at exit.
static UINT quirk_old_out_cp, quirk_old_in_cp;
static void quirk_restore_console_cp(void) {
    SetConsoleOutputCP(quirk_old_out_cp);
    SetConsoleCP(quirk_old_in_cp);
}
#endif

// GC roots for the program's globals (see Codegen registerGlobalRoots):
// collected one by one at startup, then merged into a few ranges —
// adjacent globals of one section — so the collector gets a handful of
// root sets instead of one per variable.
static struct { char* lo; char* hi; } *quirk_roots = NULL;
static size_t quirk_nroots = 0, quirk_roots_cap = 0;

void quirk_gc_root(void* p, int64_t size) {
    if (!p || size <= 0) return;
    if (quirk_nroots == quirk_roots_cap) {
        size_t cap = quirk_roots_cap ? quirk_roots_cap * 2 : 64;
        void* grown = realloc(quirk_roots, cap * sizeof *quirk_roots);
        if (!grown) { GC_add_roots(p, (char*)p + size); return; }
        quirk_roots = grown;
        quirk_roots_cap = cap;
    }
    quirk_roots[quirk_nroots].lo = (char*)p;
    quirk_roots[quirk_nroots].hi = (char*)p + size;
    quirk_nroots++;
}

static int quirk_root_cmp(const void* a, const void* b) {
    const char* x = *(char* const*)a;
    const char* y = *(char* const*)b;
    return x < y ? -1 : x > y;
}

void quirk_gc_roots_done(void) {
    if (!quirk_nroots) return;
    qsort(quirk_roots, quirk_nroots, sizeof *quirk_roots, quirk_root_cmp);
    char* lo = quirk_roots[0].lo;
    char* hi = quirk_roots[0].hi;
    for (size_t i = 1; i < quirk_nroots; i++) {
        // Less than a page apart: both ends are in mapped pages, so the
        // bytes between are too (scanning them is harmless).
        if (quirk_roots[i].lo <= hi + 4096) {
            if (quirk_roots[i].hi > hi) hi = quirk_roots[i].hi;
        } else {
            GC_add_roots(lo, hi);
            lo = quirk_roots[i].lo;
            hi = quirk_roots[i].hi;
        }
    }
    GC_add_roots(lo, hi);
    free(quirk_roots);
    quirk_roots = NULL;
    quirk_nroots = quirk_roots_cap = 0;
}

void QuirkRuntime_init(int argc, char** argv) {
#ifdef _WIN32
    quirk_old_out_cp = GetConsoleOutputCP();
    quirk_old_in_cp = GetConsoleCP();
    if (quirk_old_out_cp && quirk_old_out_cp != CP_UTF8) {
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
        atexit(quirk_restore_console_cp);
    }
#endif
    GC_INIT();             // <--- USE MACRO: Handles stack base detection automatically
    // Boehm starts with a tiny heap and collects every few hundred KB,
    // so allocation-heavy loops (string building, short-lived lists)
    // spent most of their time in GC: 1.5M `"k" + i.str()` took 0.97s,
    // 0.20s with a 16 MB start. Reserved pages aren't touched until
    // used, so small programs keep their RSS. GC_INITIAL_HEAP_SIZE
    // (read by GC_INIT) still overrides.
    if (!getenv("GC_INITIAL_HEAP_SIZE")) {
        size_t have = GC_get_heap_size();
        size_t want = (size_t)16 << 20;
        if (have < want) GC_expand_hp(want - have);
    }
    Sys_init(argc, argv);
    Random_init();          // seed the RNG from time+pid so each run differs
}

// Convert a boxed opaque value to String*.
// Handles three cases:
//   1. Tagged integer: pointer value <= 0xFFFFFFFF (inttoptr i32 -> i8*)
//   2. Any*: first 4 bytes are a valid AnyTag (0..ANY_NULL=8)
//   3. String*: first field is a heap pointer to char buffer
// The runtime type id of an untyped value (QT_NONE for null, inline ints
// and anything without a header) — safe on any i8*. Used by compiled code
// to dispatch a method call on an `Any` value.
uint32_t quirk_type_id_of(const void* p) { return quirk_type_of(p); }

void* quirk_alloc(uint32_t type_id, size_t size) {
    char* block = (char*)GC_malloc(sizeof(QuirkHeader) + (size ? size : 1));
    QuirkHeader* h = (QuirkHeader*)block;
    h->magic = QUIRK_HDR_MAGIC;
    h->type_id = type_id;
    return block + sizeof(QuirkHeader);
}

// QUIRK_CHECK_HEADERS=1: phase-1 coverage check. The untyped-value
// readers report every heap pointer that reaches them without a header
// (an allocation site not yet routed through quirk_alloc); a summary
// prints at exit. Reads p-8, so only meant for test runs.
static int quirk_hdr_check = -1;
static long quirk_hdr_seen = 0, quirk_hdr_missing = 0;
static void quirk_hdr_report(void) {
    fprintf(stderr, "[quirk-headers] %ld untyped pointers checked, %ld without header\n",
            quirk_hdr_seen, quirk_hdr_missing);
}
static void quirk_hdr_note(void* val, const char* where) {
    if (quirk_hdr_check < 0) {
        const char* e = getenv("QUIRK_CHECK_HEADERS");
        quirk_hdr_check = (e && *e && *e != '0');
        if (quirk_hdr_check) atexit(quirk_hdr_report);
    }
    if (!quirk_hdr_check || !val || (uintptr_t)val <= 0xFFFFFFFFUL) return;
    quirk_hdr_seen++;
    if (quirk_header_of(val)->magic != QUIRK_HDR_MAGIC) {
        if (quirk_hdr_missing++ < 8)
            fprintf(stderr, "[quirk-headers] no header: %p in %s (first word %08x)\n",
                    val, where, *(uint32_t*)val);
    }
}

// User struct registry (phase 2 of runtime type tags): generated code
// registers each struct's header type id with its name and its `__str`
// (or NULL) at startup, so untyped code can name and print struct values.
typedef String* (*QuirkStrFn)(void*);
typedef void* (*QuirkReflectFn)(void* self, int32_t op, const char* name, void** args);
typedef struct {
    const char* name; QuirkStrFn str;
    QuirkReflectFn reflect;          // fields / methods by name (quirk_reflect)
    const char* fields;              // "a,b,c"
    const char* methods;
    void* ctor;                      // Callable-ABI constructor thunk, or NULL
    const char* file;                // the source file declaring the struct
    const char* ancestors;           // its parent structs and theirs: type ids, "105,107" (`is` matches them too)
    const char* interfaces;          // its interfaces (and its parents'): names, "Named,Shown"
} QuirkTypeInfo;
static QuirkTypeInfo* quirk_types = NULL;
static uint32_t quirk_types_cap = 0;

void quirk_register_type(uint32_t type_id, const char* name, void* str_fn) {
    if (type_id < QT_STRUCT_BASE) return;
    uint32_t i = type_id - QT_STRUCT_BASE;
    if (i >= quirk_types_cap) {
        uint32_t cap = quirk_types_cap ? quirk_types_cap : 64;
        while (cap <= i) cap *= 2;
        quirk_types = (QuirkTypeInfo*)GC_realloc(quirk_types, cap * sizeof(QuirkTypeInfo));
        memset(quirk_types + quirk_types_cap, 0, (cap - quirk_types_cap) * sizeof(QuirkTypeInfo));
        quirk_types_cap = cap;
    }
    quirk_types[i].name = name;
    quirk_types[i].str = (QuirkStrFn)str_fn;
}

static QuirkTypeInfo* quirk_type_slot(uint32_t type_id);

// Generated per struct (Codegen emitReflectFunction), registered at startup.
void quirk_register_reflect(uint32_t type_id, void* fn, const char* fields, const char* methods,
                            void* ctor, const char* file) {
    QuirkTypeInfo* ti = quirk_type_slot(type_id);
    if (!ti) return;
    ti->reflect = (QuirkReflectFn)fn;
    ti->fields = fields;
    ti->methods = methods;
    ti->ctor = ctor;
    ti->file = file;
}

// Generated per struct with parents (Codegen): its parents and theirs —
// the structs' type ids ("105,107"), the interfaces' names ("Named,Shown")
// — what `is` also matches.
void quirk_register_ancestors(uint32_t type_id, const char* ids, const char* names) {
    QuirkTypeInfo* ti = quirk_type_slot(type_id);
    if (!ti) return;
    ti->ancestors = ids;
    ti->interfaces = names;
}

// Whether struct value `obj`'s type has interface `name` among its ancestors.
int quirk_has_interface(void* obj, const char* name) {
    QuirkTypeInfo* ti = quirk_type_slot(quirk_type_of(obj));
    if (!ti || !ti->interfaces || !name || !*name) return 0;
    size_t n = strlen(name);
    for (const char* p = ti->interfaces; *p; ) {
        const char* e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

extern int Core_Primitives_Quirk_isinstance(void* val, String* type_str);

// `val is S` for a user struct S (type id `id`, its name `name`): a struct
// value is one when its type is S or has S among its ancestors — by id, so
// two modules' `Item`s aren't each other; an Any holding one is looked
// into. Anything else: by name, as before (Core_Primitives_Quirk_isinstance).
int quirk_is_struct(void* val, uint32_t id, String* name) {
    void* v = val;
    if ((uintptr_t)v > 0xFFFFFFFFUL && quirk_type_of(v) == QT_ANY) v = ((Any*)v)->ptr;
    if ((uintptr_t)v > 0xFFFFFFFFUL) {
        uint32_t t = quirk_type_of(v);
        if (t >= QT_STRUCT_BASE) {
            if (t == id) return 1;
            QuirkTypeInfo* ti = quirk_type_slot(t);
            if (!ti || !ti->ancestors) return 0;
            for (const char* p = ti->ancestors; *p; ) {
                char* e = NULL;
                unsigned long a = strtoul(p, &e, 10);
                if (e == p) break;
                if ((uint32_t)a == id) return 1;
                if (*e != ',') break;
                p = e + 1;
            }
            return 0;
        }
    }
    return Core_Primitives_Quirk_isinstance(val, name);
}

// A new `name` struct (its constructor with no arguments), or NULL.
void* quirk_reflect_new(const char* name) {
    if (!name) return NULL;
    for (uint32_t i = 0; i < quirk_types_cap; i++) {
        QuirkTypeInfo* ti = &quirk_types[i];
        if (!ti->name || !ti->ctor || strcmp(ti->name, name) != 0) continue;
        typedef void* (*Ctor)(void*, void*, void*, void*, void*, void*, void*, void*, void*);
        void* n = QUIRK_NOARG;
        return ((Ctor)ti->ctor)(NULL, n, n, n, n, n, n, n, n);
    }
    return NULL;
}

// Type name / declaring file of a struct value ("" if not a struct).
const char* quirk_reflect_type_name(void* obj) {
    QuirkTypeInfo* ti = quirk_type_slot(quirk_type_of(obj));
    return ti && ti->name ? ti->name : "";
}
const char* quirk_reflect_file(void* obj) {
    QuirkTypeInfo* ti = quirk_type_slot(quirk_type_of(obj));
    return ti && ti->file ? ti->file : "";
}

static QuirkTypeInfo* quirk_type_slot(uint32_t type_id) {
    if (type_id < QT_STRUCT_BASE) return NULL;
    uint32_t i = type_id - QT_STRUCT_BASE;
    return (i < quirk_types_cap && quirk_types[i].name) ? &quirk_types[i] : NULL;
}

// op: 0 get, 1 set (args[0]), 2 call (args, n of them), 3 has field,
// 4 has method. QUIRK_NOARG when `obj` isn't a struct or lacks `name`.
void* quirk_reflect(void* obj, int32_t op, const char* name, void** args, int64_t n) {
    QuirkTypeInfo* ti = quirk_type_slot(quirk_type_of(obj));
    if (!ti || !ti->reflect || !name) return QUIRK_NOARG;
    // Padded with QUIRK_NOARG so a method's missing arguments take defaults.
    void* padded[64];
    int64_t k = 0;
    for (; k < n && k < 32; k++) padded[k] = args[k];
    for (; k < 64; k++) padded[k] = QUIRK_NOARG;
    return ti->reflect(obj, op, name, padded);
}

// An enum field set by reflection: `v` is a variant's name (a String) or
// its ordinal (an Int); `names` the variants, comma-separated. -1 if neither.
int32_t quirk_reflect_enum_ordinal(void* v, const char* names) {
    if (quirk_type_of(v) == QT_STRING) {
        String* s = (String*)v;
        const char* want = s->buffer ? s->buffer : "";
        size_t wl = strlen(want);
        int32_t i = 0;
        for (const char* p = names; p && *p; i++) {
            const char* e = strchr(p, ',');
            size_t len = e ? (size_t)(e - p) : strlen(p);
            if (len == wl && strncmp(p, want, len) == 0) return i;
            p = e ? e + 1 : NULL;
        }
        return -1;
    }
    int64_t n = quirk_opaque_to_int(v);
    int32_t count = names && *names ? 1 : 0;
    for (const char* p = names; p && *p; p++) if (*p == ',') count++;
    return (n >= 0 && n < count) ? (int32_t)n : -1;
}

// `for x in v` over an untyped value: what to go through, as a List — a
// List itself, a Map's keys, a Set's elements, else the characters of its
// text (as before: it was always the text, so `for it in m["k"]` over a
// List went through the characters of "[...]").
List* quirk_iterable_of(void* v) {
    extern void Core_Collections_List_List___init(List*);
    extern void Core_Collections_List_List_append(List*, void*);
    extern List* Core_Collections_Map_Map_keys(Map*);
    extern List* Core_Collections_Set_Set_to_list(Set*);
    uint32_t t = quirk_type_of(v);
    if (t == QT_LIST) return (List*)v;
    if (t == QT_MAP) return Core_Collections_Map_Map_keys((Map*)v);
    if (t == QT_SET) return Core_Collections_Set_Set_to_list((Set*)v);
    List* out = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(out);
    if (!v) return out;
    String* text = quirk_opaque_to_string(v);
    const unsigned char* p = (const unsigned char*)(text && text->buffer ? text->buffer : "");
    while (*p) {
        size_t n = 1;
        if (*p >= 0xF0) n = 4; else if (*p >= 0xE0) n = 3; else if (*p >= 0xC0) n = 2;
        char ch[5] = {0};
        size_t k = 0;
        for (; k < n && p[k]; k++) ch[k] = (char)p[k];
        Core_Collections_List_List_append(out, make_String(ch));
        p += k;
    }
    return out;
}

// Comma-separated field (which=0) or method (which=1) names of `obj`'s type.
const char* quirk_reflect_names(void* obj, int which) {
    QuirkTypeInfo* ti = quirk_type_slot(quirk_type_of(obj));
    if (!ti) return "";
    const char* s = which ? ti->methods : ti->fields;
    return s ? s : "";
}

static const QuirkTypeInfo* quirk_type_info(uint32_t type_id) {
    if (type_id < QT_STRUCT_BASE) return NULL;
    uint32_t i = type_id - QT_STRUCT_BASE;
    return (i < quirk_types_cap && quirk_types[i].name) ? &quirk_types[i] : NULL;
}

// Name for a headered value's type id (NULL for QT_NONE).
static const char* quirk_type_id_name(uint32_t t) {
    switch (t) {
        case QT_STRING:   return "String";
        case QT_CSTR:     return "String";
        case QT_LIST:     return "List";
        case QT_MAP:      return "Map";
        case QT_SET:      return "Set";
        case QT_TUPLE:    return "Tuple";
        case QT_CALLABLE: return "Callable";
        case QT_TASK:     return "Task";
        case QT_QUEUE:    return "Queue";
        case QT_BYTES:    return "Bytes";
        case QT_TYPE:     return "Type";
        case QT_FILE:     return "File";
        case QT_EXCEPTION: return "Exception";
        case QT_ITERATOR: return "Iterator";
        case QT_NONE:     return NULL;
        default: {
            const QuirkTypeInfo* ti = quirk_type_info(t);
            return ti ? ti->name : "Object";
        }
    }
}

// Stringify a headered, non-Any value by its type id.
static String* quirk_headered_to_string(void* val, uint32_t t) {
    switch (t) {
        case QT_STRING: { String* s = (String*)val; return s->buffer ? s : make_String("null"); }
        case QT_CSTR:   return make_String((const char*)val);
        case QT_LIST:   return Core_Collections_List_List___str((List*)val);
        case QT_MAP:    return Core_Collections_Map_Map___str((Map*)val);
        case QT_SET:    return Core_Collections_Set_Set___str((Set*)val);
        case QT_TUPLE:  return Core_Collections_Tuple_Tuple___str((Tuple*)val);
        case QT_QUEUE:  return Core_Collections_Queue_Queue___str((Queue*)val);
        case QT_BYTES:  return Core_Collections_Bytes_Bytes___str((Bytes*)val);
        default: break;
    }
    const QuirkTypeInfo* ti = quirk_type_info(t);
    if (ti && ti->str) {
        String* r = ti->str(val);
        if (r) return r;
    }
    const char* name = quirk_type_id_name(t);
    char buf[160];
    snprintf(buf, sizeof(buf), "<%s>", name ? name : "Object");
    return make_String(buf);
}

String* quirk_opaque_to_string(void* val) {
    quirk_hdr_note(val, "opaque_to_string");
    if (!val) return make_String("null");
    uintptr_t uval = (uintptr_t)val;
    // Case 1: tagged integer
    if (uval <= 0xFFFFFFFFUL) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", (int)uval);
        return make_String(buf);
    }
    // Case 2: Any* box
    if (quirk_is_any(val)) {
        return Core_Primitives_Any_to_string((Any*)val);
    }
    // Case 3: headered object — its type id says what it is.
    uint32_t t = quirk_type_of(val);
    if (t != QT_NONE) return quirk_headered_to_string(val, t);
    // Case 4: no header (selfhost values) — legacy guess: a String*.
    String* s = (String*)val;
    return (s->buffer) ? s : make_String("null");
}

// Coercion-friendly variant of quirk_opaque_to_string used at function-
// argument boundaries: when the value is *literally null* at runtime,
// return the null pointer (cast to String*) so the receiver's
// `s != null` guard keeps working. Other shapes route through the
// standard helper. The stringification-shaped callers (print, debug,
// collection display) still want `null → "null"` and stay on the
// original helper.
String* quirk_opaque_to_string_or_null(void* val) {
    if (!val) return NULL;
    return quirk_opaque_to_string(val);
}

// Display form of a typed String*: a null String (e.g. `s: String :=
// m.get(miss)`) prints as "null" instead of dereferencing NULL. Used by
// valueToString for print / write / interpolation.
String* quirk_string_display(String* s) {
    return s ? s : make_String("null");
}

// Unwrap an opaque value to its raw struct pointer. Used when a
// `Foo`-typed binding receives an `Any`-typed value (e.g.
// `t: Tuple = xs.get(0)` where the list stores Any-boxed tuples).
//
// Three shapes flow in:
//   - tagged-int (low 32 bits) → returns NULL, the caller's
//     binding will then store null/0 (Tuple/List/etc. annotations
//     against an Int are user error anyway).
//   - heap Any* (tag in range) → returns `Any->ptr`, the
//     underlying struct.
//   - raw struct pointer (List*/Map*/Tuple*/...) → returns val
//     unchanged.
// Int is 64-bit and checked: codegen calls this when `+` / `-` / `*`
// overflows. Thrown as RuntimeError (catchable as RuntimeError /
// Exception) until typing gains an OverflowError.
void quirk_int_overflow(const char* op, int64_t a, int64_t b) {
    char buf[200];
    snprintf(buf, sizeof(buf), "integer overflow: %lld %s %lld exceeds Int range (%lld..%lld)",
             (long long)a, op, (long long)b, (long long)INT64_MIN, (long long)INT64_MAX);
    quirk_throw_exception("RuntimeError", buf);
}

void* quirk_opaque_to_struct(void* val) {
    quirk_hdr_note(val, "to_struct");
    if (!val) return NULL;
    uintptr_t uval = (uintptr_t)val;
    if (uval <= 0xFFFFFFFFUL) return NULL;
    if (quirk_is_any(val)) {
        return ((Any*)val)->ptr;
    }
    return val;
}

// Coerce an opaque i8* (whatever shape it has) to an Int. Same
// heuristic as quirk_opaque_to_string but for the Int target:
//   null                 → 0       (legit "no value" fallback)
//   uval ≤ 0xFFFFFFFF    → (int32)uval, sign-extended  (inline Int — the
//                                     common case for list[i] of Ints)
//   Any*-tagged ANY_INT  → a->ival
//   Any*-tagged ANY_DOUBLE/CHAR/BOOL → coerce
//   Any*-tagged anything else → 0
// Used by field assignments / typed-walrus when the RHS is opaque.
int64_t quirk_opaque_to_int(void* val) {
    quirk_hdr_note(val, "to_int");
    if (!val) return 0;
    uintptr_t u = (uintptr_t)val;
    if (u <= 0xFFFFFFFFUL) return (int32_t)u;
    if (quirk_is_any(val)) {
        Any* a = (Any*)val;
        switch (a->tag) {
            case ANY_INT:
            case ANY_BOOL:
            case ANY_CHAR:   return a->ival;
            case ANY_DOUBLE: return (int64_t)a->dval;
            default:         return 0;
        }
    }
    return 0;
}

// `v == n` for an untyped `v` and an Int / Bool `n` (`v != false`,
// `x == 10`): equal only when `v` is a number (inline, or a boxed Int /
// Bool / Char / Double) of that value. A Map, List, String or struct read
// as an Int was 0, so `m["caps"] != false` was false for a Map there.
// (null is an inline 0, as before: the two are the same bits.)
int32_t quirk_opaque_eq_int(void* val, int64_t n) {
    uintptr_t u = (uintptr_t)val;
    if (u <= 0xFFFFFFFFUL) return (int64_t)(int32_t)u == n;
    if (!quirk_is_any(val)) return 0;
    Any* a = (Any*)val;
    switch (a->tag) {
        case ANY_INT:
        case ANY_BOOL:
        case ANY_CHAR:   return a->ival == n;
        case ANY_DOUBLE: return a->dval == (double)n;
        default:         return 0;
    }
}

double quirk_opaque_to_double(void* val);

// `Int(x)` / `Double(x)` on an untyped value: like quirk_opaque_to_int /
// _double, but a String (bare or boxed) is parsed — "12" → 12, and text
// that isn't a number raises ValueError, as `"x".to_int()` does.
int64_t quirk_convert_to_int(void* val) {
    if (quirk_type_of(val) == QT_STRING) return Core_String_String_to_int((String*)val);
    if (quirk_is_any(val) && ((Any*)val)->tag == ANY_STRING && ((Any*)val)->ptr)
        return Core_String_String_to_int((String*)((Any*)val)->ptr);
    return quirk_opaque_to_int(val);
}

double quirk_convert_to_double(void* val) {
    if (quirk_type_of(val) == QT_STRING) return Core_String_String_to_float((String*)val);
    if (quirk_is_any(val) && ((Any*)val)->tag == ANY_STRING && ((Any*)val)->ptr)
        return Core_String_String_to_float((String*)((Any*)val)->ptr);
    return quirk_opaque_to_double(val);
}

// See QUIRK_NOARG in types.h. Only its address matters.
char quirk_noarg_sentinel = 0;

// Truthiness of a lambda's opaque result, for List.filter / any / all /
// find. `false`, `0` and `0.0` are boxed (headered Any), not null, so a
// plain `!= NULL` test counted every result as true and filter kept
// everything. null, a boxed false / 0 / 0.0 → 0; anything else → 1.
int32_t quirk_opaque_truthy(void* val) {
    if (!val) return 0;
    if ((uintptr_t)val <= 0xFFFFFFFFUL) return 1;        // inline Int (never 0)
    if (quirk_is_any(val)) {
        Any* a = (Any*)val;
        switch (a->tag) {
            case ANY_INT:
            case ANY_BOOL:
            case ANY_CHAR:   return a->ival != 0;
            case ANY_DOUBLE: return a->dval != 0.0;
            default:         return a->ptr != NULL;
        }
    }
    return 1;                                            // an object
}

double quirk_opaque_to_double(void* val) {
    quirk_hdr_note(val, "to_double");
    if (!val) return 0.0;
    uintptr_t u = (uintptr_t)val;
    if (u <= 0xFFFFFFFFUL) return (double)(int32_t)u;
    if (quirk_is_any(val)) {
        Any* a = (Any*)val;
        switch (a->tag) {
            case ANY_DOUBLE: return a->dval;
            case ANY_INT:
            case ANY_BOOL:
            case ANY_CHAR:   return (double)a->ival;
            default:         return 0.0;
        }
    }
    return 0.0;
}

// Generic Any → struct* coercion for the non-String collection types
// (List, Map, Tuple, Callable). Throws TypeError when the runtime value
// can't possibly be the expected struct — e.g. an Int laundered through
// `Any` arriving at a `: List` parameter. Without this, the v2.2.7
// String fix's twin hazard surfaced as a SIGSEGV at the first method
// dispatch (the receiver bitcast a tagged-int pointer to a real struct
// pointer and dereferenced address 42 or similar).
//
//   null in                → null out (preserves legit nullability)
//   uval ≤ 0xFFFFFFFF      → tagged int  → throw TypeError
//   Any*-tagged (0..NULL)  → matching tag: unwrap; else: throw TypeError
//   otherwise              → assume direct struct ptr (the common case;
//                            the low 32 bits of a real heap pointer are
//                            ~always above the AnyTag range, so the
//                            heuristic is safe in practice)
//
// `type_name` is purely for the error message — e.g. "List", "Map".
// Untagged variant for struct types without a dedicated AnyTag
// (Set, Queue, File, user-defined structs). Rejects the two
// obviously-wrong opaque shapes (tagged int, Any* heap wrap) but
// trusts the "direct struct ptr" path — the same heuristic the
// String / List / Map / Tuple / Callable unwraps use, minus the
// per-tag validation. Without this, an Any-laundered Int into a
// `: Set` slot used to land at address 42 and SIGSEGV on .length().
// Shape-aware equality on two opaque i8* pointers. Used by codegen
// when both sides of `==`/`!=` arrive as i8* (no struct-type info
// from the LLVM type alone) — e.g. comparing two generic-field
// reads from a `Box[T]`. Without this the codegen path would fall
// back to raw pointer equality, so two `Box[String]` values with
// equal string contents but distinct heap allocations would compare
// false. Routes through `Core_String_String___eq` for the common
// two-Strings case; otherwise compares as tagged ints (raw uintptr).
extern int Core_String_String___eq(String* self, String* other);
int32_t quirk_opaque_eq(void* a, void* b) {
    quirk_hdr_note(a, "eq"); quirk_hdr_note(b, "eq");
    if (a == b) return 1;                 // bit-identical (incl both-null)
    if (!a || !b) return 0;
    uintptr_t ua = (uintptr_t)a, ub = (uintptr_t)b;
    // Tagged-int range: compare raw values.
    int aTagged = ua <= 0xFFFFFFFFUL;
    int bTagged = ub <= 0xFFFFFFFFUL;
    if (aTagged && bTagged) return ua == ub;
    if (aTagged != bTagged) {
        // An inline Int against a boxed one (JSON parses numbers into
        // boxes): compare the values.
        void* boxed = aTagged ? b : a;
        if (quirk_type_of(boxed) == QT_ANY && ((Any*)boxed)->tag == ANY_INT)
            return quirk_opaque_to_int(a) == quirk_opaque_to_int(b);
        return 0;
    }
    // Both heap-pointers. Check Any* tag — if both ANY_*, compare ival.
    if (quirk_is_any(a) && quirk_is_any(b)) {
        Any* aa = (Any*)a; Any* ab = (Any*)b;
        if (aa->tag != ab->tag) return 0;
        switch (aa->tag) {
            case ANY_INT:
            case ANY_BOOL:
            case ANY_CHAR: return aa->ival == ab->ival;
            case ANY_DOUBLE: return aa->dval == ab->dval;
            default: return aa->ptr == ab->ptr;
        }
    }
    // Headered values: equal contents only for two Strings; any other
    // pair of distinct objects is unequal (identity was checked above).
    // Reading a struct as a String here dereferenced its first field.
    uint32_t ta = quirk_type_of(a), tb = quirk_type_of(b);
    if (ta != QT_NONE || tb != QT_NONE) {
        int sa = (ta == QT_STRING || ta == QT_CSTR), sb = (tb == QT_STRING || tb == QT_CSTR);
        if (sa && sb) {
            const char* xa = (ta == QT_CSTR) ? (const char*)a : ((String*)a)->buffer;
            const char* xb = (tb == QT_CSTR) ? (const char*)b : ((String*)b)->buffer;
            return xa && xb && strcmp(xa, xb) == 0;
        }
        if ((ta == QT_STRING && tb == QT_NONE) || (ta == QT_NONE && tb == QT_STRING))
            return Core_String_String___eq((String*)a, (String*)b);
        // Collections compare by contents (recursively): `[1, 2] == [1, 2]`,
        // `{"a": [1]} == {"a": [1]}`. They compared identity, so two equal
        // lists were never `==`.
        if (ta == tb && (ta == QT_LIST || ta == QT_TUPLE)) {
            int64_t na = (ta == QT_LIST) ? ((List*)a)->size : ((Tuple*)a)->size;
            int64_t nb = (ta == QT_LIST) ? ((List*)b)->size : ((Tuple*)b)->size;
            void** da = (ta == QT_LIST) ? ((List*)a)->data : ((Tuple*)a)->data;
            void** db = (ta == QT_LIST) ? ((List*)b)->data : ((Tuple*)b)->data;
            if (na != nb) return 0;
            for (int64_t i = 0; i < na; i++)
                if (!quirk_opaque_eq(da[i], db[i])) return 0;
            return 1;
        }
        if (ta == tb && ta == QT_BYTES)
            return Core_Collections_Bytes_Bytes___eq((Bytes*)a, (Bytes*)b);
        if (ta == tb && ta == QT_MAP) {
            Map* ma = (Map*)a; Map* mb = (Map*)b;
            if (ma->size != mb->size) return 0;
            for (int64_t i = 0; i < ma->order_size; i++) {
                MapEntry* e = &ma->entries[i];
                if (!e->is_occupied) continue;
                MapEntry* o = Map__lookup(mb, e->key, e->key_len);
                if (!o || !quirk_opaque_eq(e->value, o->value)) return 0;
            }
            return 1;
        }
        if (ta == tb && ta == QT_SET) {
            Set* sa = (Set*)a; Set* sb = (Set*)b;
            if (sa->size != sb->size) return 0;
            for (int64_t i = 0; i < sa->order_size; i++)
                if (sa->entries[i].is_occupied && !Core_Collections_Set_Set_has(sb, sa->entries[i].value))
                    return 0;
            return 1;
        }
        return 0;
    }
    // Neither has a header (selfhost values): legacy String-shape eq.
    return Core_String_String___eq((String*)a, (String*)b);
}

// `a <op> b` when neither side's type is known at compile time — List
// elements, Map values, a reduce accumulator. Codegen used to decode both
// as Ints, so [1.5, 2.5].sum() was 3 and ws[0] + ws[1] on Strings was 0.
// Decided here from the values: `+` with a String concatenates; a Double
// on either side computes in floating point; otherwise checked Int math.
// op: 0 `+`, 1 `-`, 2 `*`, 3 `/`, 4 `%`. Returns an untyped value.
extern String* Core_String_String___add(String* self, String* other);
extern void quirk_throw_exception(const char* type_name, const char* message);
void* quirk_int_to_opaque(int64_t v);
static int quirk_opaque_is_double(void* v) {
    return v && (uintptr_t)v > 0xFFFFFFFFUL && quirk_is_any(v) && ((Any*)v)->tag == ANY_DOUBLE;
}
static int quirk_opaque_is_string(void* v) {
    uint32_t t = quirk_type_of(v);
    return t == QT_STRING || t == QT_CSTR;
}
void* quirk_opaque_binop(int32_t op, void* a, void* b) {
    if (op == 0 && (quirk_opaque_is_string(a) || quirk_opaque_is_string(b)))
        return Core_String_String___add(quirk_opaque_to_string(a), quirk_opaque_to_string(b));
    if (quirk_opaque_is_double(a) || quirk_opaque_is_double(b)) {
        double x = quirk_opaque_to_double(a), y = quirk_opaque_to_double(b), r = 0;
        switch (op) {
            case 0: r = x + y; break;
            case 1: r = x - y; break;
            case 2: r = x * y; break;
            case 3: r = x / y; break;
            case 4: r = fmod(x, y); break;
        }
        return Core_Primitives_Any_box_double(r);
    }
    int64_t x = quirk_opaque_to_int(a), y = quirk_opaque_to_int(b), r = 0;
    switch (op) {
        case 0: if (__builtin_add_overflow(x, y, &r)) quirk_int_overflow("+", x, y); break;
        case 1: if (__builtin_sub_overflow(x, y, &r)) quirk_int_overflow("-", x, y); break;
        case 2: if (__builtin_mul_overflow(x, y, &r)) quirk_int_overflow("*", x, y); break;
        case 3:
        case 4:
            if (y == 0) quirk_throw_exception("ZeroDivisionError",
                                              op == 3 ? "integer division by zero" : "integer modulo by zero");
            r = (op == 3) ? x / y : x % y;
            break;
    }
    return quirk_int_to_opaque(r);
}

// Three-way compare (<0, 0, >0) of two untyped values, for `<` / `>` /
// `<=` / `>=` when neither side's type is known: Strings by text, a
// Double on either side in floating point, otherwise as Ints.
int32_t quirk_opaque_cmp(void* a, void* b) {
    if (quirk_opaque_is_string(a) && quirk_opaque_is_string(b)) {
        const char* x = quirk_opaque_to_string(a)->buffer;
        const char* y = quirk_opaque_to_string(b)->buffer;
        return strcmp(x ? x : "", y ? y : "");
    }
    if (quirk_opaque_is_double(a) || quirk_opaque_is_double(b)) {
        double x = quirk_opaque_to_double(a), y = quirk_opaque_to_double(b);
        return (x > y) - (x < y);
    }
    int64_t x = quirk_opaque_to_int(a), y = quirk_opaque_to_int(b);
    return (x > y) - (x < y);
}

void* quirk_opaque_check_struct_or_null(void* val, const char* type_name) {
    quirk_hdr_note(val, "check_struct_or_null");
    if (!val) return NULL;
    uintptr_t u = (uintptr_t)val;
    if (u <= 0xFFFFFFFFUL) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "expected %s but got Int (laundered through Any-typed parameter)",
                 type_name ? type_name : "<struct>");
        quirk_throw_exception("TypeError", buf);
        return NULL;
    }
    if (quirk_is_any(val)) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "expected %s but got Any-wrapped value",
                 type_name ? type_name : "<struct>");
        quirk_throw_exception("TypeError", buf);
        return NULL;
    }
    return val;
}

void* quirk_opaque_unwrap_or_null(void* val, int32_t expected_tag,
                                  const char* type_name) {
    quirk_hdr_note(val, "unwrap");
    if (!val) return NULL;
    uintptr_t u = (uintptr_t)val;
    if (u <= 0xFFFFFFFFUL) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "expected %s but got Int (laundered through Any-typed parameter)",
                 type_name ? type_name : "<struct>");
        quirk_throw_exception("TypeError", buf);
        return NULL;  // unreachable
    }
    if (quirk_is_any(val)) {
        Any* a = (Any*)val;
        if (a->tag == expected_tag) return a->ptr;
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "expected %s but got differently-tagged Any value",
                 type_name ? type_name : "<struct>");
        quirk_throw_exception("TypeError", buf);
        return NULL;  // unreachable
    }
    return val;
}

// `v == null` for an untyped value: the null pointer, or a boxed null (what
// json.loads gives for `null`). An inline Int is never null (0 is boxed).
int32_t quirk_is_nullish(void* v) {
    if (!v) return 1;
    if ((uintptr_t)v <= 0xFFFFFFFFUL) return 0;
    if (quirk_is_any(v)) return ((Any*)v)->tag == ANY_NULL;
    return 0;
}

// Unbox an opaque i8* / Any* / tagged-int to a C boolean (0 or 1).
// Used by toBool() for Callable return values and any opaque condition.
int32_t quirk_any_as_bool(void* val) {
    if (!val) return 0;
    uintptr_t uval = (uintptr_t)val;
    if (uval <= 0xFFFFFFFFUL) return uval != 0;  // tagged int: 0 = false
    if (quirk_is_any(val)) {
        Any* a = (Any*)val;
        switch (a->tag) {
            case ANY_BOOL:   return a->ival != 0;
            case ANY_INT:    return a->ival != 0;
            case ANY_DOUBLE: return a->dval != 0.0;
            case ANY_NULL:   return 0;
            default:         return a->ptr != NULL;
        }
    }
    return 1;  // non-null non-Any pointer = truthy
}

// Print a boxed opaque value (i8* returned from Any-typed methods like map.get).
void quirk_print_opaque(void* val) {
    String* s = quirk_opaque_to_string(val);
    printf("%s\n", s->buffer ? s->buffer : "");
}

// print()'s separators and line ending.
void quirk_print_text(const char* s) {
    if (s) fputs(s, stdout);
}

// The same without the newline (print() writes its own separators).
void quirk_print_opaque_bare(void* val) {
    String* s = quirk_opaque_to_string(val);
    fputs(s->buffer ? s->buffer : "", stdout);
}

// `x[key]` on an untyped value (a List's element, a Callable's argument,
// Map.get): look it up by what the value is — List / Tuple by index, Map
// by key, String by character. It was compiled as a raw pointer read, so
// `rows[1][0]` returned garbage. Anything else can't be indexed.
String* quirk_opaque_get_type(void* val);

// `x[key] = value` on an untyped value: List by index, Map by key.
void quirk_opaque_set_index(void* obj, void* key, void* value) {
    extern void quirk_throw_exception(const char* type_name, const char* message);
    if (!obj || (uintptr_t)obj <= 0xFFFFFFFFUL) {
        quirk_throw_exception("TypeError", "this value can't be assigned with [ ]");
        return;
    }
    void* target = obj;
    if (quirk_is_any(obj) && ((Any*)obj)->tag == ANY_PTR && ((Any*)obj)->ptr) target = ((Any*)obj)->ptr;
    switch (quirk_type_of(target)) {
        case QT_LIST:
            Core_Collections_List_List___set((List*)target, quirk_opaque_to_int(key), value);
            return;
        case QT_MAP: {
            String* k = (quirk_type_of(key) == QT_STRING) ? (String*)key : quirk_opaque_to_string(key);
            Core_Collections_Map_Map_put((Map*)target, k, value);
            return;
        }
        default: break;
    }
    String* t = quirk_opaque_get_type(obj);
    char msg[160];
    snprintf(msg, sizeof msg, "a %s value can't be assigned with [ ]", t && t->buffer ? t->buffer : "?");
    quirk_throw_exception("TypeError", msg);
}

void* quirk_opaque_index(void* obj, void* key) {
    extern void quirk_throw_exception(const char* type_name, const char* message);
    if (!obj) { quirk_throw_exception("TypeError", "can't index null"); return NULL; }
    if ((uintptr_t)obj <= 0xFFFFFFFFUL) { quirk_throw_exception("TypeError", "an Int can't be indexed"); return NULL; }
    void* target = obj;
    if (quirk_is_any(obj) && ((Any*)obj)->tag == ANY_PTR && ((Any*)obj)->ptr) target = ((Any*)obj)->ptr;
    switch (quirk_type_of(target)) {
        case QT_LIST:
            return Core_Collections_List_List___get((List*)target, quirk_opaque_to_int(key));
        case QT_TUPLE: {
            extern void* Core_Collections_Tuple_Tuple___get(Tuple* t, int64_t i);
            return Core_Collections_Tuple_Tuple___get((Tuple*)target, quirk_opaque_to_int(key));
        }
        case QT_MAP: {
            String* k = (quirk_type_of(key) == QT_STRING) ? (String*)key : quirk_opaque_to_string(key);
            return Core_Collections_Map_Map___get((Map*)target, k);
        }
        case QT_STRING: {
            extern String* quirk_string_char_at(String* s, int64_t i);
            return quirk_string_char_at((String*)target, quirk_opaque_to_int(key));
        }
        default: break;
    }
    String* t = quirk_opaque_get_type(obj);
    char msg[160];
    snprintf(msg, sizeof msg, "a %s value can't be indexed with [ ]", t && t->buffer ? t->buffer : "?");
    quirk_throw_exception("TypeError", msg);
    return NULL;
}

// `x.length()` with `x` untyped (7.112.0): its own length by its type —
// a List's items, a Map's / Set's entries, a String's characters... It was
// compiled as String.length(), so a List was turned into its text first
// ("[1, 2, 3]": 9). Another type: its text's length, as before.
int64_t quirk_opaque_length(void* obj) {
    extern int64_t Core_String_String_length(String* self);
    extern int64_t Core_Collections_Bytes_Bytes_length(Bytes* self);
    if (!obj) return 0;                      // (as String's methods: null-safe, a Map.get miss)
    void* target = obj;
    if ((uintptr_t)obj > 0xFFFFFFFFUL && quirk_is_any(obj) && ((Any*)obj)->tag == ANY_PTR && ((Any*)obj)->ptr)
        target = ((Any*)obj)->ptr;
    if ((uintptr_t)target > 0xFFFFFFFFUL) {
        switch (quirk_type_of(target)) {
            case QT_LIST:   return ((List*)target)->size;
            case QT_TUPLE:  return ((Tuple*)target)->size;
            case QT_MAP:    return ((Map*)target)->size;
            case QT_SET:    return ((Set*)target)->size;
            case QT_QUEUE:  return ((Queue*)target)->size;
            case QT_BYTES:  return Core_Collections_Bytes_Bytes_length((Bytes*)target);
            case QT_STRING: return Core_String_String_length((String*)target);
            default: break;
        }
    }
    return Core_String_String_length(quirk_opaque_to_string(obj));
}

// Return the type name of an opaque i8* value — safe version of Core_Primitives_Any_get_type
// that handles tagged integers without dereferencing invalid addresses.
String* quirk_opaque_get_type(void* val) {
    quirk_hdr_note(val, "get_type");
    if (!val) return make_String("Null");
    uintptr_t uval = (uintptr_t)val;
    if (uval <= 0xFFFFFFFFUL) return make_String("Int");
    if (quirk_is_any(val))
        return Core_Primitives_Any_get_type((Any*)val);
    const char* name = quirk_type_id_name(quirk_type_of(val));
    if (name) return make_String(name);
    // No header (selfhost values): assume String*, the most common case.
    return make_String("String");
}

// ============================================================
//  Backed Enum lookup / value getter helpers.
//
//  `enum Gender(String) { Male, Female = "F", Other }` compiles to:
//   - the existing i32-ordinal codegen (Male=0, Female=1, Other=2)
//   - a packed values blob:  "Male\0F\0Other\0"
//   - a count: 3
//   - a name: "Gender" (used in error messages)
//
//  `Gender("F")` emits a call to quirk_enum_lookup_str — returns 1
//  (Female), or throws ValueError if no variant matches.
//
//  `g.value` (where g: Gender) emits a call to quirk_enum_value_str —
//  given the ordinal, returns the variant's backing String*.
//
//  Same shape for Int-backed enums (`enum Status(Int) { OK=200,
//  NotFound=404 }`) — packed is a plain int32_t[].
// ============================================================

// Walk the packed null-separated list, returning the index of the
// matching entry, or -1 if none. `packed` is laid out as
// "<v0>\0<v1>\0...<vN-1>\0".
static int32_t enum_str_index_of(const char* needle, const char* packed, int32_t count) {
    if (!needle || !packed) return -1;
    const char* p = packed;
    for (int32_t i = 0; i < count; i++) {
        if (strcmp(needle, p) == 0) return i;
        p += strlen(p) + 1;
    }
    return -1;
}

extern void quirk_throw_exception(const char* type_name, const char* message);

// `EnumName.values` — eagerly materialise the enum's backing values
// as a List. String-backed and unbacked enums share the same packed
// blob format (`"v0\0v1\0...\0"`) so one helper covers both.
List* quirk_enum_values_str(const char* packed, int32_t count) {
    List* lst = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(lst);
    if (!packed) return lst;
    const char* p = packed;
    for (int32_t i = 0; i < count; i++) {
        Core_Collections_List_List_append(lst, make_String(p));
        p += strlen(p) + 1;
    }
    return lst;
}

// An Int as an untyped (i8*) value — the encoding codegen's
// encodeUntypedInt emits: inline in the pointer when it fits in 32 bits
// (pointer value <= 0xFFFFFFFF; quirk_opaque_to_int sign-extends it
// back), otherwise — and for 0, which inline would be null — a headered
// Any box.
// `f(...)` where `f` is an untyped value: it must be a Callable (or an
// Any boxing one). Returns the Callable*, else raises TypeError.
void* quirk_expect_callable(void* v) {
    uint32_t t = quirk_type_of(v);
    if (t == QT_CALLABLE) return v;
    if (t == QT_ANY || (v && quirk_is_any(v))) {
        Any* a = (Any*)v;
        if (a->tag == ANY_CALLABLE && a->ptr) return a->ptr;
    }
    quirk_throw_exception("TypeError", v ? "this value isn't a function, so it can't be called"
                                         : "null isn't a function, so it can't be called");
    return NULL;
}

// An untyped value whose fields / methods are looked up at run time: an Any
// boxing a struct (`x: Any = Holder()`) gives the struct; else v itself.
void* quirk_unwrap_any_obj(void* v) {
    if (v && quirk_type_of(v) == QT_ANY) {             // (a box by its header: never a guess)
        Any* a = (Any*)v;
        if (a->tag == ANY_PTR && a->ptr) return a->ptr;
    }
    return v;
}

// An untyped value going into a Callable slot: an Any boxing a function
// gives the function; anything else is left as it is.
void* quirk_unwrap_callable(void* v) {
    if (v && quirk_type_of(v) == QT_ANY) {             // (a box by its header: never a guess)
        Any* a = (Any*)v;
        if (a->tag == ANY_CALLABLE && a->ptr) return a->ptr;
    }
    return v;
}

// `Callable(x)`: x as a Callable (see quirk_expect_callable); null stays null.
void* quirk_to_callable(void* v) {
    if (!v) return NULL;
    return quirk_expect_callable(v);
}

void* quirk_int_to_opaque(int64_t v) {
    if (v != 0 && v >= INT32_MIN && v <= INT32_MAX)
        return (void*)(uintptr_t)(uint32_t)(int32_t)v;
    return Core_Primitives_Any_box_int(v);
}

// `EnumName.variants` — eagerly builds the List [0, 1, ..., count-1]
// of variant ordinals, each encoded like any untyped Int.
List* quirk_enum_variants(int32_t count) {
    List* lst = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(lst);
    for (int32_t i = 0; i < count; i++)
        Core_Collections_List_List_append(lst, quirk_int_to_opaque(i));
    return lst;
}

List* quirk_enum_values_int(const int64_t* packed, int32_t count) {
    List* lst = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(lst);
    if (!packed) return lst;
    for (int32_t i = 0; i < count; i++)
        Core_Collections_List_List_append(lst, quirk_int_to_opaque(packed[i]));
    return lst;
}

// Safe variants of the lookup helpers: return NULL on miss instead
// of throwing. Hit case returns a heap-Any-boxed Int (the ordinal),
// so callers can `match result { case null => ... case _ => ... }`
// or `result ?? default`. Box_int already lives in core/any.c (the
// unity build pulled it in above), so no extern is needed.
void* quirk_enum_parse_str(String* query, const char* packed, int32_t count) {
    const char* q = (query && query->buffer) ? query->buffer : "";
    int32_t idx = enum_str_index_of(q, packed, count);
    if (idx < 0) return NULL;
    return Core_Primitives_Any_box_int(idx);
}

void* quirk_enum_parse_int(int64_t query, const int64_t* packed, int32_t count) {
    for (int32_t i = 0; i < count; i++) {
        if (packed[i] == query) return Core_Primitives_Any_box_int(i);
    }
    return NULL;
}

int32_t quirk_enum_lookup_str(String* query, const char* packed,
                              int32_t count, const char* enum_name) {
    const char* q = (query && query->buffer) ? query->buffer : "";
    int32_t idx = enum_str_index_of(q, packed, count);
    if (idx >= 0) return idx;
    char buf[256];
    snprintf(buf, sizeof(buf), "'%s' is not a valid %s",
             q, enum_name ? enum_name : "enum");
    quirk_throw_exception("ValueError", buf);
    return -1;  // unreachable
}

int32_t quirk_enum_lookup_double(double query, const double* packed,
                                 int32_t count, const char* enum_name) {
    for (int32_t i = 0; i < count; i++) {
        // Exact double equality is fine here because the packed values
        // come from compile-time literals; the user's query is whatever
        // they passed at the call site. Standard FP-equality pitfalls
        // (NaN != NaN, 0.0 vs -0.0) carry through with the same caveats
        // any Quirk `==` comparison has.
        if (packed[i] == query) return i;
    }
    char buf[80];
    snprintf(buf, sizeof(buf), "%g is not a valid %s",
             query, enum_name ? enum_name : "enum");
    quirk_throw_exception("ValueError", buf);
    return -1;
}

void* quirk_enum_parse_double(double query, const double* packed, int32_t count) {
    for (int32_t i = 0; i < count; i++) {
        if (packed[i] == query) return Core_Primitives_Any_box_int(i);
    }
    return NULL;
}

double quirk_enum_value_double(int32_t ordinal, const double* packed, int32_t count) {
    if (ordinal < 0 || ordinal >= count || !packed) return 0.0;
    return packed[ordinal];
}

// Same packed array gets walked for `EnumName.values` on a Double-
// backed enum — each entry boxes as ANY_DOUBLE so the resulting List
// can be iterated and the elements `n: Double := list.get(i)`-unboxed
// the same way Int-backed enums work.
List* quirk_enum_values_double(const double* packed, int32_t count) {
    List* lst = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(lst);
    if (!packed) return lst;
    for (int32_t i = 0; i < count; i++) {
        // Heap-Any wrap so the value carries its tag through the List.
        Any* a = (Any*)quirk_alloc(QT_ANY, sizeof(Any));
        a->tag = ANY_DOUBLE;
        a->ival = 0;
        a->dval = packed[i];
        a->ptr  = NULL;
        Core_Collections_List_List_append(lst, a);
    }
    return lst;
}

int32_t quirk_enum_lookup_int(int64_t query, const int64_t* packed,
                              int32_t count, const char* enum_name) {
    for (int32_t i = 0; i < count; i++) {
        if (packed[i] == query) return i;
    }
    char buf[96];
    snprintf(buf, sizeof(buf), "%lld is not a valid %s",
             (long long)query, enum_name ? enum_name : "enum");
    quirk_throw_exception("ValueError", buf);
    return -1;
}

// `ordinal` is in-range by construction (it came from typed enum codegen).
// `packed` holds the variant's backing values; this just extracts the
// right slice. Out-of-range returns a safe default rather than UB.
String* quirk_enum_value_str(int32_t ordinal, const char* packed, int32_t count) {
    if (ordinal < 0 || ordinal >= count || !packed) return make_String("");
    const char* p = packed;
    for (int32_t i = 0; i < ordinal; i++) p += strlen(p) + 1;
    return make_String(p);
}

int64_t quirk_enum_value_int(int32_t ordinal, const int64_t* packed, int32_t count) {
    if (ordinal < 0 || ordinal >= count || !packed) return 0;
    return packed[ordinal];
}