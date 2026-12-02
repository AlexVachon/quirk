// Bytes (7.94.0): a mutable sequence of bytes (0-255), like Python's
// bytearray. Its elements are Ints; `b[i]`, `b[i] = v`, `b[a:b]`, `+`, `*`,
// `==`, `in`, `for x in b`. A String's exact bytes: `s.bytes()`; back to
// text: `b.decode()`. The buffer is GC memory (atomic: no pointers in it).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../types.h"

extern void quirk_throw_exception(const char* type_name, const char* message);
extern int64_t quirk_opaque_to_int(void* val);
void* quirk_int_to_opaque(int64_t v);
extern void* GC_malloc_atomic(size_t n);
String* make_String_len(char* raw_buffer, int64_t len);   // (takes the buffer)

static void Bytes__reserve(Bytes* self, int64_t need) {
    if (need <= self->capacity) return;
    int64_t cap = self->capacity < 16 ? 16 : self->capacity;
    while (cap < need) cap *= 2;
    uint8_t* data = (uint8_t*)GC_malloc_atomic((size_t)cap);
    if (self->length > 0) memcpy(data, self->data, (size_t)self->length);
    self->data = data;
    self->capacity = cap;
}

static uint8_t Bytes__byte(int64_t v) {
    if (v < 0 || v > 255) {
        char buf[96];
        snprintf(buf, sizeof buf, "a byte must be in 0..255, got %lld", (long long)v);
        quirk_throw_exception("ValueError", buf);
    }
    return (uint8_t)v;
}

static void Bytes__put(Bytes* self, const uint8_t* src, int64_t n) {
    if (n <= 0) return;
    Bytes__reserve(self, self->length + n);
    memmove(self->data + self->length, src, (size_t)n);
    self->length += n;
}

Bytes* quirk_bytes_new(const uint8_t* src, int64_t n) {
    Bytes* b = (Bytes*)quirk_alloc(QT_BYTES, sizeof(Bytes));
    b->data = NULL; b->length = 0; b->capacity = 0;
    Bytes__put(b, src, n);
    return b;
}

static int Bytes__is(void* p) {
    return p && (uintptr_t)p > 0xFFFFFFFFUL && quirk_type_of(p) == QT_BYTES;
}

// ===== LIFECYCLE =====

// Bytes(): empty. Bytes([0x81, 0, 255]): those bytes. Bytes(4): 4 zero
// bytes. Bytes("text"): its bytes (UTF-8). Bytes(other): a copy.
void Core_Collections_Bytes_Bytes___init(Bytes* self, void* values) {
    self->data = NULL; self->length = 0; self->capacity = 0;
    if (!values) return;
    uint32_t t = ((uintptr_t)values > 0xFFFFFFFFUL) ? quirk_type_of(values) : QT_NONE;
    if (t == QT_BYTES) {
        Bytes* o = (Bytes*)values;
        Bytes__put(self, o->data, o->length);
    } else if (t == QT_STRING) {
        String* s = (String*)values;
        if (s->buffer) Bytes__put(self, (const uint8_t*)s->buffer, s->length);
    } else if (t == QT_CSTR) {
        const char* s = (const char*)values;
        Bytes__put(self, (const uint8_t*)s, (int64_t)strlen(s));
    } else if (t == QT_LIST) {
        List* l = (List*)values;
        Bytes__reserve(self, l->size);
        for (int64_t i = 0; i < l->size; i++) self->data[i] = Bytes__byte(quirk_opaque_to_int(l->data[i]));
        self->length = l->size;
    } else {
        int64_t n = quirk_opaque_to_int(values);
        if (n < 0) quirk_throw_exception("ValueError", "Bytes(n): n can't be negative");
        Bytes__reserve(self, n);
        if (n > 0) memset(self->data, 0, (size_t)n);
        self->length = n;
    }
}

void Core_Collections_Bytes_Bytes___del(Bytes* self) { (void)self; }

// ===== QUERY =====

