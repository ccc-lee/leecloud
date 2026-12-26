/* leecloud: the C primitives under the Lee program.
 *
 * Lee's `@[extern_c]` passes numbers and pointers as uint64_t and strings as
 * `const char *`; a string result is copied by Lee, so it is returned from a
 * reused static buffer. Everything here is a primitive (system calls, byte
 * buffers, SQLite, OpenSSL, zlib/brotli); what to do with them is decided in
 * src/ (Lee). Errors: a failing call records a message, `lc_err()` reads it.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pwd.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <grp.h>
#endif
#include <brotli/encode.h>
#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <sqlite3.h>
#include <zlib.h>

typedef uint64_t u64;
typedef uint64_t unit_t; /* always 0: `IO Unit` in Lee */
#define P(T, x) ((T *)(uintptr_t)(x))
#define U(p) ((u64)(uintptr_t)(p))

static void *xm(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "leecloud: out of memory\n"); abort(); }
    return p;
}
static void *xr(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) { fprintf(stderr, "leecloud: out of memory\n"); abort(); }
    return p;
}

/* ---------------------------------------------------------------- errors */

static char g_err[1024];
#define set_err lc__set_err /* img.c uses it too */
void lc__set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
}
static void set_errno(void) { set_err("%s", strerror(errno)); }
const char *lc_err(void) { return g_err; }

/* A string result: valid until the next one. */
static char *g_ret;
static size_t g_ret_cap;
static char *ret_buf(size_t n) {
    if (n + 1 > g_ret_cap) g_ret = xr(g_ret, g_ret_cap = (n + 1) * 2);
    g_ret[n] = 0;
    return g_ret;
}
static const char *ret_str(const char *s, size_t n) {
    char *r = ret_buf(n);
    memcpy(r, s, n);
    return r;
}

/* ---------------------------------------------------------------- buffers */

typedef struct { uint8_t *p; size_t off, len, cap; } buf_t;
#define BP(b) ((b)->p + (b)->off)

static void buf_room(buf_t *b, size_t n) {
    if (b->off + b->len + n <= b->cap) return;
    if (b->off) {
        memmove(b->p, b->p + b->off, b->len);
        b->off = 0;
        if (b->len + n <= b->cap) return;
    }
    size_t c = b->cap ? b->cap * 2 : 256;
    while (c < b->len + n) c *= 2;
    b->p = xr(b->p, c);
    b->cap = c;
}
static void buf_put(buf_t *b, const void *s, size_t n) {
    if (!n) return;
    buf_room(b, n);
    memcpy(BP(b) + b->len, s, n);
    b->len += n;
}
void lc__put(u64 h, const void *p, size_t n) { buf_put(P(buf_t, h), p, n); }
static void buf_puts(buf_t *b, const char *s) { buf_put(b, s, strlen(s)); }

u64 lc_buf_new(void) { buf_t *b = xm(sizeof *b); memset(b, 0, sizeof *b); return U(b); }
unit_t lc_buf_free(u64 h) { buf_t *b = P(buf_t, h); if (b) { free(b->p); free(b); } return 0; }
u64 lc_buf_len(u64 h) { return P(buf_t, h)->len; }
unit_t lc_buf_clear(u64 h) { buf_t *b = P(buf_t, h); b->off = b->len = 0; if (b->cap > (1 << 20)) { free(b->p); b->p = NULL; b->cap = 0; } return 0; }
unit_t lc_buf_put_str(u64 h, const char *s) { buf_puts(P(buf_t, h), s); return 0; }
unit_t lc_buf_put_byte(u64 h, u64 c) { uint8_t x = (uint8_t)c; buf_put(P(buf_t, h), &x, 1); return 0; }
unit_t lc_buf_put_buf(u64 h, u64 src, u64 off, u64 n) {
    buf_t *s = P(buf_t, src);
    if (off > s->len) return 0;
    if (n > s->len - off) n = s->len - off;
    buf_put(P(buf_t, h), BP(s) + off, n);
    return 0;
}
/* Moves up to n bytes from the front of src to the end of h. */
u64 lc_buf_move(u64 h, u64 src, u64 n) {
    buf_t *s = P(buf_t, src);
    if (n > s->len) n = s->len;
    buf_put(P(buf_t, h), BP(s), n);
    s->off += n; s->len -= n;
    if (!s->len) s->off = 0;
    return n;
}
unit_t lc_buf_drop(u64 h, u64 n) {
    buf_t *b = P(buf_t, h);
    if (n > b->len) n = b->len;
    b->off += n; b->len -= n;
    if (!b->len) b->off = 0;
    return 0;
}
unit_t lc_buf_cut(u64 h, u64 n) { buf_t *b = P(buf_t, h); if (n < b->len) b->len = n; return 0; }
u64 lc_buf_get(u64 h, u64 i) { buf_t *b = P(buf_t, h); return i < b->len ? BP(b)[i] : 256; }
#define NONE_POS 0xffffffffffffull /* 2^48 - 1: `nowhere` in Lee */
u64 lc_buf_find(u64 h, u64 from, const char *s) {
    buf_t *b = P(buf_t, h);
    size_t n = strlen(s);
    if (from > b->len || !n) return NONE_POS;
    uint8_t *q = memmem(BP(b) + from, b->len - from, s, n);
    return q ? (u64)(q - BP(b)) : NONE_POS;
}
/* First byte at or after `from` that is one of the characters of s. */
u64 lc_buf_find_any(u64 h, u64 from, const char *s) {
    buf_t *b = P(buf_t, h);
    uint8_t *p = BP(b);
    for (size_t i = from; i < b->len; i++) if (p[i] && strchr(s, p[i])) return i;
    return NONE_POS;
}
/* First byte at or after `from` that is not one of the characters of s. */
u64 lc_buf_skip(u64 h, u64 from, const char *s) {
    buf_t *b = P(buf_t, h);
    uint8_t *p = BP(b);
    size_t i = from;
    while (i < b->len && p[i] && strchr(s, p[i])) i++;
    return i;
}
static int utf8_ok(const uint8_t *s, size_t n, size_t *used) {
    uint8_t c = s[0];
    size_t k;
    uint32_t cp;
    if (c < 0x80) { *used = 1; return 1; }
    if (c >= 0xC2 && c <= 0xDF) { k = 1; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { k = 2; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { k = 3; cp = c & 7; }
    else { *used = 1; return 0; }
    for (size_t i = 1; i <= k; i++) {
        if (i >= n || (s[i] & 0xC0) != 0x80) { *used = i; return 0; }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if ((k == 2 && (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000))) || (k == 3 && (cp < 0x10000 || cp > 0x10FFFF))) { *used = 1; return 0; }
    *used = k + 1;
    return 1;
}
/* The bytes [off, off+n) as text: bad UTF-8 becomes U+FFFD, NUL is dropped. */
const char *lc_buf_str(u64 h, u64 off, u64 n) {
    buf_t *b = P(buf_t, h);
    if (off > b->len) return "";
    if (n > b->len - off) n = b->len - off;
    const uint8_t *s = BP(b) + off;
    size_t i = 0;
    while (i < n && s[i] >= 1 && s[i] < 0x80) i++;
    if (i == n) return ret_str((const char *)s, n);
    char *r = ret_buf(n * 3);
    size_t o = 0, u;
    for (i = 0; i < n; i += u) {
        if (utf8_ok(s + i, n - i, &u)) { if (s[i]) { memcpy(r + o, s + i, u); o += u; } }
        else { memcpy(r + o, "\xEF\xBF\xBD", 3); o += 3; }
    }
    r[o] = 0;
    return r;
}
/* The bytes as they are (header values), up to a NUL. */
const char *lc_buf_raw(u64 h, u64 off, u64 n) {
    buf_t *b = P(buf_t, h);
    if (off > b->len) return "";
    if (n > b->len - off) n = b->len - off;
    return ret_str((const char *)BP(b) + off, n);
}
const char *lc_buf_lower(u64 h, u64 off, u64 n) {
    char *r = (char *)lc_buf_raw(h, off, n);
    for (char *p = r; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
    return r;
}
u64 lc_buf_eq(u64 a, u64 b) { buf_t *x = P(buf_t, a), *y = P(buf_t, b); return x->len == y->len && !memcmp(BP(x), BP(y), x->len); }

static void put_json(buf_t *b, const uint8_t *s, size_t n) {
    static const char hex[] = "0123456789abcdef";
    buf_room(b, n + 2);
    buf_put(b, "\"", 1);
    size_t st = 0, i = 0;
    while (i < n) {
        uint8_t c = s[i];
        size_t u = 1;
        char e[8];
        const char *r = NULL;
        size_t rn = 0;
        if (c == '"') { r = "\\\""; rn = 2; }
        else if (c == '\\') { r = "\\\\"; rn = 2; }
        else if (c == '\n') { r = "\\n"; rn = 2; }
        else if (c == '\r') { r = "\\r"; rn = 2; }
        else if (c == '\t') { r = "\\t"; rn = 2; }
        else if (c < 0x20) { memcpy(e, "\\u00", 4); e[4] = hex[c >> 4]; e[5] = hex[c & 15]; r = e; rn = 6; }
        else if (c >= 0x80 && !utf8_ok(s + i, n - i, &u)) { r = "\xEF\xBF\xBD"; rn = 3; }
        if (r) { buf_put(b, s + st, i - st); buf_put(b, r, rn); st = i + u; }
        i += u;
    }
    buf_put(b, s + st, n - st);
    buf_put(b, "\"", 1);
}
unit_t lc_buf_put_json(u64 h, const char *s) { put_json(P(buf_t, h), (const uint8_t *)s, strlen(s)); return 0; }

/* The end of the JSON string whose opening quote is at off (the index of the
 * closing quote); bit 48 set when it has escapes; NONE_POS when unterminated. */
u64 lc_json_str_end(u64 h, u64 off) {
    buf_t *b = P(buf_t, h);
    uint8_t *p = BP(b);
    u64 esc = 0;
    for (size_t i = off + 1; i < b->len; i++) {
        if (p[i] == '"') return i | esc;
        if (p[i] == '\\') { esc = 1ull << 48; i++; }
    }
    return NONE_POS;
}

/* Percent-encoding as JavaScript's encodeURIComponent / Rust's urlencoding. */
const char *lc_pct_enc(const char *s, const char *keep) {
    static const char hex[] = "0123456789ABCDEF";
    size_t n = strlen(s), o = 0;
    char *r = ret_buf(n * 3);
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c) || strchr(keep, c)) r[o++] = (char)c;
        else { r[o++] = '%'; r[o++] = hex[c >> 4]; r[o++] = hex[c & 15]; }
    }
    r[o] = 0;
    return r;
}
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
const char *lc_pct_dec(const char *s, u64 plus) {
    size_t n = strlen(s), o = 0;
    uint8_t *t = xm(n + 1);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n + 0 + 1 && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) { t[o++] = (uint8_t)(hexv(s[i + 1]) * 16 + hexv(s[i + 2])); i += 2; }
        else t[o++] = plus && s[i] == '+' ? ' ' : (uint8_t)s[i];
    }
    buf_t b = {t, 0, o, o};
    const char *r = lc_buf_str(U(&b), 0, o);
    free(t);
    return r;
}

