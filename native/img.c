/* leecloud: pictures for `env.IMAGES`. Decoding, encoding and the loops over
 * pixels, with libpng, libjpeg, libwebp and giflib; which steps to take, in
 * what order and at what size is decided in src/Images.lee.
 * A picture is a handle to 8-bit RGBA pixels.
 */
#include <gif_lib.h>
#include <math.h>
#include <png.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <webp/decode.h>
#include <webp/encode.h>

typedef uint64_t u64;
typedef uint64_t unit_t;
typedef struct { uint8_t *p; size_t off, len, cap; } buf_t;
typedef struct { uint32_t w, h; uint8_t *p; } img_t;
#define IMG(h) ((img_t *)(uintptr_t)(h))
#define MAX_SIDE 12000

/* from lc.c */
#define set_err lc__set_err
void lc__set_err(const char *f, ...);
void lc__put(u64 h, const void *p, size_t n);

static img_t *img_new(uint32_t w, uint32_t h) {
    if (!w || !h || w > MAX_SIDE || h > MAX_SIDE || (size_t)w * h > (size_t)128 << 20) { set_err("圖片太大（寬高最多 %d）", MAX_SIDE); return NULL; }
    img_t *m = malloc(sizeof *m); m->w = w; m->h = h; m->p = calloc((size_t)w * h, 4);
    if (!m->p) { free(m); set_err("記憶體不夠"); return NULL; }
    return m;
}
static void img_swap(img_t *a, img_t *b) { free(a->p); *a = *b; free(b); }

/* ---- what it is */

static u64 g_w, g_h;
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
/* 0 unknown, 1 PNG, 2 JPEG, 3 WebP, 4 GIF, 5 AVIF, 6 SVG; the size in lc_img_iw/ih. */
u64 lc_img_kind(u64 h) {
    buf_t *b = (buf_t *)(uintptr_t)h; const uint8_t *p = b->p + b->off; size_t n = b->len;
    g_w = g_h = 0;
    if (n > 24 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8)) { g_w = be32(p + 16); g_h = be32(p + 20); return 1; }
    if (n > 3 && p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff) {
        for (size_t i = 2; i + 9 < n;) {
            if (p[i] != 0xff) { i++; continue; }
            uint8_t m = p[i + 1];
            if (m == 0xff) { i++; continue; }
            if (m == 1 || (m >= 0xd0 && m <= 0xd8)) { i += 2; continue; }
            if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) { g_h = p[i + 5] << 8 | p[i + 6]; g_w = p[i + 7] << 8 | p[i + 8]; break; }
            i += 2 + (size_t)(p[i + 2] << 8 | p[i + 3]);
        }
        return 2;
    }
    if (n > 16 && !memcmp(p, "RIFF", 4) && !memcmp(p + 8, "WEBP", 4)) { int w = 0, t = 0; if (WebPGetInfo(p, n, &w, &t)) { g_w = (u64)w; g_h = (u64)t; } return 3; }
    if (n > 10 && (!memcmp(p, "GIF87a", 6) || !memcmp(p, "GIF89a", 6))) { g_w = p[6] | p[7] << 8; g_h = p[8] | p[9] << 8; return 4; }
    if (n > 16 && !memcmp(p + 4, "ftypavi", 7)) return 5;
    char t[513]; size_t k = n < 512 ? n : 512, i = 0; memcpy(t, p, k); t[k] = 0;
    while (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t' || (uint8_t)t[i] == 0xef || (uint8_t)t[i] == 0xbb || (uint8_t)t[i] == 0xbf) i++;
    if (!strncmp(t + i, "<svg", 4) || (!strncmp(t + i, "<?xml", 5) && strstr(t, "<svg"))) return 6;
    return 0;
}
u64 lc_img_iw(void) { return g_w; }
u64 lc_img_ih(void) { return g_h; }

/* ---- decoding */

struct jerr { struct jpeg_error_mgr m; jmp_buf j; };
static void on_jerr(j_common_ptr c) { char t[JMSG_LENGTH_MAX]; c->err->format_message(c, t); set_err("圖片解不開：%s", t); longjmp(((struct jerr *)c->err)->j, 1); }
static void no_jmsg(j_common_ptr c) { (void)c; }