int64_t Core_Collections_Bytes_Bytes_length(Bytes* self) { return self ? self->length : 0; }
int Core_Collections_Bytes_Bytes_is_empty(Bytes* self) { return !self || self->length == 0; }

static int64_t Bytes__index(Bytes* self, int64_t i) {
    int64_t n = self ? self->length : 0;
    int64_t k = i < 0 ? i + n : i;
    if (k < 0 || k >= n) {
        char buf[96];
        snprintf(buf, sizeof buf, "Bytes index %lld out of range (length %lld)", (long long)i, (long long)n);
        quirk_throw_exception("IndexError", buf);
    }
    return k;
}

int64_t Core_Collections_Bytes_Bytes___get(Bytes* self, int64_t i) {
    return self->data[Bytes__index(self, i)];
}

void Core_Collections_Bytes_Bytes___set(Bytes* self, int64_t i, int64_t v) {
    int64_t k = Bytes__index(self, i);
    self->data[k] = Bytes__byte(v);
}

// b[start:end] — negative counts from the end, out-of-range clamps (as List).
Bytes* Core_Collections_Bytes_Bytes_slice(Bytes* self, int64_t start, int64_t end) {
    int64_t n = self ? self->length : 0;
    if (start < 0) start += n;
    if (end < 0) end += n;
    if (start < 0) start = 0;
    if (end > n) end = n;
    if (start > end) start = end;
    return quirk_bytes_new(self ? self->data + start : NULL, end - start);
}

int64_t Core_Collections_Bytes_Bytes_find(Bytes* self, Bytes* sub, int64_t start) {
    int64_t n = self ? self->length : 0, m = sub ? sub->length : 0;
    if (start < 0) start += n;
    if (start < 0) start = 0;
    for (int64_t i = start; i + m <= n; i++)
        if (m == 0 || memcmp(self->data + i, sub->data, (size_t)m) == 0) return i;
    return -1;
}

// `x in b`: a byte value (Int), or a run of bytes (Bytes).
int Core_Collections_Bytes_Bytes_contains(Bytes* self, void* x) {
    if (Bytes__is(x)) return Core_Collections_Bytes_Bytes_find(self, (Bytes*)x, 0) >= 0;
    int64_t v = quirk_opaque_to_int(x);
    if (!self || v < 0 || v > 255) return 0;
    return memchr(self->data, (int)v, (size_t)self->length) != NULL;
}

int Core_Collections_Bytes_Bytes_startswith(Bytes* self, Bytes* p) {
    int64_t n = self ? self->length : 0, m = p ? p->length : 0;
    return m <= n && (m == 0 || memcmp(self->data, p->data, (size_t)m) == 0);
}

int Core_Collections_Bytes_Bytes_endswith(Bytes* self, Bytes* p) {
    int64_t n = self ? self->length : 0, m = p ? p->length : 0;
    return m <= n && (m == 0 || memcmp(self->data + n - m, p->data, (size_t)m) == 0);
}

// ===== MUTATION =====

void Core_Collections_Bytes_Bytes_append(Bytes* self, int64_t v) {
    uint8_t b = Bytes__byte(v);
    Bytes__put(self, &b, 1);
}

void Core_Collections_Bytes_Bytes_extend(Bytes* self, Bytes* other) {
    if (other) Bytes__put(self, other->data, other->length);
}

void Core_Collections_Bytes_Bytes_clear(Bytes* self) { if (self) self->length = 0; }

// ===== OPERATORS =====

Bytes* Core_Collections_Bytes_Bytes___add(Bytes* self, Bytes* other) {
    Bytes* r = quirk_bytes_new(self ? self->data : NULL, self ? self->length : 0);
    if (other) Bytes__put(r, other->data, other->length);
    return r;
}

Bytes* Core_Collections_Bytes_Bytes___mul(Bytes* self, int64_t times) {
    Bytes* r = quirk_bytes_new(NULL, 0);
    if (!self || times <= 0 || self->length == 0) return r;
    Bytes__reserve(r, self->length * times);
    for (int64_t i = 0; i < times; i++) Bytes__put(r, self->data, self->length);
    return r;
}