/* ---------------------------------------------------------------- hashes, base64, random */

static const char *hex_of(const uint8_t *d, size_t n) {
    static const char hex[] = "0123456789abcdef";
    char *r = ret_buf(n * 2);
    for (size_t i = 0; i < n; i++) { r[2 * i] = hex[d[i] >> 4]; r[2 * i + 1] = hex[d[i] & 15]; }
    return r;
}
static const EVP_MD *md_of(u64 k) { return k == 5 ? EVP_md5() : k == 1 ? EVP_sha1() : k == 512 ? EVP_sha512() : EVP_sha256(); }
u64 lc_hash_new(u64 kind) { EVP_MD_CTX *c = EVP_MD_CTX_new(); EVP_DigestInit_ex(c, md_of(kind), NULL); return U(c); }
unit_t lc_hash_buf(u64 c, u64 h, u64 off, u64 n) {
    buf_t *b = P(buf_t, h);
    if (off > b->len) return 0;
    if (n > b->len - off) n = b->len - off;
    EVP_DigestUpdate(P(EVP_MD_CTX, c), BP(b) + off, n);
    return 0;
}
unit_t lc_hash_str(u64 c, const char *s) { EVP_DigestUpdate(P(EVP_MD_CTX, c), s, strlen(s)); return 0; }
/* Finishes and frees: hex digest. */
const char *lc_hash_hex(u64 c) {
    uint8_t d[64]; unsigned n = 0;
    EVP_DigestFinal_ex(P(EVP_MD_CTX, c), d, &n);
    EVP_MD_CTX_free(P(EVP_MD_CTX, c));
    return hex_of(d, n);
}
/* HMAC-SHA256 of the data under the key, both buffers; appends 32 bytes to out. */
unit_t lc_hmac(u64 key, const char *data, u64 out) {
    buf_t *k = P(buf_t, key);
    uint8_t d[64]; unsigned n = 0;
    HMAC(EVP_sha256(), BP(k), (int)k->len, (const uint8_t *)data, strlen(data), d, &n);
    buf_put(P(buf_t, out), d, n);
    return 0;
}
const char *lc_buf_hex(u64 h) { buf_t *b = P(buf_t, h); return hex_of(BP(b), b->len); }
u64 lc_buf_unhex(u64 h, const char *s) {
    for (; s[0] && s[1]; s += 2) {
        int a = hexv(s[0]), b = hexv(s[1]);
        if (a < 0 || b < 0) return 0;
        lc_buf_put_byte(h, (u64)(a * 16 + b));
    }
    return 1;
}
unit_t lc_b64_enc(u64 dst, u64 src, u64 url) {
    const char *T = url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_" : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    buf_t *d = P(buf_t, dst), *s = P(buf_t, src);
    buf_room(d, s->len / 3 * 4 + 4);
    uint8_t *o = BP(d) + d->len, *p = BP(s);
    size_t i = 0, n = s->len;
    uint8_t *o0 = o;
    for (; i + 2 < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8 | p[i + 2];
        *o++ = T[v >> 18]; *o++ = T[(v >> 12) & 63]; *o++ = T[(v >> 6) & 63]; *o++ = T[v & 63];
    }
    if (i < n) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0);
        *o++ = T[v >> 18]; *o++ = T[(v >> 12) & 63];
        if (i + 1 < n) *o++ = T[(v >> 6) & 63]; else if (!url) *o++ = '=';
        if (!url) *o++ = '=';
    }
    d->len += (size_t)(o - o0);
    return 0;
}
/* Decodes [off, off+n) of src (standard or URL alphabet, blanks skipped). */
u64 lc_b64_dec(u64 dst, u64 src, u64 off, u64 n) {
    buf_t *s = P(buf_t, src), *d = P(buf_t, dst);
    if (off > s->len) return 1;
    if (n > s->len - off) n = s->len - off;
    uint8_t *p = BP(s) + off;
    uint32_t v = 0; int k = 0;
    buf_room(d, n / 4 * 3 + 4);
    for (size_t i = 0; i < n; i++) {
        int c = p[i], x;
        if (c >= 'A' && c <= 'Z') x = c - 'A';
        else if (c >= 'a' && c <= 'z') x = c - 'a' + 26;
        else if (c >= '0' && c <= '9') x = c - '0' + 52;
        else if (c == '+' || c == '-') x = 62;
        else if (c == '/' || c == '_') x = 63;
        else if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        else return 0;
        v = v << 6 | (uint32_t)x;
        if (++k == 4) { uint8_t t[3] = {v >> 16, v >> 8, v}; buf_put(d, t, 3); k = 0; v = 0; }
    }
    if (k == 2) { uint8_t t = v >> 4; buf_put(d, &t, 1); }
    else if (k == 3) { uint8_t t[2] = {v >> 10, v >> 2}; buf_put(d, t, 2); }
    return k != 1;
}
const char *lc_random_hex(u64 n) { uint8_t d[64]; if (n > 64) n = 64; RAND_bytes(d, (int)n); return hex_of(d, n); }

/* This program, to start it again. */
#ifdef __APPLE__
#include <mach-o/dyld.h>
const char *lc_self(void) { static char p[4096]; uint32_t n = sizeof p; return _NSGetExecutablePath(p, &n) ? "leecloud" : p; }
#else
const char *lc_self(void) { return "/proc/self/exe"; }
#endif

/* ---------------------------------------------------------------- time */

u64 lc_now_ms(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000; }
u64 lc_mono_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000 + (u64)t.tv_nsec / 1000; }

/* ---------------------------------------------------------------- files */

static struct stat g_st;
/* 0 missing, 1 file, 2 directory, 3 other; the rest is read by the next calls. */
u64 lc_stat(const char *path) {
    if (stat(path, &g_st)) { set_errno(); memset(&g_st, 0, sizeof g_st); return 0; }
    return S_ISREG(g_st.st_mode) ? 1 : S_ISDIR(g_st.st_mode) ? 2 : 3;
}
u64 lc_stat_size(void) { return (u64)g_st.st_size; }
u64 lc_stat_mtime(void) {
#ifdef __APPLE__
    return (u64)g_st.st_mtimespec.tv_sec * 1000000 + (u64)g_st.st_mtimespec.tv_nsec / 1000;
#else
    return (u64)g_st.st_mtim.tv_sec * 1000000 + (u64)g_st.st_mtim.tv_nsec / 1000;
#endif
}
u64 lc_stat_mode(void) { return g_st.st_mode & 07777; }
u64 lc_stat_uid(void) { return g_st.st_uid; }
const char *lc_realpath(const char *p) {
    char *r = realpath(p, NULL);
    if (!r) { set_errno(); return ""; }
    const char *s = ret_str(r, strlen(r));
    free(r);
    return s;
}
/* Flags: 0 read, 1 write (create, truncate), 2 append (create). The descriptor plus 1, or 0. */
u64 lc_open(const char *path, u64 how, u64 mode) {
    int fl = how == 0 ? O_RDONLY : how == 1 ? O_WRONLY | O_CREAT | O_TRUNC : O_WRONLY | O_CREAT | O_APPEND;
    int fd = open(path, fl | O_CLOEXEC, (mode_t)mode);
    if (fd < 0) { set_errno(); return 0; }
    return (u64)fd + 1;
}
unit_t lc_fd_close(u64 fd) { close((int)fd); return 0; }
/* Appends up to n bytes at file offset off to the buffer; the number read. */
u64 lc_pread(u64 fd, u64 h, u64 off, u64 n) {
    buf_t *b = P(buf_t, h);
    buf_room(b, n);
    size_t got = 0;
    while (got < n) {
        ssize_t k = pread((int)fd, BP(b) + b->len, n - got, (off_t)(off + got));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        b->len += (size_t)k; got += (size_t)k;
    }
    return got;
}
/* Reads once from a pipe: 0 at the end, 1 would block, 2 + n bytes. */
u64 lc_fd_read(u64 fd, u64 h) {
    buf_t *b = P(buf_t, h);
    buf_room(b, 65536);
    ssize_t k = read((int)fd, BP(b) + b->len, 65536);
    if (k < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 1 : 0;
    if (!k) return 0;
    b->len += (size_t)k;
    return 2 + (u64)k;
}
/* Writes the whole buffer and empties it. */
u64 lc_write(u64 fd, u64 h) {
    buf_t *b = P(buf_t, h);
    while (b->len) {
        ssize_t k = write((int)fd, BP(b), b->len);
        if (k < 0) { if (errno == EINTR) continue; set_errno(); return 0; }
        b->off += (size_t)k; b->len -= (size_t)k;
    }
    b->off = 0;
    return 1;
}
u64 lc_write_str(u64 fd, const char *s) {
    size_t n = strlen(s);
    while (n) {
        ssize_t k = write((int)fd, s, n);
        if (k < 0) { if (errno == EINTR) continue; set_errno(); return 0; }
        s += k; n -= (size_t)k;
    }
    return 1;
}
u64 lc_read_file(const char *path, u64 h) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { set_errno(); return 0; }
    buf_t *b = P(buf_t, h);
    struct stat st;
    if (!fstat(fd, &st) && S_ISDIR(st.st_mode)) { close(fd); set_err("Is a directory"); return 0; }
    for (;;) {
        buf_room(b, 65536);
        ssize_t k = read(fd, BP(b) + b->len, b->cap - b->off - b->len);
        if (k < 0) { if (errno == EINTR) continue; set_errno(); close(fd); return 0; }
        if (!k) break;
        b->len += (size_t)k;
    }
    close(fd);
    return 1;
}
u64 lc_write_file(const char *path, u64 h, u64 mode) {
    buf_t *b = P(buf_t, h);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, (mode_t)mode);
    if (fd < 0) { set_errno(); return 0; }
    size_t o = 0;
    while (o < b->len) {
        ssize_t k = write(fd, BP(b) + o, b->len - o);
        if (k < 0) { if (errno == EINTR) continue; set_errno(); close(fd); return 0; }
        o += (size_t)k;
    }
    close(fd);
    return 1;
}
u64 lc_chmod(const char *p, u64 mode) { if (chmod(p, (mode_t)mode)) { set_errno(); return 0; } return 1; }
u64 lc_chown(const char *p, u64 uid, u64 gid) { if (chown(p, uid == NONE_POS ? (uid_t)-1 : (uid_t)uid, gid == NONE_POS ? (gid_t)-1 : (gid_t)gid)) { set_errno(); return 0; } return 1; }
u64 lc_unlink(const char *p) { if (unlink(p)) { set_errno(); return 0; } return 1; }
u64 lc_rename(const char *a, const char *b) { if (rename(a, b)) { set_errno(); return 0; } return 1; }
u64 lc_mkdir(const char *p, u64 mode) { if (mkdir(p, (mode_t)mode) && errno != EEXIST) { set_errno(); return 0; } return 1; }
u64 lc_utime(const char *p, u64 secs) { struct timeval t[2] = {{(time_t)secs, 0}, {(time_t)secs, 0}}; return utimes(p, t) == 0; }
/* The entries of a directory, one per line: a letter for the kind (d, f, l link, o other) and the name; "" when it can't be read. */
const char *lc_list_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) { set_errno(); return ""; }
    static buf_t b; b.off = b.len = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st; char k = 'o';
        if (!fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) k = S_ISDIR(st.st_mode) ? 'd' : S_ISREG(st.st_mode) ? 'f' : S_ISLNK(st.st_mode) ? 'l' : 'o';
        buf_put(&b, &k, 1); buf_puts(&b, e->d_name); buf_puts(&b, "\n");
    }
    closedir(d);
    return ret_str((const char *)BP(&b), b.len);
}
u64 lc_rmdir(const char *p) { if (rmdir(p)) { set_errno(); return 0; } return 1; }
/* Copies a file through a temporary name's caller-chosen path; 1 when done. */
u64 lc_copy_file(const char *from, const char *to) {
    int a = open(from, O_RDONLY | O_CLOEXEC);
    if (a < 0) { set_errno(); return 0; }
    struct stat st; fstat(a, &st);
    int b = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, st.st_mode & 0777);
    if (b < 0) { set_errno(); close(a); return 0; }
    char *t = xm(1 << 18); int ok = 1; ssize_t k;
    while ((k = read(a, t, 1 << 18)) > 0) { ssize_t o = 0; while (o < k) { ssize_t w = write(b, t + o, (size_t)(k - o)); if (w < 0) { set_errno(); ok = 0; break; } o += w; } if (!ok) break; }
    if (k < 0) { set_errno(); ok = 0; }
    free(t); close(a); close(b);
    return (u64)ok;
}
u64 lc_env_has(const char *name) { return getenv(name) != NULL; }
const char *lc_env(const char *name) { const char *v = getenv(name); return v ? v : ""; }
u64 lc_pid(void) { return (u64)getpid(); }
u64 lc_uid(void) { return (u64)geteuid(); }
u64 lc_isatty(u64 fd) { return (u64)isatty((int)fd); }
unit_t lc_eprint(const char *s) { fflush(stdout); fputs(s, stderr); fflush(stderr); return 0; }
unit_t lc_print(const char *s) { fputs(s, stdout); fflush(stdout); return 0; }
unit_t lc_print_buf(u64 h) { buf_t *b = P(buf_t, h); fwrite(BP(b), 1, b->len, stdout); fflush(stdout); return 0; }
/* Standard input to its end. */
unit_t lc_read_stdin(u64 h) {
    buf_t *b = P(buf_t, h);
    for (;;) {
        buf_room(b, 65536);
        ssize_t k = read(0, BP(b) + b->len, 65536);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        b->len += (size_t)k;
    }
}