static img_t *dec_jpeg(const uint8_t *p, size_t n) {
    struct jpeg_decompress_struct d; struct jerr e;
    img_t *volatile m = NULL; uint8_t *volatile row = NULL;
    d.err = jpeg_std_error(&e.m); e.m.error_exit = on_jerr; e.m.output_message = no_jmsg;
    if (setjmp(e.j)) { jpeg_destroy_decompress(&d); if (m) { free(m->p); free(m); } free(row); return NULL; }
    jpeg_create_decompress(&d);
    jpeg_mem_src(&d, p, n);
    jpeg_read_header(&d, TRUE);
    d.out_color_space = d.jpeg_color_space == JCS_CMYK || d.jpeg_color_space == JCS_YCCK ? JCS_CMYK : JCS_RGB;
    jpeg_start_decompress(&d);
    m = img_new(d.output_width, d.output_height);
    if (!m) { jpeg_destroy_decompress(&d); return NULL; }
    row = malloc((size_t)d.output_width * d.output_components);
    while (d.output_scanline < d.output_height) {
        uint8_t *o = m->p + (size_t)d.output_scanline * m->w * 4; uint8_t *r = row;
        jpeg_read_scanlines(&d, &r, 1);
        for (uint32_t x = 0; x < m->w; x++, o += 4) {
            if (d.output_components == 4) { uint8_t *c = r + x * 4; for (int i = 0; i < 3; i++) o[i] = (uint8_t)(c[i] * c[3] / 255); }
            else memcpy(o, r + x * 3, 3);
            o[3] = 255;
        }
    }
    jpeg_finish_decompress(&d); jpeg_destroy_decompress(&d); free(row);
    return m;
}
static img_t *dec_png(const uint8_t *p, size_t n) {
    png_image im; memset(&im, 0, sizeof im); im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&im, p, n)) { set_err("圖片解不開：%s", im.message); return NULL; }
    im.format = PNG_FORMAT_RGBA;
    img_t *m = img_new(im.width, im.height);
    if (!m) { png_image_free(&im); return NULL; }
    if (!png_image_finish_read(&im, NULL, m->p, 0, NULL)) { set_err("圖片解不開：%s", im.message); free(m->p); free(m); return NULL; }
    return m;
}
static img_t *dec_webp(const uint8_t *p, size_t n) {
    int w, h;
    if (!WebPGetInfo(p, n, &w, &h)) { set_err("圖片解不開"); return NULL; }
    img_t *m = img_new((uint32_t)w, (uint32_t)h);
    if (m && !WebPDecodeRGBAInto(p, n, m->p, (size_t)w * (size_t)h * 4, w * 4)) { set_err("圖片解不開"); free(m->p); free(m); return NULL; }
    return m;
}
typedef struct { const uint8_t *p; size_t n; } gsrc_t;
static int gif_read(GifFileType *g, GifByteType *o, int n) { gsrc_t *s = g->UserData; if ((size_t)n > s->n) n = (int)s->n; memcpy(o, s->p, (size_t)n); s->p += n; s->n -= (size_t)n; return n; }
/* The first picture of a GIF. */
static img_t *dec_gif(const uint8_t *p, size_t n) {
    gsrc_t s = { p, n }; int err = 0;
    GifFileType *g = DGifOpen(&s, gif_read, &err);
    if (!g) { set_err("圖片解不開"); return NULL; }
    if (g->SWidth <= 0 || g->SHeight <= 0 || g->SWidth > MAX_SIDE || g->SHeight > MAX_SIDE) { set_err("圖片太大（寬高最多 %d）", MAX_SIDE); DGifCloseFile(g, &err); return NULL; }
    if (DGifSlurp(g) != GIF_OK && g->ImageCount < 1) { set_err("圖片解不開"); DGifCloseFile(g, &err); return NULL; }
    if (g->ImageCount < 1) { set_err("圖片是空的"); DGifCloseFile(g, &err); return NULL; }
    img_t *m = img_new((uint32_t)g->SWidth, (uint32_t)g->SHeight);
    SavedImage *f = &g->SavedImages[0];
    ColorMapObject *c = f->ImageDesc.ColorMap ? f->ImageDesc.ColorMap : g->SColorMap;
    GraphicsControlBlock gc; int clear = -1;
    if (DGifSavedExtensionToGCB(g, 0, &gc) == GIF_OK) clear = gc.TransparentColor;
    if (m && c && f->RasterBits)
        for (int y = 0; y < f->ImageDesc.Height; y++) for (int x = 0; x < f->ImageDesc.Width; x++) {
            int v = f->RasterBits[y * f->ImageDesc.Width + x], X = x + f->ImageDesc.Left, Y = y + f->ImageDesc.Top;
            if (v == clear || v >= c->ColorCount || X >= g->SWidth || Y >= g->SHeight) continue;
            uint8_t *o = m->p + ((size_t)Y * m->w + (size_t)X) * 4;
            o[0] = c->Colors[v].Red; o[1] = c->Colors[v].Green; o[2] = c->Colors[v].Blue; o[3] = 255;
        }
    DGifCloseFile(g, &err);
    return m;
}
u64 lc_img_decode(u64 h) {
    buf_t *b = (buf_t *)(uintptr_t)h; const uint8_t *p = b->p + b->off;
    img_t *m = NULL;
    switch (lc_img_kind(h)) {
    case 1: m = dec_png(p, b->len); break;
    case 2: m = dec_jpeg(p, b->len); break;
    case 3: m = dec_webp(p, b->len); break;
    case 4: m = dec_gif(p, b->len); break;
    default: set_err("不能讀這種圖片");
    }
    return (u64)(uintptr_t)m;
}