int Core_Collections_Bytes_Bytes___eq(Bytes* self, Bytes* other) {
    int64_t n = self ? self->length : 0, m = other ? other->length : 0;
    return n == m && (n == 0 || memcmp(self->data, other->data, (size_t)n) == 0);
}

int Core_Collections_Bytes_Bytes___ne(Bytes* self, Bytes* other) {
    return !Core_Collections_Bytes_Bytes___eq(self, other);
}

// ===== CONVERSION =====

Bytes* Core_Collections_Bytes_Bytes_copy(Bytes* self) {
    return quirk_bytes_new(self ? self->data : NULL, self ? self->length : 0);
}

// The bytes as a String (the text they encode, UTF-8; any bytes kept).
String* Core_Collections_Bytes_Bytes_decode(Bytes* self) {
    int64_t n = self ? self->length : 0;
    char* out = (char*)GC_malloc_atomic((size_t)n + 1);
    if (n > 0) memcpy(out, self->data, (size_t)n);
    out[n] = '\0';
    return make_String_len(out, n);
}

String* Core_Collections_Bytes_Bytes_hex(Bytes* self) {
    static const char* digits = "0123456789abcdef";
    int64_t n = self ? self->length : 0;
    char* out = (char*)GC_malloc_atomic((size_t)(n * 2 + 1));
    for (int64_t i = 0; i < n; i++) {
        out[i * 2] = digits[self->data[i] >> 4];
        out[i * 2 + 1] = digits[self->data[i] & 15];
    }
    out[n * 2] = '\0';
    return make_String_len(out, n * 2);
}

List* Core_Collections_Bytes_Bytes_to_list(Bytes* self) {
    List* l = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(l);
    int64_t n = self ? self->length : 0;
    for (int64_t i = 0; i < n; i++) Core_Collections_List_List_append(l, quirk_int_to_opaque(self->data[i]));
    return l;
}

// b"\x81\x00A" (as Python writes bytes).
String* Core_Collections_Bytes_Bytes___str(Bytes* self) {
    int64_t n = self ? self->length : 0;
    char* out = (char*)GC_malloc_atomic((size_t)(n * 4 + 4));
    int64_t k = 0;
    out[k++] = 'b'; out[k++] = '"';
    for (int64_t i = 0; i < n; i++) {
        uint8_t c = self->data[i];
        if (c == '"' || c == '\\') { out[k++] = '\\'; out[k++] = (char)c; }
        else if (c == '\n') { out[k++] = '\\'; out[k++] = 'n'; }
        else if (c == '\t') { out[k++] = '\\'; out[k++] = 't'; }
        else if (c == '\r') { out[k++] = '\\'; out[k++] = 'r'; }
        else if (c >= 32 && c < 127) out[k++] = (char)c;
        else k += snprintf(out + k, 5, "\\x%02x", c);
    }
    out[k++] = '"';
    out[k] = '\0';
    return make_String_len(out, k);
}

// ===== ITERATION =====

void Core_Collections_Bytes_BytesIterator___init(BytesIterator* self, Bytes* b) {
    self->bytes_ref = b;
    self->idx = 0;
}

int Core_Collections_Bytes_BytesIterator___has_next(BytesIterator* self) {
    return self->bytes_ref && self->idx < self->bytes_ref->length;
}

void* Core_Collections_Bytes_BytesIterator___next(BytesIterator* self) {
    return quirk_int_to_opaque(self->bytes_ref->data[self->idx++]);
}

BytesIterator* Core_Collections_Bytes_Bytes___iter(Bytes* self) {
    BytesIterator* it = (BytesIterator*)quirk_alloc(QT_ITERATOR, sizeof(BytesIterator));
    Core_Collections_Bytes_BytesIterator___init(it, self);
    return it;
}

// String.bytes(): its exact bytes.
Bytes* Core_String_String_bytes(String* self) {
    return quirk_bytes_new(self && self->buffer ? (const uint8_t*)self->buffer : NULL, self ? self->length : 0);
}