/* ---------------------------------------------------------------- readiness */

/* One-shot interest per descriptor: bit 0 read, bit 1 write. */
static uint8_t *g_want;
static size_t g_want_cap;
static void want_room(int fd) {
    if ((size_t)fd < g_want_cap) return;
    size_t c = g_want_cap ? g_want_cap : 256;
    while (c <= (size_t)fd) c *= 2;
    g_want = xr(g_want, c);
    memset(g_want + g_want_cap, 0, c - g_want_cap);
    g_want_cap = c;
}
#ifdef __linux__
static int g_ep = -1;
static struct epoll_event g_ev[256];
static void ep_arm(int fd) {
    if (g_ep < 0) g_ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLONESHOT, .data.fd = fd};
    if (g_want[fd] & 1) e.events |= EPOLLIN | EPOLLRDHUP;
    if (g_want[fd] & 2) e.events |= EPOLLOUT;
    if (epoll_ctl(g_ep, EPOLL_CTL_MOD, fd, &e) && errno == ENOENT) epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &e);
}
unit_t lc_want(u64 fd, u64 mask) { want_room((int)fd); g_want[fd] |= (uint8_t)mask; ep_arm((int)fd); return 0; }
unit_t lc_unwant(u64 fd) { if (fd < g_want_cap && g_want[fd]) { g_want[fd] = 0; if (g_ep >= 0) epoll_ctl(g_ep, EPOLL_CTL_DEL, (int)fd, NULL); } return 0; }
u64 lc_poll(u64 ms) {
    if (g_ep < 0) g_ep = epoll_create1(EPOLL_CLOEXEC);
    int n = epoll_wait(g_ep, g_ev, 256, ms > 3600000 ? 3600000 : (int)ms);
    return n < 0 ? 0 : (u64)n;
}
/* Event i: descriptor * 4 + fired bits; interest that did not fire stays. */
u64 lc_event(u64 i) {
    int fd = g_ev[i].data.fd;
    uint32_t e = g_ev[i].events;
    unsigned f = 0;
    if (e & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) f |= 1;
    if (e & (EPOLLOUT | EPOLLHUP | EPOLLERR)) f |= 2;
    f &= g_want[fd];
    g_want[fd] &= (uint8_t)~f;
    if (g_want[fd]) ep_arm(fd);
    return (u64)fd * 4 + f;
}
#else
static struct pollfd *g_pf;
static size_t g_pn, g_pc;
unit_t lc_want(u64 fd, u64 mask) { want_room((int)fd); g_want[fd] |= (uint8_t)mask; return 0; }
unit_t lc_unwant(u64 fd) { if (fd < g_want_cap) g_want[fd] = 0; return 0; }
u64 lc_poll(u64 ms) {
    size_t n = 0;
    for (size_t fd = 0; fd < g_want_cap; fd++) if (g_want[fd]) {
        if (n == g_pc) g_pf = xr(g_pf, (g_pc = g_pc ? g_pc * 2 : 64) * sizeof *g_pf);
        g_pf[n++] = (struct pollfd){(int)fd, (short)((g_want[fd] & 1 ? POLLIN : 0) | (g_want[fd] & 2 ? POLLOUT : 0)), 0};
    }
    poll(g_pf, n, ms > 3600000 ? 3600000 : (int)ms);
    g_pn = 0;
    for (size_t i = 0; i < n; i++) if (g_pf[i].revents) g_pf[g_pn++] = g_pf[i];
    return g_pn;
}
u64 lc_event(u64 i) {
    int fd = g_pf[i].fd; unsigned f = 0;
    short e = g_pf[i].revents;
    if (e & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) f |= 1;
    if (e & (POLLOUT | POLLHUP | POLLERR | POLLNVAL)) f |= 2;
    f &= g_want[fd];
    g_want[fd] &= (uint8_t)~f;
    return (u64)fd * 4 + f;
}
#endif

/* ---------------------------------------------------------------- signals */

static int g_sig[2] = {-1, -1};
static void on_sig(int s) { int e = errno; uint8_t b = (uint8_t)s; ssize_t r = write(g_sig[1], &b, 1); (void)r; errno = e; }
static void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }
static void cloexec(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }
/* A descriptor that becomes readable when SIGTERM, SIGINT or SIGCHLD arrives. */
u64 lc_signals(void) {
    if (g_sig[0] < 0) {
        if (pipe(g_sig)) { set_errno(); return 0; }
        for (int i = 0; i < 2; i++) { nonblock(g_sig[i]); cloexec(g_sig[i]); }
        struct sigaction a = {.sa_handler = on_sig, .sa_flags = SA_RESTART};
        sigaction(SIGTERM, &a, NULL); sigaction(SIGINT, &a, NULL); sigaction(SIGCHLD, &a, NULL);
    }
    return (u64)g_sig[0];
}
/* 0 none, 1 stop (TERM, INT), 2 a child changed. */
u64 lc_signal_next(void) {
    uint8_t b;
    if (read(g_sig[0], &b, 1) != 1) return 0;
    return b == SIGCHLD ? 2 : 1;
}
unit_t lc_ignore_sigpipe(void) { signal(SIGPIPE, SIG_IGN); return 0; }

/* ---------------------------------------------------------------- sockets */

static char g_peer[80];
const char *lc_peer(void) { return g_peer; }
static void peer_of(struct sockaddr_storage *a) {
    g_peer[0] = 0;
    if (a->ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)a)->sin_addr, g_peer, sizeof g_peer);
    else if (a->ss_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *)a)->sin6_addr, g_peer, sizeof g_peer);
    if (!strncmp(g_peer, "::ffff:", 7) && strchr(g_peer, '.')) memmove(g_peer, g_peer + 7, strlen(g_peer + 7) + 1);
}
static int addr_of(const char *host, u64 port, struct sockaddr_storage *a, socklen_t *n) {
    memset(a, 0, sizeof *a);
    struct sockaddr_in *v4 = (void *)a; struct sockaddr_in6 *v6 = (void *)a;
    if (inet_pton(AF_INET, host, &v4->sin_addr) == 1) { v4->sin_family = AF_INET; v4->sin_port = htons((uint16_t)port); *n = sizeof *v4; return 1; }
    if (inet_pton(AF_INET6, host, &v6->sin6_addr) == 1) { v6->sin6_family = AF_INET6; v6->sin6_port = htons((uint16_t)port); *n = sizeof *v6; return 1; }
    set_err("bad address %s", host);
    return 0;
}
/* Listening socket + 1, or 0. */
u64 lc_listen_tcp(const char *host, u64 port) {
    struct sockaddr_storage a; socklen_t n;
    if (!addr_of(host, port, &a, &n)) return 0;
    int fd = socket(a.ss_family, SOCK_STREAM, 0), one = 1;
    if (fd < 0) { set_errno(); return 0; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (void *)&a, n) || listen(fd, 1024)) { set_errno(); close(fd); return 0; }
    nonblock(fd); cloexec(fd);
    return (u64)fd + 1;
}
u64 lc_listen_unix(const char *path) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a.sun_path) { set_err("socket path too long: %s", path); return 0; }
    strcpy(a.sun_path, path);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { set_errno(); return 0; }
    if (bind(fd, (void *)&a, sizeof a) || listen(fd, 1024)) { set_errno(); close(fd); return 0; }
    nonblock(fd); cloexec(fd);
    return (u64)fd + 1;
}
/* Small writes go out at once, and a peer that vanished is noticed in two minutes. */
static void tcp_opts(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
#ifdef __linux__
    int idle = 60, step = 20, n = 3; unsigned ms = 120000;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &step, sizeof step);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &n, sizeof n);
    setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ms, sizeof ms);