/* ---- pixels */

u64 lc_img_blank(u64 w, u64 h, u64 rgba) {
    img_t *m = img_new((uint32_t)w, (uint32_t)h);
    if (m) for (size_t i = 0, n = (size_t)w * h; i < n; i++) { uint8_t *o = m->p + i * 4; o[0] = (uint8_t)(rgba >> 24); o[1] = (uint8_t)(rgba >> 16); o[2] = (uint8_t)(rgba >> 8); o[3] = (uint8_t)rgba; }
    return (u64)(uintptr_t)m;
}
unit_t lc_img_free(u64 h) { if (h) { free(IMG(h)->p); free(IMG(h)); } return 0; }
u64 lc_img_w(u64 h) { return IMG(h)->w; }
u64 lc_img_h(u64 h) { return IMG(h)->h; }

static double lanczos(double x) { if (x == 0) return 1; if (x <= -3 || x >= 3) return 0; double p = M_PI * x; return 3 * sin(p) * sin(p / 3) / (p * p); }
/* The weights of sample `i` of `to` made from `from`; their number, the first in *a. */
static size_t weights(size_t from, size_t to, size_t i, float *w, long *a) {
    double r = (double)from / (double)to, s = r > 1 ? r : 1, sup = 3 * s, c = ((double)i + 0.5) * r, sum = 0;
    long b = (long)ceil(c + sup);
    *a = (long)floor(c - sup);
    if (*a < 0) *a = 0;
    if (b > (long)from) b = (long)from;
    size_t k = (size_t)(b - *a);
    for (size_t j = 0; j < k; j++) { w[j] = (float)lanczos(((double)(*a + (long)j) + 0.5 - c) / s); sum += w[j]; }
    for (size_t j = 0; j < k; j++) w[j] = (float)(w[j] / sum);
    return k;
}
static size_t support(size_t from, size_t to) { return from > to ? from / to * 6 + 16 : 16; }
/* Floats with the colours multiplied by the opacity. */
static float *to_float(const img_t *m) {
    size_t n = (size_t)m->w * m->h; float *f = malloc(n * 16);
    if (f) for (size_t i = 0; i < n; i++) { float a = m->p[i * 4 + 3] / 255.0f; for (int q = 0; q < 3; q++) f[i * 4 + q] = m->p[i * 4 + q] * a; f[i * 4 + 3] = m->p[i * 4 + 3]; }
    return f;
}
static uint8_t clamp8(float v) { return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f); }
static void from_float(img_t *m, const float *f) {
    for (size_t i = 0, n = (size_t)m->w * m->h; i < n; i++) { float a = f[i * 4 + 3]; if (a > 255) a = 255; for (int q = 0; q < 3; q++) m->p[i * 4 + q] = a <= 0 ? 0 : clamp8(f[i * 4 + q] * 255.0f / a); m->p[i * 4 + 3] = clamp8(a); }
}
/* These change the picture in place; 1 when done. */
u64 lc_img_resize(u64 h, u64 w, u64 t) {
    img_t *m = IMG(h), *r = img_new((uint32_t)w, (uint32_t)t);
    if (!r) return 0;
    size_t W = m->w, H = m->h, sn = support(W, w) + support(H, t); long a;
    float *b = malloc((size_t)w * H * 16), *c = malloc((size_t)w * t * 16), *k = malloc(sn * sizeof(float));
    int ok = b && c && k;
    if (ok) {
        for (size_t i = 0; i < w; i++) {
            size_t n = weights(W, w, i, k, &a);
            for (size_t y = 0; y < H; y++) {
                const uint8_t *p = m->p + (y * W + (size_t)a) * 4; float *o = b + (y * w + i) * 4, v[4] = {0};
                for (size_t j = 0; j < n; j++, p += 4) { float x = k[j] * p[3]; for (int q = 0; q < 3; q++) v[q] += x * p[q]; v[3] += x; }
                for (int q = 0; q < 3; q++) o[q] = v[q] / 255.0f;
                o[3] = v[3];
            }
        }
        for (size_t i = 0; i < t; i++) {
            size_t n = weights(H, t, i, k, &a); float *o = c + i * w * 4;
            memset(o, 0, (size_t)w * 16);
            for (size_t j = 0; j < n; j++) { const float *p = b + ((size_t)a + j) * w * 4; for (size_t x = 0; x < w * 4; x++) o[x] += k[j] * p[x]; }
        }
        from_float(r, c); img_swap(m, r);
    } else { set_err("記憶體不夠"); free(r->p); free(r); }
    free(b); free(c); free(k);
    return (u64)ok;
}
u64 lc_img_crop(u64 h, u64 x, u64 y, u64 w, u64 t) {
    img_t *m = IMG(h), *r = x + w <= m->w && y + t <= m->h ? img_new((uint32_t)w, (uint32_t)t) : NULL;
    if (!r) return 0;
    for (u64 i = 0; i < t; i++) memcpy(r->p + i * w * 4, m->p + ((y + i) * m->w + x) * 4, w * 4);
    img_swap(m, r);
    return 1;
}
/* A quarter turn clockwise. */
u64 lc_img_turn(u64 h) {
    img_t *m = IMG(h), *r = img_new(m->h, m->w);
    if (!r) return 0;
    for (uint32_t y = 0; y < m->h; y++) for (uint32_t x = 0; x < m->w; x++) memcpy(r->p + ((size_t)x * r->w + (m->h - 1 - y)) * 4, m->p + ((size_t)y * m->w + x) * 4, 4);
    img_swap(m, r);
    return 1;
}
/* 0 left and right, 1 top and bottom. */
unit_t lc_img_flip(u64 h, u64 v) {
    img_t *m = IMG(h); uint32_t W = m->w, H = m->h, a;
    if (v) for (uint32_t y = 0; y < H / 2; y++) for (uint32_t x = 0; x < W; x++) { uint8_t *p = m->p + ((size_t)y * W + x) * 4, *q = m->p + ((size_t)(H - 1 - y) * W + x) * 4; memcpy(&a, p, 4); memcpy(p, q, 4); memcpy(q, &a, 4); }
    else for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W / 2; x++) { uint8_t *p = m->p + ((size_t)y * W + x) * 4, *q = m->p + ((size_t)y * W + W - 1 - x) * 4; memcpy(&a, p, 4); memcpy(p, q, 4); memcpy(q, &a, 4); }
    return 0;
}
/* A gaussian blur; sigma in thousandths. */
u64 lc_img_blur(u64 h, u64 sigma) {
    img_t *m = IMG(h); double s = (double)sigma / 1000; int r = (int)ceil(s * 3);
    if (r < 1) return 1;
    float *a = to_float(m), *b = malloc((size_t)m->w * m->h * 16), *w = malloc(sizeof(float) * (size_t)(2 * r + 1));
    if (!a || !b || !w) { free(a); free(b); free(w); set_err("記憶體不夠"); return 0; }
    double sum = 0;
    for (int i = -r; i <= r; i++) sum += w[i + r] = (float)exp(-i * i / (2 * s * s));
    for (int i = 0; i <= 2 * r; i++) w[i] = (float)(w[i] / sum);
    long W = m->w, H = m->h;
    for (int pass = 0; pass < 2; pass++) {
        const float *in = pass ? b : a; float *out = pass ? a : b; long lim = pass ? H : W, st = pass ? W * 4 : 4;
        for (long y = 0; y < H; y++) for (long x = 0; x < W; x++) {
            long c = pass ? y : x; float t[4] = {0}; const float *p = in + (y * W + x) * 4;
            for (int i = -r; i <= r; i++) { long k = c + i; k = k < 0 ? 0 : k >= lim ? lim - 1 : k; const float *q = p + (k - c) * st; for (int j = 0; j < 4; j++) t[j] += w[i + r] * q[j]; }
            memcpy(out + (y * W + x) * 4, t, sizeof t);
        }
    }
    from_float(m, a); free(a); free(b); free(w);
    return 1;
}
/* Brightness and contrast in thousandths (1000 leaves them). */
unit_t lc_img_tone(u64 h, u64 bright, u64 contrast) {
    img_t *m = IMG(h); uint8_t t[256]; double b = (double)bright / 1000, c = (double)contrast / 1000; c *= c;
    for (int i = 0; i < 256; i++) { double v = clamp8((float)(i * b)); t[i] = clamp8((float)(((v / 255 - 0.5) * c + 0.5) * 255)); }
    for (size_t i = 0, n = (size_t)m->w * m->h; i < n; i++) for (int q = 0; q < 3; q++) m->p[i * 4 + q] = t[m->p[i * 4 + q]];
    return 0;
}
/* Draws `top` over `h`; x and y have 1 << 20 added, opacity in thousandths. */
unit_t lc_img_over(u64 h, u64 top, u64 x, u64 y, u64 opacity) {
    img_t *m = IMG(h), *t = IMG(top); long X = (long)x - (1 << 20), Y = (long)y - (1 << 20);
    for (long j = 0; j < (long)t->h; j++) for (long i = 0; i < (long)t->w; i++) {
        long a = X + i, b = Y + j;
        if (a < 0 || b < 0 || a >= (long)m->w || b >= (long)m->h) continue;
        uint8_t *s = t->p + ((size_t)j * t->w + (size_t)i) * 4, *d = m->p + ((size_t)b * m->w + (size_t)a) * 4;
        float sa = s[3] / 255.0f * (float)opacity / 1000.0f, da = d[3] / 255.0f, o = sa + da * (1 - sa);
        if (o <= 0) continue;
        for (int q = 0; q < 3; q++) d[q] = clamp8((s[q] * sa + d[q] * da * (1 - sa)) / o);
        d[3] = clamp8(o * 255);
    }
    return 0;
}