#endif
}
/* Accepted socket + 2; 0 would block; 1 error. */
u64 lc_accept(u64 lfd) {
    struct sockaddr_storage a; socklen_t n = sizeof a;
    memset(&a, 0, sizeof a);
    int fd = accept((int)lfd, (void *)&a, &n);
    if (fd < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) return 0; set_errno(); return 1; }
    nonblock(fd); cloexec(fd);
    if (a.ss_family != AF_UNIX) tcp_opts(fd);
    peer_of(&a);
    return (u64)fd + 2;
}
static u64 start_connect(int fd, void *a, socklen_t n) {
    nonblock(fd); cloexec(fd);
    if (connect(fd, a, n) && errno != EINPROGRESS && errno != EAGAIN) { set_errno(); close(fd); return 0; }
    return (u64)fd + 1;
}
u64 lc_connect_tcp(const char *ip, u64 port) {
    struct sockaddr_storage a; socklen_t n;
    if (!addr_of(ip, port, &a, &n)) return 0;
    int fd = socket(a.ss_family, SOCK_STREAM, 0);
    if (fd < 0) { set_errno(); return 0; }
    tcp_opts(fd);
    return start_connect(fd, &a, n);
}
u64 lc_connect_unix(const char *path) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a.sun_path) { set_err("socket path too long"); return 0; }
    strcpy(a.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { set_errno(); return 0; }
    /* A Unix socket connects at once; blocking avoids EAGAIN on a full backlog. */
    cloexec(fd);
    if (connect(fd, (void *)&a, sizeof a)) { set_errno(); close(fd); return 0; }
    nonblock(fd);
    return (u64)fd + 1;
}
u64 lc_connect_done(u64 fd) {
    int e = 0; socklen_t n = sizeof e;
    getsockopt((int)fd, SOL_SOCKET, SO_ERROR, &e, &n);
    if (e) { set_err("%s", strerror(e)); return 0; }
    return 1;
}
u64 lc_local_port(u64 fd) {
    struct sockaddr_storage a; socklen_t n = sizeof a;
    if (getsockname((int)fd, (void *)&a, &n)) return 0;
    return ntohs(a.ss_family == AF_INET ? ((struct sockaddr_in *)&a)->sin_port : ((struct sockaddr_in6 *)&a)->sin6_port);
}

/* DNS in a thread: a pipe that carries the addresses, one per line. */
typedef struct { char *host; int fd; } dns_t;
static void *dns_run(void *arg) {
    dns_t *d = arg;
    struct addrinfo h = {.ai_socktype = SOCK_STREAM}, *r = NULL;
    char out[2048]; size_t o = 0;
    int e = getaddrinfo(d->host, NULL, &h, &r);
    if (e) o = (size_t)snprintf(out, sizeof out, "!%s", gai_strerror(e));
    for (struct addrinfo *p = r; p && o + 64 < sizeof out; p = p->ai_next) {
        char t[64] = "";
        if (p->ai_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)p->ai_addr)->sin_addr, t, sizeof t);
        else if (p->ai_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *)p->ai_addr)->sin6_addr, t, sizeof t);
        if (t[0]) o += (size_t)snprintf(out + o, sizeof out - o, "%s\n", t);
    }
    if (r) freeaddrinfo(r);
    ssize_t k = write(d->fd, out, o); (void)k;
    close(d->fd); free(d->host); free(d);
    return NULL;
}
u64 lc_resolve(const char *host) {
    int p[2];
    if (pipe(p)) { set_errno(); return 0; }
    cloexec(p[0]); cloexec(p[1]); nonblock(p[0]);
    dns_t *d = xm(sizeof *d); d->host = strdup(host); d->fd = p[1];
    pthread_t t;
    if (pthread_create(&t, NULL, dns_run, d)) { set_err("cannot start a thread"); close(p[0]); close(p[1]); free(d->host); free(d); return 0; }
    pthread_detach(t);
    return (u64)p[0] + 1;
}
/* 1 when `s` is an IP address. */
u64 lc_is_ip(const char *s) { uint8_t b[16]; return inet_pton(AF_INET, s, b) == 1 ? 4 : inet_pton(AF_INET6, s, b) == 1 ? 6 : 0; }
/* Byte i of the address (IPv4 as ::ffff:a.b.c.d): 16 bytes. */
u64 lc_ip_byte(const char *s, u64 i) {
    uint8_t b[16] = {0};
    if (inet_pton(AF_INET, s, b + 12) == 1) { b[10] = b[11] = 0xff; }
    else if (inet_pton(AF_INET6, s, b) != 1) return 256;
    return b[i & 15];
}

/* ---------------------------------------------------------------- TLS */

typedef struct cert { struct cert *next; char *host; SSL_CTX *ctx; } cert_t;
/* `proofs`: the certificates shown to a CA that checks a host (TLS-ALPN-01). */
typedef struct { cert_t *certs, *proofs; SSL_CTX *base; int ask; } tls_t;

static const char *ssl_msg(void) {
    unsigned long e = ERR_peek_last_error();
    static char m[256];
    if (e) ERR_error_string_n(e, m, sizeof m); else snprintf(m, sizeof m, "TLS error");
    ERR_clear_error();
    return m;
}
static cert_t *cert_named(cert_t *c, const char *host) { while (c && strcasecmp(c->host, host)) c = c->next; return c; }
static cert_t *cert_for(tls_t *t, const char *host) {
    cert_t *any = NULL;
    for (cert_t *c = t->certs; c; c = c->next) {
        if (host && !strcasecmp(c->host, host)) return c;
        if (host && c->host[0] == '*' && strchr(host, '.') && !strcasecmp(c->host + 1, strchr(host, '.'))) return c;
        if (!c->host[0]) any = c;
    }
    return any;
}
static char g_sni[256];
static int on_sni(SSL *s, int *al, void *arg) {
    (void)al;
    tls_t *t = arg;
    const char *n = SSL_get_servername(s, TLSEXT_NAMETYPE_host_name);
    if (n) snprintf(g_sni, sizeof g_sni, "%s", n);
    for (cert_t *p = t->proofs; p; p = p->next) if (SSL_get_SSL_CTX(s) == p->ctx) return SSL_TLSEXT_ERR_OK;
    cert_t *c = cert_for(t, n);
    if (!c) return SSL_TLSEXT_ERR_ALERT_FATAL;
    SSL_set_SSL_CTX(s, c->ctx);
    return SSL_TLSEXT_ERR_OK;
}
static int on_alpn(SSL *s, const uint8_t **out, uint8_t *outn, const uint8_t *in, unsigned inn, void *arg) {
    tls_t *t = arg;
    for (cert_t *p = t->proofs; p; p = p->next)
        if (SSL_get_SSL_CTX(s) == p->ctx)
            for (unsigned i = 0; i < inn; i += in[i] + 1u)
                if (in[i] == 10 && i + 11 <= inn && !memcmp(in + i + 1, "acme-tls/1", 10)) { *out = in + i + 1; *outn = 10; return SSL_TLSEXT_ERR_OK; }
    for (unsigned i = 0; i < inn; i += in[i] + 1u)
        if (in[i] == 8 && i + 9 <= inn && !memcmp(in + i + 1, "http/1.1", 8)) { *out = in + i + 1; *outn = 8; return SSL_TLSEXT_ERR_OK; }
    return SSL_TLSEXT_ERR_NOACK;
}
/* Before anything is answered: a CA's check gets its proof, and a host without a
 * certificate stops the handshake once, for one to be made (R_ASK). */
static int on_hello(SSL *s, int *al, void *arg) {
    tls_t *t = arg; const uint8_t *p; size_t n; char host[256] = "";
    (void)al;
    if (SSL_client_hello_get0_ext(s, TLSEXT_TYPE_server_name, &p, &n) && n > 5 && !p[2]) {
        size_t k = (size_t)(p[3] << 8 | p[4]);
        if (k + 5 <= n && k < sizeof host) { memcpy(host, p + 5, k); host[k] = 0; }
    }
    snprintf(g_sni, sizeof g_sni, "%s", host);
    if (SSL_client_hello_get0_ext(s, TLSEXT_TYPE_application_layer_protocol_negotiation, &p, &n))
        for (size_t i = 2; i < n; i += p[i] + 1u)
            if (p[i] == 10 && i + 11 <= n && !memcmp(p + i + 1, "acme-tls/1", 10)) {
                cert_t *c = cert_named(t->proofs, host);
                if (c) SSL_set_SSL_CTX(s, c->ctx);
                return SSL_CLIENT_HELLO_SUCCESS;
            }
    if (t->ask && host[0] && !SSL_get_app_data(s) && !cert_for(t, host)) { SSL_set_app_data(s, t); return SSL_CLIENT_HELLO_RETRY; }
    return SSL_CLIENT_HELLO_SUCCESS;
}
u64 lc_tls_new(void) {
    tls_t *t = xm(sizeof *t); memset(t, 0, sizeof *t);
    t->base = SSL_CTX_new(TLS_server_method());
    SSL_CTX_set_min_proto_version(t->base, TLS1_2_VERSION);
    SSL_CTX_set_tlsext_servername_callback(t->base, on_sni);
    SSL_CTX_set_tlsext_servername_arg(t->base, t);
    SSL_CTX_set_alpn_select_cb(t->base, on_alpn, t);
    SSL_CTX_set_client_hello_cb(t->base, on_hello, t);
    return U(t);
}
/* Whether a handshake for a host without a certificate waits for one. */
unit_t lc_tls_ask(u64 h, u64 on) { P(tls_t, h)->ask = (int)on; return 0; }
static SSL_CTX *ctx_of(tls_t *t, const char *cert, const char *key) {
    SSL_CTX *x = SSL_CTX_new(TLS_server_method());
    SSL_CTX_set_min_proto_version(x, TLS1_2_VERSION);
    SSL_CTX_set_alpn_select_cb(x, on_alpn, t);
    BIO *b = BIO_new_mem_buf(cert, -1);
    X509 *c = PEM_read_bio_X509_AUX(b, NULL, NULL, NULL), *ca;
    int ok = c && SSL_CTX_use_certificate(x, c) == 1;
    X509_free(c);
    while (ok && (ca = PEM_read_bio_X509(b, NULL, NULL, NULL))) SSL_CTX_add_extra_chain_cert(x, ca);
    ERR_clear_error();
    BIO_free(b);
    b = BIO_new_mem_buf(key, -1);
    EVP_PKEY *k = PEM_read_bio_PrivateKey(b, NULL, NULL, NULL);
    BIO_free(b);
    ok = ok && k && SSL_CTX_use_PrivateKey(x, k) == 1 && SSL_CTX_check_private_key(x) == 1;
    EVP_PKEY_free(k);
    if (!ok) { set_err("%s", ssl_msg()); SSL_CTX_free(x); return NULL; }
    return x;
}
static void cert_set(cert_t **l, const char *host, SSL_CTX *x) {
    cert_t *p = cert_named(*l, host);
    if (p) { SSL_CTX_free(p->ctx); p->ctx = x; return; }
    p = xm(sizeof *p); p->host = strdup(host); p->ctx = x; p->next = *l; *l = p;
}
/* The proof for a host that a CA is about to check; "" as certificate takes it away. */
u64 lc_tls_proof(u64 h, const char *host, const char *cert, const char *key) {
    tls_t *t = P(tls_t, h);
    if (!cert[0]) {
        for (cert_t **p = &t->proofs; *p; p = &(*p)->next)
            if (!strcasecmp((*p)->host, host)) { cert_t *c = *p; *p = c->next; SSL_CTX_free(c->ctx); free(c->host); free(c); break; }
        return 1;
    }
    SSL_CTX *x = ctx_of(t, cert, key);
    if (x) cert_set(&t->proofs, host, x);
    return x != NULL;
}
/* Adds or replaces the certificate for a host ("" the default one); PEM text. */
u64 lc_tls_cert(u64 h, const char *host, const char *cert, const char *key) {
    tls_t *t = P(tls_t, h);
    SSL_CTX *x = ctx_of(t, cert, key);
    if (!x) return 0;
    cert_set(&t->certs, host, x);
    if (!host[0]) { /* clients without SNI use the base context */
        SSL_CTX_use_certificate(t->base, SSL_CTX_get0_certificate(x));
        SSL_CTX_use_PrivateKey(t->base, SSL_CTX_get0_privatekey(x));
        STACK_OF(X509) *ch = NULL; SSL_CTX_get_extra_chain_certs(x, &ch);
        SSL_CTX_clear_extra_chain_certs(t->base);
        for (int i = 0; ch && i < sk_X509_num(ch); i++) { X509 *y = sk_X509_value(ch, i); X509_up_ref(y); SSL_CTX_add_extra_chain_cert(t->base, y); }
    }
    return 1;
}
u64 lc_tls_has(u64 h, const char *host) { cert_t *c = cert_for(P(tls_t, h), host); return c != NULL; }

/* ---------------------------------------------------------------- keys and certificates (ACME) */

static char *g_str;
static const char *keep_str(const void *p, size_t n) { g_str = xr(g_str, n + 1); memcpy(g_str, p, n); g_str[n] = 0; return g_str; }
static const char *url64(const uint8_t *p, size_t n) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    g_str = xr(g_str, n * 4 / 3 + 4); char *o = g_str;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        *o++ = T[v >> 18]; *o++ = T[(v >> 12) & 63];
        if (i + 1 < n) *o++ = T[(v >> 6) & 63];
        if (i + 2 < n) *o++ = T[v & 63];
    }
    *o = 0;
    return g_str;
}
static const char *bio_str(BIO *b) { char *p; long n = BIO_get_mem_data(b, &p); keep_str(p, (size_t)n); BIO_free(b); return g_str; }
static EVP_PKEY *key_of(const char *pem) { BIO *b = BIO_new_mem_buf(pem, -1); EVP_PKEY *k = PEM_read_bio_PrivateKey(b, NULL, NULL, NULL); BIO_free(b); if (!k) set_err("%s", ssl_msg()); return k; }
/* A new P-256 key, PEM. */
const char *lc_ec_new(void) {
    EVP_PKEY *k = EVP_EC_gen("P-256"); BIO *b = BIO_new(BIO_s_mem());
    PEM_write_bio_PKCS8PrivateKey(b, k, NULL, NULL, 0, NULL, NULL);
    EVP_PKEY_free(k);
    return bio_str(b);
}
/* The public point: 0 its x, 1 its y; base64url. "" for a bad key. */
const char *lc_ec_point(const char *pem, u64 y) {
    EVP_PKEY *k = key_of(pem); BIGNUM *n = NULL; uint8_t d[32];
    if (!k) return "";
    int ok = EVP_PKEY_get_bn_param(k, y ? "qy" : "qx", &n) && BN_bn2binpad(n, d, 32) == 32;
    BN_free(n); EVP_PKEY_free(k);
    return ok ? url64(d, 32) : "";
}
/* ES256: r and s, base64url. */
const char *lc_ec_sign(const char *pem, const char *data) {
    EVP_PKEY *k = key_of(pem); uint8_t d[256], o[64]; size_t n = sizeof d; const uint8_t *p = d;
    if (!k) return "";
    EVP_MD_CTX *c = EVP_MD_CTX_new();
    int ok = EVP_DigestSignInit(c, NULL, EVP_sha256(), NULL, k) == 1 && EVP_DigestSign(c, d, &n, (const uint8_t *)data, strlen(data)) == 1;
    EVP_MD_CTX_free(c); EVP_PKEY_free(k);
    ECDSA_SIG *s = ok ? d2i_ECDSA_SIG(NULL, &p, (long)n) : NULL;
    if (!s) return "";
    BN_bn2binpad(ECDSA_SIG_get0_r(s), o, 32); BN_bn2binpad(ECDSA_SIG_get0_s(s), o + 32, 32);
    ECDSA_SIG_free(s);
    return url64(o, 64);
}
const char *lc_sha256_url(const char *s) { uint8_t d[32]; SHA256((const uint8_t *)s, strlen(s), d); return url64(d, 32); }
static int add_ext(X509 *c, STACK_OF(X509_EXTENSION) *l, int nid, const char *v) {
    X509_EXTENSION *e = X509V3_EXT_conf_nid(NULL, NULL, nid, v);
    if (!e) return 0;
    if (c) { X509_add_ext(c, e, -1); X509_EXTENSION_free(e); } else sk_X509_EXTENSION_push(l, e);
    return 1;
}
/* A signing request for `DNS:a,DNS:b`; DER in base64url. */
const char *lc_csr(const char *pem, const char *names) {
    EVP_PKEY *k = key_of(pem); uint8_t *d = NULL;
    if (!k) return "";
    X509_REQ *r = X509_REQ_new(); STACK_OF(X509_EXTENSION) *l = sk_X509_EXTENSION_new_null();
    int ok = add_ext(NULL, l, NID_subject_alt_name, names) && X509_REQ_add_extensions(r, l) && X509_REQ_set_pubkey(r, k) && X509_REQ_sign(r, k, EVP_sha256());
    int n = ok ? i2d_X509_REQ(r, &d) : 0;
    const char *o = n > 0 ? url64(d, (size_t)n) : "";
    if (n <= 0) set_err("%s", ssl_msg());
    OPENSSL_free(d); sk_X509_EXTENSION_pop_free(l, X509_EXTENSION_free); X509_REQ_free(r); EVP_PKEY_free(k);
    return o;
}
/* The certificate that answers TLS-ALPN-01 for `host`: it carries the SHA-256 of the key authorization. */
const char *lc_proof_cert(const char *pem, const char *host, const char *auth) {
    EVP_PKEY *k = key_of(pem); uint8_t d[34] = { 4, 32 }; char san[300];
    if (!k) return "";
    SHA256((const uint8_t *)auth, strlen(auth), d + 2);
    snprintf(san, sizeof san, "DNS:%s", host);
    X509 *c = X509_new(); ASN1_OBJECT *id = OBJ_txt2obj("1.3.6.1.5.5.7.1.31", 1); ASN1_OCTET_STRING *v = ASN1_OCTET_STRING_new();
    ASN1_OCTET_STRING_set(v, d, 34);
    X509_EXTENSION *e = X509_EXTENSION_create_by_OBJ(NULL, id, 1, v);
    X509_set_version(c, 2); ASN1_INTEGER_set(X509_get_serialNumber(c), 1);
    X509_gmtime_adj(X509_getm_notBefore(c), -86400); X509_gmtime_adj(X509_getm_notAfter(c), 7 * 86400);
    X509_set_pubkey(c, k);
    X509_NAME_add_entry_by_txt(X509_get_subject_name(c), "CN", MBSTRING_ASC, (const uint8_t *)"leecloud acme", -1, -1, 0);
    X509_set_issuer_name(c, X509_get_subject_name(c));
    int ok = add_ext(c, NULL, NID_subject_alt_name, san) && X509_add_ext(c, e, -1) && X509_sign(c, k, EVP_sha256());
    BIO *b = BIO_new(BIO_s_mem());
    if (ok) PEM_write_bio_X509(b, c); else set_err("%s", ssl_msg());
    X509_EXTENSION_free(e); ASN1_OCTET_STRING_free(v); ASN1_OBJECT_free(id); X509_free(c); EVP_PKEY_free(k);
    return bio_str(b);
}
/* When the first certificate starts (0) or ends (1), in seconds since 1970; 0 for none. */
u64 lc_cert_time(const char *pem, u64 end) {
    BIO *b = BIO_new_mem_buf(pem, -1); X509 *c = PEM_read_bio_X509(b, NULL, NULL, NULL); BIO_free(b);
    if (!c) { set_err("%s", ssl_msg()); return 0; }
    struct tm t; int ok = ASN1_TIME_to_tm(end ? X509_get0_notAfter(c) : X509_get0_notBefore(c), &t);
    X509_free(c);
    return ok ? (u64)timegm(&t) : 0;
}

/* ---------------------------------------------------------------- connections */

/* A non-blocking descriptor with its input and output buffers, TLS or not. */
typedef struct { int fd, wfd; SSL *ssl; buf_t in, out; int hs; } conn_t;
enum { R_END = 0, R_READ = 1, R_WRITE = 2, R_ERR = 3, R_ASK = 4, R_BASE = 8 };