/* ---- encoding */

static int enc_jpeg(img_t *m, int q, u64 out) {
    struct jpeg_compress_struct c; struct jerr e; unsigned char *volatile mem = NULL; unsigned char *mp = NULL; unsigned long n = 0;
    uint8_t *volatile row = malloc((size_t)m->w * 3);
    c.err = jpeg_std_error(&e.m); e.m.error_exit = on_jerr; e.m.output_message = no_jmsg;
    if (setjmp(e.j)) { jpeg_destroy_compress(&c); free(row); free(mem); return 0; }
    jpeg_create_compress(&c); jpeg_mem_dest(&c, &mp, &n);
    c.image_width = m->w; c.image_height = m->h; c.input_components = 3; c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c); jpeg_set_quality(&c, q, TRUE); jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < c.image_height) {
        uint8_t *s = m->p + (size_t)c.next_scanline * m->w * 4, *r = row;
        for (uint32_t x = 0; x < m->w; x++) memcpy(r + x * 3, s + x * 4, 3);
        jpeg_write_scanlines(&c, &r, 1);
    }
    jpeg_finish_compress(&c); jpeg_destroy_compress(&c);
    mem = mp; lc__put(out, mp, n); free(mp); free(row);
    return 1;
}
static int gif_write(GifFileType *g, const GifByteType *p, int n) { lc__put(*(u64 *)g->UserData, p, (size_t)n); return n; }
/* Few colours: each keeps its own place in the palette; 0 when there are too many. */
static int exact_colors(const img_t *m, GifColorType *c, uint8_t *ix) {
    int k = 0;
    for (size_t i = 0, n = (size_t)m->w * m->h; i < n; i++) {
        const uint8_t *p = m->p + i * 4; int j = i ? ix[i - 1] : 0;
        if (p[3] < 128) { ix[i] = 0; continue; }
        if (!(j < k && c[j].Red == p[0] && c[j].Green == p[1] && c[j].Blue == p[2]))
            for (j = 0; j < k && !(c[j].Red == p[0] && c[j].Green == p[1] && c[j].Blue == p[2]); j++) ;
        if (j == k) { if (k == 255) return 0; c[k].Red = p[0]; c[k].Green = p[1]; c[k].Blue = p[2]; k++; }
        ix[i] = (uint8_t)j;
    }
    return 1;
}
static int enc_gif(img_t *m, u64 out) {
    size_t n = (size_t)m->w * m->h; int err, colors = 255, clear = 0, ok = 0;
    uint8_t *r = malloc(n * 3), *ix = malloc(n), *g = r + n, *b = r + 2 * n;
    for (size_t i = 0; i < n; i++) { r[i] = m->p[i * 4]; g[i] = m->p[i * 4 + 1]; b[i] = m->p[i * 4 + 2]; if (m->p[i * 4 + 3] < 128) clear = 1; }
    ColorMapObject *c = GifMakeMapObject(256, NULL);
    GifFileType *f = NULL;
    if ((exact_colors(m, c->Colors, ix) || GifQuantizeBuffer(m->w, m->h, &colors, r, g, b, ix, c->Colors) == GIF_OK) && (f = EGifOpen(&out, gif_write, &err))) {
        for (size_t i = 0; clear && i < n; i++) if (m->p[i * 4 + 3] < 128) ix[i] = 255;
        EGifSetGifVersion(f, true);
        ok = EGifPutScreenDesc(f, (int)m->w, (int)m->h, 8, 0, c) == GIF_OK;
        if (ok && clear) { GraphicsControlBlock gc = { DISPOSAL_UNSPECIFIED, false, 0, 255 }; GifByteType e[4]; EGifGCBToExtension(&gc, e); ok = EGifPutExtension(f, GRAPHICS_EXT_FUNC_CODE, 4, e) == GIF_OK; }
        ok = ok && EGifPutImageDesc(f, 0, 0, (int)m->w, (int)m->h, false, NULL) == GIF_OK;
        for (uint32_t y = 0; ok && y < m->h; y++) ok = EGifPutLine(f, ix + (size_t)y * m->w, (int)m->w) == GIF_OK;
        ok = EGifCloseFile(f, &err) == GIF_OK && ok;
    }
    GifFreeMapObject(c); free(r); free(ix);
    if (!ok) set_err("GIF 寫不出來");
    return ok;
}
/* Appends the picture to the buffer: 1 PNG, 2 JPEG, 3 WebP (quality 101: lossless), 4 GIF, 5 RGB, 6 RGBA. */
u64 lc_img_encode(u64 h, u64 kind, u64 quality, u64 out) {
    img_t *m = IMG(h); size_t n = (size_t)m->w * m->h;
    if (kind == 1) {
        png_image im; memset(&im, 0, sizeof im); im.version = PNG_IMAGE_VERSION; im.width = m->w; im.height = m->h; im.format = PNG_FORMAT_RGBA;
        png_alloc_size_t k = PNG_IMAGE_PNG_SIZE_MAX(im); uint8_t *t = malloc(k);
        int ok = t && png_image_write_to_memory(&im, t, &k, 0, m->p, 0, NULL);
        if (ok) lc__put(out, t, k); else set_err("PNG 寫不出來：%s", im.message);
        free(t); return (u64)ok;
    }
    if (kind == 2) return (u64)enc_jpeg(m, (int)quality, out);
    if (kind == 3) {
        uint8_t *t = NULL; size_t k = quality > 100 ? WebPEncodeLosslessRGBA(m->p, (int)m->w, (int)m->h, (int)m->w * 4, &t) : WebPEncodeRGBA(m->p, (int)m->w, (int)m->h, (int)m->w * 4, (float)quality, &t);
        if (k) lc__put(out, t, k); else set_err("WebP 寫不出來");
        WebPFree(t); return k != 0;
    }
    if (kind == 4) return (u64)enc_gif(m, out);
    if (kind == 5) { for (size_t i = 0; i < n; i++) lc__put(out, m->p + i * 4, 3); return 1; }
    lc__put(out, m->p, n * 4);
    return 1;
}