u64 lc_conn_new(u64 fd) { conn_t *c = xm(sizeof *c); memset(c, 0, sizeof *c); c->fd = c->wfd = (int)fd; return U(c); }
u64 lc_conn_fd(u64 h) { return (u64)P(conn_t, h)->fd; }
u64 lc_conn_in(u64 h) { return U(&P(conn_t, h)->in); }
u64 lc_conn_out(u64 h) { return U(&P(conn_t, h)->out); }
unit_t lc_conn_free(u64 h) {
    conn_t *c = P(conn_t, h);
    if (c->ssl) { if (!c->hs) SSL_shutdown(c->ssl); SSL_free(c->ssl); ERR_clear_error(); }
    close(c->fd);
    free(c->in.p); free(c->out.p); free(c);
    return 0;
}
u64 lc_conn_accept_tls(u64 h, u64 tls) {
    conn_t *c = P(conn_t, h);
    c->ssl = SSL_new(P(tls_t, tls)->base);
    SSL_set_fd(c->ssl, c->fd);
    SSL_set_accept_state(c->ssl);
    c->hs = 1;
    return 1;
}
static SSL_CTX *g_cctx;
/* Client TLS to `host`; `ca` is extra PEM to trust, "" none; insecure skips the check. */
u64 lc_conn_connect_tls(u64 h, const char *host, const char *ca, u64 insecure) {
    conn_t *c = P(conn_t, h);
    if (!g_cctx) { g_cctx = SSL_CTX_new(TLS_client_method()); SSL_CTX_set_min_proto_version(g_cctx, TLS1_2_VERSION); SSL_CTX_set_default_verify_paths(g_cctx); }
    if (ca[0]) {
        BIO *b = BIO_new_mem_buf(ca, -1); X509 *x;
        while ((x = PEM_read_bio_X509(b, NULL, NULL, NULL))) { X509_STORE_add_cert(SSL_CTX_get_cert_store(g_cctx), x); X509_free(x); }
        BIO_free(b); ERR_clear_error();
    }
    c->ssl = SSL_new(g_cctx);
    SSL_set_fd(c->ssl, c->fd);
    if (!lc_is_ip(host)) { SSL_set_tlsext_host_name(c->ssl, host); SSL_set1_host(c->ssl, host); }
    else X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(c->ssl), host);
    SSL_set_verify(c->ssl, insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, NULL);
    SSL_set_connect_state(c->ssl);
    c->hs = 1;
    return 1;
}
static u64 ssl_code(conn_t *c, int r) {
    int e = SSL_get_error(c->ssl, r);
    if (e == SSL_ERROR_WANT_READ) return R_READ;
    if (e == SSL_ERROR_WANT_WRITE) return R_WRITE;
    if (e == SSL_ERROR_WANT_CLIENT_HELLO_CB) return R_ASK;
    if (e == SSL_ERROR_ZERO_RETURN) return R_END;
    long v = SSL_get_verify_result(c->ssl);
    if (e == SSL_ERROR_SYSCALL && !ERR_peek_error()) { if (r == 0 || errno == 0) return R_END; set_errno(); return R_ERR; }
    if (v != X509_V_OK) { set_err("TLS: %s", X509_verify_cert_error_string(v)); ERR_clear_error(); }
    else set_err("TLS: %s", ssl_msg());
    return R_ERR;
}
/* The handshake: R_END when done. */
u64 lc_conn_handshake(u64 h) {
    conn_t *c = P(conn_t, h);
    if (!c->ssl || !c->hs) return R_END;
    ERR_clear_error(); g_sni[0] = 0;
    int r = SSL_do_handshake(c->ssl);
    if (r == 1) { c->hs = 0; return R_END; }
    u64 k = ssl_code(c, r);
    if (k == R_END) { set_err("TLS: connection closed during the handshake"); return R_ERR; }
    return k;
}
/* The host that the last handshake named. */
const char *lc_sni(void) { return g_sni; }
/* Reads once, up to max bytes, into the input buffer. */
u64 lc_conn_fill(u64 h, u64 max) {
    conn_t *c = P(conn_t, h);
    buf_room(&c->in, max);
    uint8_t *p = BP(&c->in) + c->in.len;
    if (c->ssl) {
        ERR_clear_error(); errno = 0;
        int r = SSL_read(c->ssl, p, (int)max);
        if (r > 0) { c->in.len += (size_t)r; return R_BASE + (u64)r; }
        return ssl_code(c, r);
    }
    for (;;) {
        ssize_t k = read(c->fd, p, max);
        if (k > 0) { c->in.len += (size_t)k; return R_BASE + (u64)k; }
        if (!k) return R_END;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return R_READ;
        set_errno();
        return R_ERR;
    }
}
/* Writes what the output buffer holds: R_END when it is empty. */
u64 lc_conn_flush(u64 h) {
    conn_t *c = P(conn_t, h);
    while (c->out.len) {
        ssize_t k;
        if (c->ssl) {
            ERR_clear_error(); errno = 0;
            SSL_set_mode(c->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
            int r = SSL_write(c->ssl, BP(&c->out), (int)(c->out.len > (1 << 30) ? 1 << 30 : c->out.len));
            if (r <= 0) { u64 e = ssl_code(c, r); if (e == R_END) { set_err("connection closed"); return R_ERR; } return e; }
            k = r;
        } else {
            k = send(c->fd, BP(&c->out), c->out.len, MSG_NOSIGNAL);
            if (k < 0 && errno == ENOTSOCK) k = write(c->fd, BP(&c->out), c->out.len);
            if (k < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return R_WRITE;
                set_errno();
                return R_ERR;
            }
        }
        c->out.off += (size_t)k; c->out.len -= (size_t)k;
    }
    c->out.off = 0;
    if (c->out.cap > (1 << 20)) { free(c->out.p); c->out.p = NULL; c->out.cap = 0; }
    return R_END;
}
unit_t lc_conn_shut(u64 h) { conn_t *c = P(conn_t, h); if (c->ssl) SSL_shutdown(c->ssl); else shutdown(c->fd, SHUT_WR); return 0; }
/* An idle connection's peer has closed it (or sent something unexpected). */
u64 lc_conn_stale(u64 h) { conn_t *c = P(conn_t, h); uint8_t b; ssize_t k = recv(c->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT); return !(k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)); }

/* ---------------------------------------------------------------- child processes */

typedef struct { char **argv, **envp; size_t na, ne; char *cwd; int in, out, err; pid_t pid; int done, status; uint64_t uid, gid; char *cgroup, *keep; } proc_t;
static void push_s(char ***v, size_t *n, const char *s) { *v = xr(*v, (*n + 2) * sizeof(char *)); (*v)[(*n)++] = strdup(s); (*v)[*n] = NULL; }
u64 lc_proc_new(void) { proc_t *p = xm(sizeof *p); memset(p, 0, sizeof *p); p->in = p->out = p->err = -1; p->uid = p->gid = NONE_POS; p->envp = xm(sizeof(char *)); p->envp[0] = NULL; return U(p); }
unit_t lc_proc_arg(u64 h, const char *s) { proc_t *p = P(proc_t, h); push_s(&p->argv, &p->na, s); return 0; }
unit_t lc_proc_env(u64 h, const char *s) { proc_t *p = P(proc_t, h); push_s(&p->envp, &p->ne, s); return 0; }
unit_t lc_proc_cwd(u64 h, const char *s) { P(proc_t, h)->cwd = strdup(s); return 0; }
unit_t lc_proc_user(u64 h, u64 uid, u64 gid) { proc_t *p = P(proc_t, h); p->uid = uid; p->gid = gid; return 0; }
unit_t lc_proc_cgroup(u64 h, const char *s) { P(proc_t, h)->cgroup = strdup(s); return 0; }
/* uid << 32 | gid, plus 1; 0 for no such user. */
u64 lc_user_id(const char *name) { struct passwd *w = getpwnam(name); return w ? ((u64)w->pw_uid << 32 | (u64)w->pw_gid) + 1 : 0; }
/* Writes the seccomp filter for caged Workers: the system calls that they have no use
 * for, and that attacks on the kernel begin with, fail with EPERM; the rest pass. */
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
u64 lc_seccomp_file(const char *path) {
    static const long deny[] = {
        SYS_ptrace, SYS_process_vm_readv, SYS_process_vm_writev, SYS_mount, SYS_umount2, SYS_pivot_root, SYS_setns, SYS_keyctl, SYS_add_key,
        SYS_request_key, SYS_bpf, SYS_userfaultfd, SYS_perf_event_open, SYS_kexec_load, SYS_kexec_file_load, SYS_init_module, SYS_finit_module,
        SYS_delete_module, SYS_swapon, SYS_swapoff, SYS_reboot, SYS_acct, SYS_quotactl, SYS_open_by_handle_at, SYS_name_to_handle_at, SYS_syslog,
        SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register, SYS_fanotify_init, SYS_move_mount, SYS_open_tree, SYS_fsopen, SYS_fsconfig,
        SYS_fsmount, SYS_fspick,
#ifdef __x86_64__
        SYS_iopl, SYS_ioperm, SYS_modify_ldt, SYS_uselib,
#endif
    };
#ifdef __x86_64__
    const uint32_t arch = AUDIT_ARCH_X86_64;
#else
    const uint32_t arch = AUDIT_ARCH_AARCH64;
#endif
    enum { N = sizeof deny / sizeof *deny };
    struct sock_filter f[N + 7]; int k = 0;
    f[k++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 1, 0);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, 0x80000000u /* kill the process */);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#ifdef __x86_64__
    f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u /* x32 */, N + 1, 0);
#endif
    for (int i = 0; i < N; i++) f[k++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)deny[i], (uint8_t)(N - i), 0);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    f[k++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    int d = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    size_t n = (size_t)k * sizeof *f;
    int ok = d >= 0 && write(d, f, n) == (ssize_t)n;
    if (!ok) set_errno();
    if (d >= 0) close(d);
    return (u64)ok;
}
#else
u64 lc_seccomp_file(const char *path) { (void)path; set_err("unsupported"); return 0; }
#endif
/* A file that the child gets open as descriptor 10 (opened before it changes user). */
unit_t lc_proc_keep(u64 h, const char *path) { P(proc_t, h)->keep = strdup(path); return 0; }
u64 lc_proc_start(u64 h) {
    proc_t *p = P(proc_t, h);
    int i[2], o[2], e[2], x[2];
    if (pipe(i)) { set_errno(); return 0; }
    if (pipe(o)) { set_errno(); close(i[0]); close(i[1]); return 0; }
    if (pipe(e)) { set_errno(); close(i[0]); close(i[1]); close(o[0]); close(o[1]); return 0; }
    if (pipe(x)) { set_errno(); return 0; }
    for (int k = 0; k < 2; k++) { cloexec(i[k]); cloexec(o[k]); cloexec(e[k]); cloexec(x[k]); }
    char **oldenv = environ;
    pid_t pid = fork();
    if (pid < 0) { set_errno(); return 0; }
    if (!pid) {
        int bad = 0;
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGCHLD, SIG_DFL);
        dup2(i[0], 0); dup2(o[1], 1); dup2(e[1], 2);
        if (p->keep) { int f = open(p->keep, O_RDONLY); if (f < 0) bad = errno; else if (f != 10) { dup2(f, 10); close(f); } }
        if (p->cgroup) { int f = open(p->cgroup, O_WRONLY); if (f >= 0) { ssize_t k = write(f, "0", 1); (void)k; close(f); } }
#ifdef __linux__
        /* The right to listen on port 80 (systemd's AmbientCapabilities) is
           leecloud's alone; bubblewrap also refuses to start with it. */
        prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
        if (!bad && p->gid != NONE_POS) { if (setgroups(0, NULL) || setgid((gid_t)p->gid)) bad = errno; }
        if (!bad && p->uid != NONE_POS && setuid((uid_t)p->uid)) bad = errno;
        prctl(PR_SET_PDEATHSIG, SIGKILL);   /* last: a change of user clears it */
#endif
        if (!bad && p->cwd && chdir(p->cwd)) bad = errno;
        if (!bad) { environ = p->envp; (void)oldenv; execvp(p->argv[0], p->argv); bad = errno; }
        ssize_t k = write(x[1], &bad, sizeof bad); (void)k;
        _exit(127);
    }
    close(i[0]); close(o[1]); close(e[1]); close(x[1]);
    int bad = 0;
    ssize_t k;
    do k = read(x[0], &bad, sizeof bad); while (k < 0 && errno == EINTR);
    close(x[0]);
    if (k == sizeof bad) { waitpid(pid, NULL, 0); close(i[1]); close(o[0]); close(e[0]); set_err("%s", strerror(bad)); return bad == ENOENT ? 2 : 0; }
    nonblock(o[0]); nonblock(e[0]);
    p->in = i[1]; p->out = o[0]; p->err = e[0]; p->pid = pid;
    return 1;
}
u64 lc_proc_pid(u64 h) { return (u64)P(proc_t, h)->pid; }
/* Hands over a pipe end: 0 stdin, 1 stdout, 2 stderr (descriptor + 1; 0 when taken). */
u64 lc_proc_pipe(u64 h, u64 k) { proc_t *p = P(proc_t, h); int *f = k == 0 ? &p->in : k == 1 ? &p->out : &p->err; int r = *f; *f = -1; return (u64)(r + 1); }
/* 0 while running, else 1 + the exit status (128 + n for signal n). */
u64 lc_proc_poll(u64 h) {
    proc_t *p = P(proc_t, h);
    if (!p->pid) return 128;
    if (!p->done) {
        int s; pid_t r = waitpid(p->pid, &s, WNOHANG);
        if (r == p->pid) { p->done = 1; p->status = WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s); }
        else if (r < 0 && errno == ECHILD) { p->done = 1; p->status = 127; }
    }
    return p->done ? 1 + (u64)p->status : 0;
}
unit_t lc_proc_kill(u64 h, u64 hard) { proc_t *p = P(proc_t, h); if (p->pid && !p->done) { kill(-p->pid, hard ? SIGKILL : SIGTERM); kill(p->pid, hard ? SIGKILL : SIGTERM); } return 0; }
unit_t lc_proc_free(u64 h) {
    proc_t *p = P(proc_t, h);
    for (size_t i = 0; i < p->na; i++) free(p->argv[i]);
    for (size_t i = 0; i < p->ne; i++) free(p->envp[i]);
    free(p->argv); free(p->envp); free(p->cwd); free(p->cgroup); free(p->keep);
    if (p->in >= 0) close(p->in);
    if (p->out >= 0) close(p->out);
    if (p->err >= 0) close(p->err);
    free(p);
    return 0;
}
unit_t lc_set_nonblock(u64 fd) { nonblock((int)fd); return 0; }

/* ---------------------------------------------------------------- compression */

typedef struct { int kind; z_stream z; BrotliEncoderState *br; } zip_t;
/* 1 gzip, 2 brotli, 3 gunzip. */
u64 lc_zip_new(u64 kind, u64 level) {
    zip_t *z = xm(sizeof *z); memset(z, 0, sizeof *z); z->kind = (int)kind;
    if (kind == 1) deflateInit2(&z->z, (int)level, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY);
    else if (kind == 3) inflateInit2(&z->z, 47);
    else { z->br = BrotliEncoderCreateInstance(NULL, NULL, NULL); BrotliEncoderSetParameter(z->br, BROTLI_PARAM_QUALITY, (uint32_t)level); BrotliEncoderSetParameter(z->br, BROTLI_PARAM_LGWIN, 19); }
    return U(z);
}
unit_t lc_zip_free(u64 h) { zip_t *z = P(zip_t, h); if (z->kind == 1) deflateEnd(&z->z); else if (z->kind == 3) inflateEnd(&z->z); else BrotliEncoderDestroyInstance(z->br); free(z); return 0; }
/* Takes all of `in` (emptied) and appends to `out`. how: 0 more, 1 flush, 2 finish. 0 on bad data. */
u64 lc_zip_run(u64 h, u64 in, u64 out, u64 how) {
    zip_t *z = P(zip_t, h); buf_t *i = P(buf_t, in), *o = P(buf_t, out);
    const uint8_t *p = BP(i); size_t n = i->len;
    int ok = 1;
    if (z->kind == 2) {
        BrotliEncoderOperation op = how == 2 ? BROTLI_OPERATION_FINISH : how == 1 ? BROTLI_OPERATION_FLUSH : BROTLI_OPERATION_PROCESS;
        do {
            buf_room(o, 16384);
            size_t av = 16384; uint8_t *q = BP(o) + o->len;
            if (!BrotliEncoderCompressStream(z->br, op, &n, &p, &av, &q, NULL)) { ok = 0; break; }
            o->len += 16384 - av;
        } while (n || BrotliEncoderHasMoreOutput(z->br));
    } else {
        z->z.next_in = (Bytef *)p; 
        int fl = how == 2 ? Z_FINISH : how == 1 ? Z_SYNC_FLUSH : Z_NO_FLUSH;
        for (;;) {
            size_t k = n > (1u << 30) ? 1u << 30 : n;
            z->z.avail_in = (uInt)k;
            buf_room(o, 32768);
            z->z.next_out = BP(o) + o->len; z->z.avail_out = 32768;
            int r = z->kind == 1 ? deflate(&z->z, fl) : inflate(&z->z, Z_NO_FLUSH);
            o->len += 32768 - z->z.avail_out;
            n -= k - z->z.avail_in;
            if (r == Z_STREAM_END) { if (z->kind == 3 && n) { inflateReset(&z->z); continue; } break; }
            if (r != Z_OK && r != Z_BUF_ERROR) { ok = 0; set_err("bad compressed data"); break; }
            if (z->z.avail_out) break;
        }
    }
    i->off = i->len = 0;
    return (u64)ok;
}

/* ---------------------------------------------------------------- SQLite */

typedef struct { char *sql; sqlite3_stmt *st; int busy; u64 used; } cached_t;
/* SQL functions over vectors kept as little-endian float32 blobs (Vectorize):
 * vec_pack('[1,2]') a blob, vec_json(blob) its JSON, vec_score(a, b, metric)
 * the dot product, the euclidean distance or the cosine. */
static void sql_vec_pack(sqlite3_context *c, int n, sqlite3_value **v) {
    (void)n;
    const char *t = (const char *)sqlite3_value_text(v[0]);
    buf_t b = {0};
    while (t && *t) {
        char *e; double d = strtod(t, &e);
        if (e == t) { t++; continue; }
        float f = (float)d; buf_put(&b, &f, 4); t = e;
    }
    sqlite3_result_blob64(c, b.len ? (void *)BP(&b) : "", b.len, SQLITE_TRANSIENT);
    free(b.p);
}
static void put_real(buf_t *b, double d);
static void sql_vec_json(sqlite3_context *c, int n, sqlite3_value **v) {
    (void)n;
    int len = sqlite3_value_bytes(v[0]) / 4; const float *p = sqlite3_value_blob(v[0]);
    buf_t b = {0}; char t[40];
    buf_puts(&b, "[");
    for (int i = 0; i < len; i++) {
        for (int k = 6; k <= 9; k++) { snprintf(t, sizeof t, "%.*g", k, (double)p[i]); if (strtof(t, NULL) == p[i]) break; }
        if (i) buf_puts(&b, ",");
        buf_puts(&b, isfinite(p[i]) ? t : "0");
    }
    buf_puts(&b, "]");
    sqlite3_result_text64(c, (const char *)BP(&b), b.len, SQLITE_TRANSIENT, SQLITE_UTF8);
    free(b.p);
}
static void sql_vec_score(sqlite3_context *c, int n, sqlite3_value **v) {
    (void)n;
    int la = sqlite3_value_bytes(v[0]) / 4, lb = sqlite3_value_bytes(v[1]) / 4;
    const float *a = sqlite3_value_blob(v[0]), *b = sqlite3_value_blob(v[1]);
    const char *m = (const char *)sqlite3_value_text(v[2]);
    if (la != lb || !m) { sqlite3_result_null(c); return; }
    float dot = 0, na = 0, nb = 0, d2 = 0;
    for (int i = 0; i < la; i++) { dot += a[i] * b[i]; na += a[i] * a[i]; nb += b[i] * b[i]; float d = a[i] - b[i]; d2 += d * d; }
    double r = !strcmp(m, "dot-product") ? dot : !strcmp(m, "euclidean") ? sqrtf(d2) : na == 0 || nb == 0 ? 0 : dot / (sqrtf(na) * sqrtf(nb));
    sqlite3_result_double(c, r);
}
typedef struct { sqlite3 *db; cached_t c[24]; u64 tick; } db_t;
u64 lc_db_open(const char *path) {
    db_t *d = xm(sizeof *d); memset(d, 0, sizeof *d);
    if (sqlite3_open_v2(path, &d->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI, NULL) != SQLITE_OK) {
        set_err("%s", d->db ? sqlite3_errmsg(d->db) : "out of memory"); sqlite3_close(d->db); free(d); return 0;
    }
    sqlite3_extended_result_codes(d->db, 1);
    sqlite3_busy_timeout(d->db, 5000);
    int fl = SQLITE_UTF8 | SQLITE_DETERMINISTIC;
    sqlite3_create_function(d->db, "vec_pack", 1, fl, NULL, sql_vec_pack, NULL, NULL);
    sqlite3_create_function(d->db, "vec_json", 1, fl, NULL, sql_vec_json, NULL, NULL);
    sqlite3_create_function(d->db, "vec_score", 3, fl, NULL, sql_vec_score, NULL, NULL);
    return U(d);
}
unit_t lc_db_close(u64 h) {
    db_t *d = P(db_t, h);
    for (int i = 0; i < 24; i++) if (d->c[i].st) { sqlite3_finalize(d->c[i].st); free(d->c[i].sql); }
    sqlite3_close_v2(d->db); free(d);
    return 0;
}
/* A consistent copy of a database, also while others write to it (the online
 * backup API). 1 when done. */
u64 lc_db_backup(const char *from, const char *to) {
    sqlite3 *a = NULL, *b = NULL; int ok = 0;
    if (sqlite3_open_v2(from, &a, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK && sqlite3_open(to, &b) == SQLITE_OK) {
        sqlite3_busy_timeout(a, 5000);
        sqlite3_backup *k = sqlite3_backup_init(b, "main", a, "main");
        if (k) {
            int r;
            do { r = sqlite3_backup_step(k, 256); if (r == SQLITE_BUSY || r == SQLITE_LOCKED) sqlite3_sleep(20); } while (r == SQLITE_OK || r == SQLITE_BUSY || r == SQLITE_LOCKED);
            ok = sqlite3_backup_finish(k) == SQLITE_OK && r == SQLITE_DONE;
        }
        if (!ok) set_err("%s", sqlite3_errmsg(b));
    } else set_err("%s", sqlite3_errmsg(b ? b : a));
    sqlite3_close(b); sqlite3_close(a);
    return (u64)ok;
}
const char *lc_db_err(u64 h) { return sqlite3_errmsg(P(db_t, h)->db); }
/* A cached statement, ready to bind; give it back with lc_st_done. 0 on error. */
u64 lc_db_stmt(u64 h, const char *sql) {
    db_t *d = P(db_t, h);
    cached_t *slot = NULL;
    for (int i = 0; i < 24; i++) {
        cached_t *c = &d->c[i];
        if (c->st && !c->busy && !strcmp(c->sql, sql)) { c->busy = 1; c->used = ++d->tick; return U(c->st); }
        if (!c->busy && (!slot || (slot->st && (!c->st || c->used < slot->used)))) slot = c;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(d->db, sql, -1, &st, NULL) != SQLITE_OK || !st) { set_err("%s", st ? "" : sqlite3_errmsg(d->db)); if (sqlite3_errcode(d->db) == SQLITE_OK) set_err("empty statement"); return 0; }
    if (slot) {
        if (slot->st) { sqlite3_finalize(slot->st); free(slot->sql); }
        slot->st = st; slot->sql = strdup(sql); slot->busy = 1; slot->used = ++d->tick;
    }
    return U(st);
}
unit_t lc_st_done(u64 h, u64 s) {
    db_t *d = P(db_t, h); sqlite3_stmt *st = P(sqlite3_stmt, s);
    for (int i = 0; i < 24; i++) if (d->c[i].st == st) { sqlite3_reset(st); sqlite3_clear_bindings(st); d->c[i].busy = 0; return 0; }
    sqlite3_finalize(st);
    return 0;
}
/* Runs statements one after another from the text in a buffer. Returns 1 + how many ran, 0 on error. */
u64 lc_db_script(u64 h, const char *sql) {
    db_t *d = P(db_t, h);
    u64 n = 0;
    while (*sql) {
        sqlite3_stmt *st = NULL; const char *tail = NULL;
        if (sqlite3_prepare_v2(d->db, sql, -1, &st, &tail) != SQLITE_OK) { set_err("%s", sqlite3_errmsg(d->db)); return 0; }
        if (st) {
            int r;
            while ((r = sqlite3_step(st)) == SQLITE_ROW) {}
            if (r != SQLITE_DONE) { set_err("%s", sqlite3_errmsg(d->db)); sqlite3_finalize(st); return 0; }
            sqlite3_finalize(st); n++;
        }
        sql = tail;
    }
    return n + 1;
}
u64 lc_db_changes(u64 h) { return (u64)sqlite3_changes64(P(db_t, h)->db); }
const char *lc_db_rowid(u64 h) { char *r = ret_buf(24); snprintf(r, 24, "%lld", (long long)sqlite3_last_insert_rowid(P(db_t, h)->db)); return r; }
u64 lc_st_params(u64 s) { return (u64)sqlite3_bind_parameter_count(P(sqlite3_stmt, s)); }
u64 lc_st_readonly(u64 s) { return (u64)sqlite3_stmt_readonly(P(sqlite3_stmt, s)); }
u64 lc_st_null(u64 s, u64 i) { return sqlite3_bind_null(P(sqlite3_stmt, s), (int)i) == SQLITE_OK; }
u64 lc_st_int(u64 s, u64 i, u64 v) { return sqlite3_bind_int64(P(sqlite3_stmt, s), (int)i, (sqlite3_int64)v) == SQLITE_OK; }
/* A JSON number: an integer when it is one that fits, else a real. */
u64 lc_st_num(u64 s, u64 i, const char *t) {
    char *e; errno = 0;
    long long v = strtoll(t, &e, 10);
    if (!*e && !errno) return sqlite3_bind_int64(P(sqlite3_stmt, s), (int)i, v) == SQLITE_OK;
    return sqlite3_bind_double(P(sqlite3_stmt, s), (int)i, strtod(t, NULL)) == SQLITE_OK;
}
u64 lc_st_text(u64 s, u64 i, const char *t) { return sqlite3_bind_text(P(sqlite3_stmt, s), (int)i, t, -1, SQLITE_TRANSIENT) == SQLITE_OK; }
u64 lc_st_blob(u64 s, u64 i, u64 b) { buf_t *x = P(buf_t, b); return sqlite3_bind_blob64(P(sqlite3_stmt, s), (int)i, x->len ? BP(x) : (uint8_t *)"", x->len, SQLITE_TRANSIENT) == SQLITE_OK; }
/* 0 done, 1 a row, 2 error (lc_err). */
u64 lc_st_step(u64 s) {
    sqlite3_stmt *st = P(sqlite3_stmt, s);
    int r = sqlite3_step(st);
    if (r == SQLITE_ROW) return 1;
    if (r == SQLITE_DONE) return 0;
    set_err("%s", sqlite3_errmsg(sqlite3_db_handle(st)));
    return 2;
}
u64 lc_st_cols(u64 s) { return (u64)sqlite3_column_count(P(sqlite3_stmt, s)); }
const char *lc_st_name(u64 s, u64 i) { const char *n = sqlite3_column_name(P(sqlite3_stmt, s), (int)i); return n ? n : ""; }
/* 1 integer, 2 real, 3 text, 4 blob, 5 null. */
u64 lc_st_type(u64 s, u64 i) { return (u64)sqlite3_column_type(P(sqlite3_stmt, s), (int)i); }
const char *lc_st_str(u64 s, u64 i) { const char *t = (const char *)sqlite3_column_text(P(sqlite3_stmt, s), (int)i); return t ? t : ""; }
u64 lc_st_nat(u64 s, u64 i) { sqlite3_int64 v = sqlite3_column_int64(P(sqlite3_stmt, s), (int)i); return v < 0 ? 0 : (u64)v; }
unit_t lc_st_bytes(u64 s, u64 i, u64 b) {
    const void *p = sqlite3_column_blob(P(sqlite3_stmt, s), (int)i);
    buf_put(P(buf_t, b), p, (size_t)sqlite3_column_bytes(P(sqlite3_stmt, s), (int)i));
    return 0;
}
static void put_real(buf_t *b, double d) {
    char t[40];
    if (!isfinite(d)) { buf_puts(b, "null"); return; }
    for (int p = 15; p <= 17; p++) { snprintf(t, sizeof t, "%.*g", p, d); if (strtod(t, NULL) == d) break; }
    if (!strpbrk(t, ".eE")) strcat(t, ".0");
    buf_puts(b, t);
}
/* The value of column i as JSON (a blob as an array of numbers, as D1 does). */
unit_t lc_st_json(u64 s, u64 i, u64 h) {
    sqlite3_stmt *st = P(sqlite3_stmt, s); buf_t *b = P(buf_t, h); char t[32];
    switch (sqlite3_column_type(st, (int)i)) {
    case SQLITE_INTEGER: snprintf(t, sizeof t, "%lld", (long long)sqlite3_column_int64(st, (int)i)); buf_puts(b, t); break;
    case SQLITE_FLOAT: put_real(b, sqlite3_column_double(st, (int)i)); break;
    case SQLITE_TEXT: { const uint8_t *p = sqlite3_column_text(st, (int)i); put_json(b, p, (size_t)sqlite3_column_bytes(st, (int)i)); break; }
    case SQLITE_BLOB: {
        const uint8_t *p = sqlite3_column_blob(st, (int)i); int n = sqlite3_column_bytes(st, (int)i);
        buf_puts(b, "[");
        for (int k = 0; k < n; k++) { snprintf(t, sizeof t, k ? ",%d" : "%d", p[k]); buf_puts(b, t); }
        buf_puts(b, "]");
        break;
    }
    default: buf_puts(b, "null");
    }
    return 0;
}
/* The value as an SQL literal (d1 export). */
unit_t lc_st_sql(u64 s, u64 i, u64 h) {
    sqlite3_stmt *st = P(sqlite3_stmt, s); buf_t *b = P(buf_t, h); char t[32];
    int n = 0;
    switch (sqlite3_column_type(st, (int)i)) {
    case SQLITE_INTEGER: snprintf(t, sizeof t, "%lld", (long long)sqlite3_column_int64(st, (int)i)); buf_puts(b, t); break;
    case SQLITE_FLOAT: put_real(b, sqlite3_column_double(st, (int)i)); break;
    case SQLITE_TEXT: {
        const char *p = (const char *)sqlite3_column_text(st, (int)i); n = sqlite3_column_bytes(st, (int)i);
        buf_puts(b, "'");
        for (int k = 0; k < n; k++) { if (p[k] == '\'') buf_puts(b, "'"); buf_put(b, p + k, 1); }
        buf_puts(b, "'");
        break;
    }
    case SQLITE_BLOB: { const uint8_t *p = sqlite3_column_blob(st, (int)i); n = sqlite3_column_bytes(st, (int)i); buf_puts(b, "X'"); for (int k = 0; k < n; k++) { snprintf(t, sizeof t, "%02x", p[k]); buf_puts(b, t); } buf_puts(b, "'"); break; }
    default: buf_puts(b, "NULL");
    }
    return 0;
}

/* ---------------------------------------------------------------- embedded files */

#include "embed.h"
u64 lc_embed_count(void) { return sizeof embed_files / sizeof *embed_files; }
const char *lc_embed_name(u64 i) { return embed_files[i].name; }
unit_t lc_embed_get(u64 i, u64 h) { buf_put(P(buf_t, h), embed_files[i].data, embed_files[i].len); return 0; }

/* The Date header, made once a second. */
const char *lc_http_date(void) {
    static time_t last; static char t[40];
    time_t now = time(NULL);
    if (now != last) { struct tm m; gmtime_r(&now, &m); strftime(t, sizeof t, "%a, %d %b %Y %H:%M:%S GMT", &m); last = now; }
    return t;
}
