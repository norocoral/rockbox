/***************************************************************************
 * Innioasis Y1 Auto Dynamic 240p -> 360p Precomputed Theme Upscaler
 *
 * When global_settings.y1_screen_resolution == 2 ("Auto Dynamic"), system
 * resolution remains native 480x360. If a loaded .wps/.sbs/.fms skin is
 * detected as 240p (320x240), all referenced BMP assets are precomputed at
 * 1.5x using Catmull-Rom bicubic interpolation (preserving #FF00FF chroma
 * transparency cleanly) and cached on disk under /.rockbox/.y1_upscaled/,
 * along with a 1.5x coordinate-scaled copy of the skin file.
 ***************************************************************************/

#include "config.h"
#ifdef INNIOASIS_Y1

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>
#include "splash.h"
#include "kernel.h"

#define SD_PREFIX "/mnt/sdcard"
#define CACHE_ROOT_RB "/.rockbox/.y1_upscaled"
#define CACHE_ROOT_FS SD_PREFIX CACHE_ROOT_RB

static void to_fs_path(const char *rb_path, char *out, size_t out_sz)
{
    if (strncmp(rb_path, SD_PREFIX "/", 12) == 0)
        snprintf(out, out_sz, "%s", rb_path);
    else if (rb_path[0] == '/')
        snprintf(out, out_sz, SD_PREFIX "%s", rb_path);
    else
        snprintf(out, out_sz, SD_PREFIX "/%s", rb_path);
}

static void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

static inline uint16_t rd16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static inline void wr32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static bool read_bmp_dims(const char *fs_path, int *out_w, int *out_h)
{
    FILE *f = fopen(fs_path, "rb");
    if (!f) return false;
    uint8_t hdr[26];
    bool ok = (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && hdr[0] == 'B' && hdr[1] == 'M');
    fclose(f);
    if (!ok) return false;
    int32_t w = (int32_t)rd32le(hdr + 18);
    int32_t h = (int32_t)rd32le(hdr + 22);
    if (h < 0) h = -h;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    *out_w = (int)w;
    *out_h = (int)h;
    return true;
}

static inline float catmull_rom(float t)
{
    float a = t < 0.0f ? -t : t;
    if (a < 1.0f)
        return (1.5f * a - 2.5f) * a * a + 1.0f;
    if (a < 2.0f)
        return ((-0.5f * a + 2.5f) * a - 4.0f) * a + 2.0f;
    return 0.0f;
}

static inline uint8_t clamp_u8(float v)
{
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)(v + 0.5f);
}

static inline bool is_chroma_key(uint8_t r, uint8_t g, uint8_t b)
{
    return (r == 255 && g == 0 && b == 255);
}

/* Load 1/4/8/16/24/32-bit BMP into RGB24 buffer (top-down), upscale 1.5x via
 * Catmull-Rom bicubic with exact #FF00FF chroma-key preservation, save 24-bit BMP. */
static bool upscale_bmp_1_5x(const char *src_fs, const char *dst_fs)
{
    FILE *f = fopen(src_fs, "rb");
    if (!f) return false;
    uint8_t hdr[54];
    if (fread(hdr, 1, 54, f) != 54 || hdr[0] != 'B' || hdr[1] != 'M') {
        fclose(f);
        return false;
    }

    uint32_t data_off = rd32le(hdr + 10);
    uint32_t dib_sz   = rd32le(hdr + 14);
    int32_t  sw       = (int32_t)rd32le(hdr + 18);
    int32_t  sh_raw   = (int32_t)rd32le(hdr + 22);
    uint16_t bpp      = rd16le(hdr + 28);
    uint32_t comp     = rd32le(hdr + 30);
    bool top_down     = (sh_raw < 0);
    int sh            = top_down ? -sh_raw : sh_raw;

    if (sw <= 0 || sh <= 0 || sw > 2048 || sh > 2048 || (comp != 0 && comp != 3)) {
        fclose(f);
        return false;
    }
    if (bpp != 24 && bpp != 32 && bpp != 16 && bpp != 8 && bpp != 4 && bpp != 1) {
        fclose(f);
        return false;
    }

    uint8_t pal[256 * 4];
    memset(pal, 0, sizeof(pal));
    if (bpp <= 8) {
        uint32_t pal_off = 14 + dib_sz;
        uint32_t pal_n = 1U << bpp;
        fseek(f, (long)pal_off, SEEK_SET);
        (void)fread(pal, 4, pal_n, f);
    }

    size_t row_bytes = (((size_t)sw * bpp + 31) / 32) * 4;
    uint8_t *row_buf = (uint8_t *)malloc(row_bytes);
    uint8_t *src_rgb = (uint8_t *)malloc((size_t)sw * (size_t)sh * 3);
    if (!row_buf || !src_rgb) {
        free(row_buf);
        free(src_rgb);
        fclose(f);
        return false;
    }

    fseek(f, (long)data_off, SEEK_SET);
    for (int y = 0; y < sh; y++) {
        if (fread(row_buf, 1, row_bytes, f) != row_bytes) {
            free(row_buf);
            free(src_rgb);
            fclose(f);
            return false;
        }
        int dy = top_down ? y : (sh - 1 - y);
        uint8_t *dst = src_rgb + (size_t)dy * (size_t)sw * 3;
        for (int x = 0; x < sw; x++) {
            uint8_t r = 0, g = 0, b = 0;
            if (bpp == 24) {
                b = row_buf[x * 3 + 0];
                g = row_buf[x * 3 + 1];
                r = row_buf[x * 3 + 2];
            } else if (bpp == 32) {
                b = row_buf[x * 4 + 0];
                g = row_buf[x * 4 + 1];
                r = row_buf[x * 4 + 2];
            } else if (bpp == 16) {
                uint16_t px = rd16le(row_buf + x * 2);
                if (comp == 3) { /* RGB565 */
                    r = (uint8_t)(((px >> 11) & 0x1f) * 255 / 31);
                    g = (uint8_t)(((px >> 5)  & 0x3f) * 255 / 63);
                    b = (uint8_t)((px & 0x1f) * 255 / 31);
                } else { /* RGB555 */
                    r = (uint8_t)(((px >> 10) & 0x1f) * 255 / 31);
                    g = (uint8_t)(((px >> 5)  & 0x1f) * 255 / 31);
                    b = (uint8_t)((px & 0x1f) * 255 / 31);
                }
            } else if (bpp == 8) {
                uint8_t ci = row_buf[x];
                b = pal[ci * 4 + 0]; g = pal[ci * 4 + 1]; r = pal[ci * 4 + 2];
            } else if (bpp == 4) {
                uint8_t ci = (x & 1) ? (row_buf[x >> 1] & 0x0f) : (row_buf[x >> 1] >> 4);
                b = pal[ci * 4 + 0]; g = pal[ci * 4 + 1]; r = pal[ci * 4 + 2];
            } else { /* 1-bit */
                uint8_t ci = (row_buf[x >> 3] >> (7 - (x & 7))) & 1;
                b = pal[ci * 4 + 0]; g = pal[ci * 4 + 1]; r = pal[ci * 4 + 2];
            }
            dst[x * 3 + 0] = r;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = b;
        }
    }
    fclose(f);
    free(row_buf);

    int dw = (sw * 3 + 1) / 2;
    int dh = (sh * 3 + 1) / 2;
    size_t out_row_bytes = (((size_t)dw * 24 + 31) / 32) * 4;
    uint8_t *out_row = (uint8_t *)calloc(1, out_row_bytes);
    if (!out_row) {
        free(src_rgb);
        return false;
    }

    char parent[512];
    snprintf(parent, sizeof(parent), "%s", dst_fs);
    char *sl = strrchr(parent, '/');
    if (sl) { *sl = '\0'; mkdir_p(parent); }

    FILE *of = fopen(dst_fs, "wb");
    if (!of) {
        free(out_row);
        free(src_rgb);
        return false;
    }

    uint32_t img_sz = (uint32_t)(out_row_bytes * (size_t)dh);
    uint8_t ohdr[54];
    memset(ohdr, 0, sizeof(ohdr));
    ohdr[0] = 'B'; ohdr[1] = 'M';
    wr32le(ohdr + 2, 54U + img_sz);
    wr32le(ohdr + 10, 54U);
    wr32le(ohdr + 14, 40U);
    wr32le(ohdr + 18, (uint32_t)dw);
    wr32le(ohdr + 22, (uint32_t)dh);
    wr16le(ohdr + 26, 1U);
    wr16le(ohdr + 28, 24U);
    wr32le(ohdr + 34, img_sz);
    fwrite(ohdr, 1, 54, of);

    float scale_x = (float)sw / (float)dw;
    float scale_y = (float)sh / (float)dh;

    for (int y = dh - 1; y >= 0; y--) {
        float sy = ((float)y + 0.5f) * scale_y - 0.5f;
        int iy = (int)sy;
        if (sy < 0.0f && sy != (float)iy) iy--;
        float fy = sy - (float)iy;
        float wy[4];
        for (int j = 0; j < 4; j++) wy[j] = catmull_rom(fy - (float)(j - 1));

        memset(out_row, 0, out_row_bytes);
        for (int x = 0; x < dw; x++) {
            float sx = ((float)x + 0.5f) * scale_x - 0.5f;
            int ix = (int)sx;
            if (sx < 0.0f && sx != (float)ix) ix--;
            float fx = sx - (float)ix;

            /* Nearest-pixel chroma-key check so #FF00FF transparency stays exact */
            int nx = (int)(sx + 0.5f);
            int ny = (int)(sy + 0.5f);
            if (nx < 0) nx = 0; else if (nx >= sw) nx = sw - 1;
            if (ny < 0) ny = 0; else if (ny >= sh) ny = sh - 1;
            const uint8_t *np = src_rgb + ((size_t)ny * (size_t)sw + (size_t)nx) * 3;
            if (is_chroma_key(np[0], np[1], np[2])) {
                out_row[x * 3 + 0] = 255;
                out_row[x * 3 + 1] = 0;
                out_row[x * 3 + 2] = 255;
                continue;
            }

            float wx[4];
            for (int i = 0; i < 4; i++) wx[i] = catmull_rom(fx - (float)(i - 1));

            float sr = 0.0f, sg = 0.0f, sb = 0.0f, wsum = 0.0f;
            for (int j = 0; j < 4; j++) {
                int cy = iy + j - 1;
                if (cy < 0) cy = 0; else if (cy >= sh) cy = sh - 1;
                for (int i = 0; i < 4; i++) {
                    int cx = ix + i - 1;
                    if (cx < 0) cx = 0; else if (cx >= sw) cx = sw - 1;
                    const uint8_t *p = src_rgb + ((size_t)cy * (size_t)sw + (size_t)cx) * 3;
                    if (is_chroma_key(p[0], p[1], p[2]))
                        continue;
                    float w = wx[i] * wy[j];
                    sr += p[0] * w;
                    sg += p[1] * w;
                    sb += p[2] * w;
                    wsum += w;
                }
            }
            if (wsum > 0.001f) {
                out_row[x * 3 + 0] = clamp_u8(sb / wsum);
                out_row[x * 3 + 1] = clamp_u8(sg / wsum);
                out_row[x * 3 + 2] = clamp_u8(sr / wsum);
            } else {
                out_row[x * 3 + 0] = np[2];
                out_row[x * 3 + 1] = np[1];
                out_row[x * 3 + 2] = np[0];
            }
        }
        fwrite(out_row, 1, out_row_bytes, of);
    }

    fclose(of);
    free(out_row);
    free(src_rgb);
    return true;
}

/* Upscale a Rockbox RB12 .fnt bitmap font by 1.5x using Catmull-Rom bicubic
 * interpolation (supports both depth=0 1-bit mono and depth=1 4-bit AA). */
#define RB12_MAX_16BIT_OFF 0xFFDBU

static bool upscale_fnt_1_5x(const char *src_fs, const char *dst_fs)
{
    FILE *f = fopen(src_fs, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 36 || fsz > 4 * 1024 * 1024) {
        fclose(f);
        return false;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) { fclose(f); return false; }
    if ((long)fread(buf, 1, (size_t)fsz, f) != fsz) {
        free(buf);
        fclose(f);
        return false;
    }
    fclose(f);

    if (memcmp(buf, "RB12", 4) != 0) {
        free(buf);
        return false;
    }

    uint16_t maxw      = rd16le(buf + 4);
    uint16_t h         = rd16le(buf + 6);
    uint16_t ascent    = rd16le(buf + 8);
    uint16_t depth     = rd16le(buf + 10);
    uint32_t firstchar = rd32le(buf + 12);
    uint32_t defchar   = rd32le(buf + 16);
    uint32_t nglyphs   = rd32le(buf + 20);
    uint32_t bits_sz   = rd32le(buf + 24);
    uint32_t noffset   = rd32le(buf + 28);
    uint32_t nwidth    = rd32le(buf + 32);

    if (h == 0 || maxw == 0 || nglyphs == 0 || nglyphs > 65536 || (depth != 0 && depth != 1)) {
        free(buf);
        return false;
    }

    size_t pos = 36 + (size_t)bits_sz;
    bool src_long_off = (bits_sz >= RB12_MAX_16BIT_OFF);
    if (src_long_off) pos = (pos + 3U) & ~3U;
    else              pos = (pos + 1U) & ~1U;

    const uint8_t *src_bits = buf + 36;
    const uint8_t *src_off_ptr = (noffset > 0) ? (buf + pos) : NULL;
    if (noffset > 0)
        pos += (size_t)noffset * (src_long_off ? 4U : 2U);
    const uint8_t *src_w_ptr = (nwidth > 0) ? (buf + pos) : NULL;
    if (pos + (size_t)nwidth > (size_t)fsz) {
        free(buf);
        return false;
    }

    int dh = (h * 3 + 1) / 2;
    int dascent = (ascent * 3 + 1) / 2;
    int dmaxw = (maxw * 3 + 1) / 2;
    if (dh > 255) dh = 255;
    if (dmaxw > 255) dmaxw = 255;

    uint32_t *dst_offs = (uint32_t *)calloc(nglyphs, sizeof(uint32_t));
    uint8_t  *dst_ws   = (uint8_t *)calloc(nglyphs, 1);
    size_t out_cap = (size_t)bits_sz * 3 + 4096;
    uint8_t  *dst_bits = (uint8_t *)malloc(out_cap);
    if (!dst_offs || !dst_ws || !dst_bits) {
        free(dst_offs); free(dst_ws); free(dst_bits); free(buf);
        return false;
    }

    size_t dst_used = 0;
    int src_strips = (h + 7) / 8;
    int dst_strips = (dh + 7) / 8;

    uint8_t *sg = (uint8_t *)malloc((size_t)(maxw > 0 ? maxw : 1) * (size_t)h);
    if (!sg) {
        free(dst_offs); free(dst_ws); free(dst_bits); free(buf);
        return false;
    }

    for (uint32_t g = 0; g < nglyphs; g++) {
        int sw = (src_w_ptr && g < nwidth) ? (int)src_w_ptr[g] : (int)maxw;
        int dw = (sw > 0) ? ((sw * 3 + 1) / 2) : 0;
        if (dw > 255) dw = 255;
        if (dw > dmaxw) dmaxw = dw;
        dst_ws[g] = (uint8_t)dw;
        dst_offs[g] = (uint32_t)dst_used;

        if (sw <= 0 || dw <= 0)
            continue;

        uint32_t soff = 0;
        if (src_off_ptr && g < noffset) {
            soff = src_long_off ? rd32le(src_off_ptr + g * 4)
                                : (uint32_t)rd16le(src_off_ptr + g * 2);
        } else {
            size_t gbytes = (depth == 0) ? ((size_t)src_strips * (size_t)maxw)
                                         : ((size_t)((maxw + 1) / 2) * (size_t)h);
            soff = (uint32_t)(g * gbytes);
        }

        size_t need = (depth == 0) ? ((size_t)dst_strips * (size_t)dw)
                                   : ((size_t)((dw + 1) / 2) * (size_t)dh);
        if (dst_used + need > out_cap) {
            size_t ncap = (dst_used + need) * 2;
            uint8_t *nb = (uint8_t *)realloc(dst_bits, ncap);
            if (!nb) {
                free(sg); free(dst_offs); free(dst_ws); free(dst_bits); free(buf);
                return false;
            }
            dst_bits = nb;
            out_cap = ncap;
        }
        uint8_t *out_g = dst_bits + dst_used;
        memset(out_g, 0, need);
        dst_used += need;

        /* Decode source glyph to 0..255 grayscale */
        memset(sg, 0, (size_t)sw * (size_t)h);
        if (depth == 0) {
            if ((size_t)soff + (size_t)src_strips * (size_t)sw <= (size_t)bits_sz) {
                const uint8_t *gb = src_bits + soff;
                for (int y = 0; y < h; y++) {
                    int srow = y >> 3;
                    uint8_t mask = (uint8_t)(1U << (y & 7));
                    for (int x = 0; x < sw; x++) {
                        if (gb[srow * sw + x] & mask)
                            sg[y * sw + x] = 255;
                    }
                }
            }
        } else {
            int sstride = (sw + 1) / 2;
            if ((size_t)soff + (size_t)sstride * (size_t)h <= (size_t)bits_sz) {
                const uint8_t *gb = src_bits + soff;
                for (int y = 0; y < h; y++) {
                    for (int x = 0; x < sw; x++) {
                        uint8_t b = gb[y * sstride + (x >> 1)];
                        uint8_t nib = (x & 1) ? (b >> 4) : (b & 0x0f);
                        sg[y * sw + x] = (uint8_t)(nib * 17);
                    }
                }
            }
        }

        /* Upscale glyph 1.5x with Catmull-Rom bicubic */
        float scale_x = (float)sw / (float)dw;
        float scale_y = (float)h / (float)dh;
        int dstride = (dw + 1) / 2;
        for (int y = 0; y < dh; y++) {
            float sy = ((float)y + 0.5f) * scale_y - 0.5f;
            int iy = (int)sy;
            if (sy < 0.0f && sy != (float)iy) iy--;
            float fy = sy - (float)iy;
            float wy[4];
            for (int j = 0; j < 4; j++) wy[j] = catmull_rom(fy - (float)(j - 1));

            for (int x = 0; x < dw; x++) {
                float sx = ((float)x + 0.5f) * scale_x - 0.5f;
                int ix = (int)sx;
                if (sx < 0.0f && sx != (float)ix) ix--;
                float fx = sx - (float)ix;
                float wx[4];
                for (int i = 0; i < 4; i++) wx[i] = catmull_rom(fx - (float)(i - 1));

                float acc = 0.0f;
                for (int j = 0; j < 4; j++) {
                    int cy = iy + j - 1;
                    if (cy < 0) cy = 0; else if (cy >= h) cy = h - 1;
                    for (int i = 0; i < 4; i++) {
                        int cx = ix + i - 1;
                        if (cx < 0) cx = 0; else if (cx >= sw) cx = sw - 1;
                        acc += (float)sg[cy * sw + cx] * (wx[i] * wy[j]);
                    }
                }
                uint8_t v = clamp_u8(acc);
                if (depth == 0) {
                    if (v >= 128)
                        out_g[(y >> 3) * dw + x] |= (uint8_t)(1U << (y & 7));
                } else {
                    uint8_t nib = (uint8_t)((v * 15 + 127) / 255);
                    if (x & 1) out_g[y * dstride + (x >> 1)] |= (uint8_t)(nib << 4);
                    else       out_g[y * dstride + (x >> 1)] |= nib;
                }
            }
        }
    }

    free(sg);
    free(buf);

    char parent[512];
    snprintf(parent, sizeof(parent), "%s", dst_fs);
    char *sl = strrchr(parent, '/');
    if (sl) { *sl = '\0'; mkdir_p(parent); }

    FILE *of = fopen(dst_fs, "wb");
    if (!of) {
        free(dst_offs); free(dst_ws); free(dst_bits);
        return false;
    }

    uint8_t hdr[36];
    memcpy(hdr, "RB12", 4);
    wr16le(hdr + 4, (uint16_t)dmaxw);
    wr16le(hdr + 6, (uint16_t)dh);
    wr16le(hdr + 8, (uint16_t)dascent);
    wr16le(hdr + 10, depth);
    wr32le(hdr + 12, firstchar);
    wr32le(hdr + 16, defchar);
    wr32le(hdr + 20, nglyphs);
    wr32le(hdr + 24, (uint32_t)dst_used);
    wr32le(hdr + 28, nglyphs);
    wr32le(hdr + 32, nglyphs);
    fwrite(hdr, 1, 36, of);
    fwrite(dst_bits, 1, dst_used, of);

    bool dst_long_off = (dst_used >= RB12_MAX_16BIT_OFF);
    size_t cur = 36 + dst_used;
    size_t aligned = dst_long_off ? ((cur + 3U) & ~3U) : ((cur + 1U) & ~1U);
    while (cur < aligned) { fputc(0, of); cur++; }

    for (uint32_t g = 0; g < nglyphs; g++) {
        uint8_t ob[4];
        if (dst_long_off) {
            wr32le(ob, dst_offs[g]);
            fwrite(ob, 1, 4, of);
        } else {
            wr16le(ob, (uint16_t)dst_offs[g]);
            fwrite(ob, 1, 2, of);
        }
    }
    fwrite(dst_ws, 1, nglyphs, of);
    fclose(of);

    free(dst_offs);
    free(dst_ws);
    free(dst_bits);
    return true;
}

static bool upscale_and_rewrite_fnt(const char *fnt_ref, char *out_rb, size_t out_sz)
{
    if (!fnt_ref || !fnt_ref[0])
        return false;
    char src_fs[512];
    if (fnt_ref[0] == '/')
        to_fs_path(fnt_ref, src_fs, sizeof(src_fs));
    else
        snprintf(src_fs, sizeof(src_fs), SD_PREFIX "/.rockbox/fonts/%s", fnt_ref);
    if (access(src_fs, R_OK) != 0)
        return false;

    const char *base = strrchr(fnt_ref, '/');
    base = base ? (base + 1) : fnt_ref;

    char dst_fs[512];
    snprintf(dst_fs, sizeof(dst_fs), SD_PREFIX "/.rockbox/fonts/.y1_upscaled/%s", base);
    /* skin_parser.c always prepends FONT_DIR "/" ("/.rockbox/fonts/") to %Fl names */
    snprintf(out_rb, out_sz, ".y1_upscaled/%s", base);

    if (access(dst_fs, R_OK) != 0) {
        if (!upscale_fnt_1_5x(src_fs, dst_fs))
            return false;
    }
    return true;
}

static bool parse_int_token(const char *s, int *out_v)
{
    if (!s || !*s) return false;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-' && (s[1] == '\0' || s[1] == ',' || s[1] == ')'))
        return false; /* lone '-' is default/inherit in Rockbox skins */
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s) return false;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0') return false;
    *out_v = (int)v;
    return true;
}

static int scale_1_5x(int v)
{
    if (v >= 0) return (v * 3 + 1) / 2;
    return -(((-v) * 3 + 1) / 2);
}

/* Resolve a skin bitmap reference relative to skin_stem_dir or backdrops */
static bool resolve_skin_bmp(const char *bmp_ref, const char *skin_stem_dir,
                             bool is_backdrop, char *out_fs, size_t out_sz)
{
    if (!bmp_ref || !bmp_ref[0] || strcmp(bmp_ref, "d") == 0)
        return false;
    if (bmp_ref[0] == '/') {
        to_fs_path(bmp_ref, out_fs, out_sz);
        return access(out_fs, R_OK) == 0;
    }
    if (is_backdrop) {
        snprintf(out_fs, out_sz, SD_PREFIX "/.rockbox/backdrops/%s", bmp_ref);
        if (access(out_fs, R_OK) == 0) return true;
    }
    snprintf(out_fs, out_sz, "%s/%s", skin_stem_dir, bmp_ref);
    if (access(out_fs, R_OK) == 0) return true;
    snprintf(out_fs, out_sz, SD_PREFIX "/.rockbox/wps/%s", bmp_ref);
    if (access(out_fs, R_OK) == 0) return true;
    return false;
}

/* Split comma-separated args inside (...) into up to max_args trimmed slices */
static int split_args(char *buf, char **argv, int max_args)
{
    int n = 0;
    char *p = buf;
    while (n < max_args) {
        argv[n++] = p;
        char *comma = strchr(p, ',');
        if (!comma) break;
        *comma = '\0';
        p = comma + 1;
    }
    return n;
}

/* Detect whether a skin text is 240p (320x240) vs native 360p (480x360) */
static bool detect_240p_skin(const char *text, const char *skin_stem_dir)
{
    int max_x = 0, max_y = 0;
    bool saw_coord = false;
    bool saw_240p_backdrop = false;
    bool saw_360p_backdrop = false;

    const char *p = text;
    while (*p) {
        if (*p == '#' && (p == text || p[-1] == '\n')) {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (*p == '%' && p[1]) {
            const char *tag = p + 1;
            int tag_len = 0;
            bool is_X = (tag[0] == 'X' && tag[1] == '(');
            bool is_V = ((tag[0] == 'V' && (tag[1] == '(' || ((tag[1] == 'l' || tag[1] == 'i') && tag[2] == '('))));
            bool is_pb = (tag[0] == 'p' && tag[1] == 'b' && tag[2] == '(');
            bool is_Cl = (tag[0] == 'C' && tag[1] == 'l' && tag[2] == '(');

            if (is_X) tag_len = 1;
            else if (is_V) tag_len = (tag[1] == '(') ? 1 : 2;
            else if (is_pb || is_Cl) tag_len = 2;

            if (tag_len > 0) {
                const char *open_p = tag + tag_len;
                const char *close_p = strchr(open_p + 1, ')');
                if (close_p && (size_t)(close_p - open_p - 1) < 256) {
                    char argbuf[256];
                    size_t alen = (size_t)(close_p - open_p - 1);
                    memcpy(argbuf, open_p + 1, alen);
                    argbuf[alen] = '\0';
                    char *argv[12];
                    int argc = split_args(argbuf, argv, 12);

                    if (is_X && argc >= 1) {
                        char bfs[512];
                        if (resolve_skin_bmp(argv[0], skin_stem_dir, true, bfs, sizeof(bfs))) {
                            int bw = 0, bh = 0;
                            if (read_bmp_dims(bfs, &bw, &bh)) {
                                if (bw > 328 || bh > 248) saw_360p_backdrop = true;
                                else if (bw >= 240 && bh >= 180) saw_240p_backdrop = true;
                            }
                        }
                    } else if (is_V || is_pb || is_Cl) {
                        int off = (is_V && tag[1] == 'l') ? 1 : 0;
                        int x = 0, y = 0, w = 0, h = 0;
                        bool hx = (argc > off + 0) && parse_int_token(argv[off + 0], &x);
                        bool hy = (argc > off + 1) && parse_int_token(argv[off + 1], &y);
                        bool hw = (argc > off + 2) && parse_int_token(argv[off + 2], &w);
                        bool hh = (argc > off + 3) && parse_int_token(argv[off + 3], &h);
                        if (hx && x > 0) { saw_coord = true; if (x > max_x) max_x = x; }
                        if (hy && y > 0) { saw_coord = true; if (y > max_y) max_y = y; }
                        if (hw && w > 0) { saw_coord = true; if ((hx && x >= 0 ? x + w : w) > max_x) max_x = (hx && x >= 0 ? x + w : w); }
                        if (hh && h > 0) { saw_coord = true; if ((hy && y >= 0 ? y + h : h) > max_y) max_y = (hy && y >= 0 ? y + h : h); }
                    }
                    p = close_p + 1;
                    continue;
                }
            }
        }
        p++;
    }

    if (saw_360p_backdrop || max_x > 328 || max_y > 248)
        return false;
    return saw_240p_backdrop || (saw_coord && max_x > 0 && max_y > 0);
}

static bool upscale_and_rewrite_bmp(const char *bmp_ref, const char *skin_stem_dir,
                                    const char *cache_img_dir_fs, const char *cache_img_dir_rb,
                                    bool is_backdrop, char *out_rb, size_t out_sz)
{
    char src_fs[512];
    if (!resolve_skin_bmp(bmp_ref, skin_stem_dir, is_backdrop, src_fs, sizeof(src_fs)))
        return false;

    const char *base = strrchr(bmp_ref, '/');
    base = base ? (base + 1) : bmp_ref;

    char dst_fs[512];
    snprintf(dst_fs, sizeof(dst_fs), "%s/%s", cache_img_dir_fs, base);
    snprintf(out_rb, out_sz, "%s/%s", cache_img_dir_rb, base);

    if (access(dst_fs, R_OK) != 0) {
        if (!upscale_bmp_1_5x(src_fs, dst_fs))
            return false;
    }
    return true;
}

bool y1_skin_auto_upscale_240p(const char *skin_path, char *out_path, size_t out_size)
{
    if (!skin_path || !skin_path[0] || !out_path || out_size < 64)
        return false;
    if (strncmp(skin_path, CACHE_ROOT_RB, strlen(CACHE_ROOT_RB)) == 0)
        return false;

    char src_fs[512];
    to_fs_path(skin_path, src_fs, sizeof(src_fs));

    struct stat st;
    if (stat(src_fs, &st) != 0 || st.st_size <= 0 || st.st_size > 262144)
        return false;

    /* Extract skin stem and extension (e.g. "iPodClassic" and "wps") */
    const char *slash = strrchr(skin_path, '/');
    const char *fname = slash ? (slash + 1) : skin_path;
    const char *dot = strrchr(fname, '.');
    if (!dot || dot == fname)
        return false;

    char stem[128], ext[16];
    size_t slen = (size_t)(dot - fname);
    if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
    memcpy(stem, fname, slen);
    stem[slen] = '\0';
    snprintf(ext, sizeof(ext), "%s", dot + 1);

    char cache_skin_rb[256], cache_skin_fs[512], stamp_fs[512];
    char cache_img_fs[512], cache_img_rb[256];
    snprintf(cache_skin_rb, sizeof(cache_skin_rb), CACHE_ROOT_RB "/%s.%s", stem, ext);
    snprintf(cache_skin_fs, sizeof(cache_skin_fs), CACHE_ROOT_FS "/%s.%s", stem, ext);
    snprintf(stamp_fs, sizeof(stamp_fs), CACHE_ROOT_FS "/%s_%s.stamp", stem, ext);
    snprintf(cache_img_fs, sizeof(cache_img_fs), CACHE_ROOT_FS "/%s", stem);
    snprintf(cache_img_rb, sizeof(cache_img_rb), CACHE_ROOT_RB "/%s", stem);

    char expected_stamp[64];
    snprintf(expected_stamp, sizeof(expected_stamp), "v4:%ld:%ld",
             (long)st.st_size, (long)st.st_mtime);

    /* Fast path: already precomputed and up to date */
    FILE *sf = fopen(stamp_fs, "r");
    if (sf) {
        char got[64] = "";
        if (fgets(got, sizeof(got), sf)) {
            char *nl = strchr(got, '\n');
            if (nl) *nl = '\0';
            if (strcmp(got, expected_stamp) == 0 && access(cache_skin_fs, R_OK) == 0) {
                fclose(sf);
                snprintf(out_path, out_size, "%s", cache_skin_rb);
                return true;
            }
        }
        fclose(sf);
    }

    /* Load source skin file */
    FILE *f = fopen(src_fs, "rb");
    if (!f) return false;
    char *src_txt = (char *)malloc((size_t)st.st_size + 1);
    if (!src_txt) { fclose(f); return false; }
    size_t rd = fread(src_txt, 1, (size_t)st.st_size, f);
    fclose(f);
    src_txt[rd] = '\0';

    char skin_stem_dir[512];
    snprintf(skin_stem_dir, sizeof(skin_stem_dir), SD_PREFIX "/.rockbox/wps/%s", stem);

    if (!detect_240p_skin(src_txt, skin_stem_dir)) {
        free(src_txt);
        return false;
    }

    splash(0, "Upscaling 240p theme...");
    mkdir_p(cache_img_fs);

    FILE *of = fopen(cache_skin_fs, "wb");
    if (!of) {
        free(src_txt);
        return false;
    }

    const char *p = src_txt;
    while (*p) {
        if (*p == '#' && (p == src_txt || p[-1] == '\n')) {
            while (*p && *p != '\n') fputc(*p++, of);
            continue;
        }
        if (*p == '%' && p[1]) {
            const char *tag = p + 1;
            int tag_len = 0;
            bool is_X  = (tag[0] == 'X' && tag[1] == '(');
            bool is_V  = (tag[0] == 'V' && (tag[1] == '(' || ((tag[1] == 'l' || tag[1] == 'i') && tag[2] == '(')));
            bool is_pb = (tag[0] == 'p' && tag[1] == 'b' && tag[2] == '(');
            bool is_pv = (tag[0] == 'p' && tag[1] == 'v' && tag[2] == '(');
            bool is_dr = (tag[0] == 'd' && tag[1] == 'r' && tag[2] == '(');
            bool is_Lb = (tag[0] == 'L' && tag[1] == 'b' && tag[2] == '(');
            bool is_Cl = (tag[0] == 'C' && tag[1] == 'l' && tag[2] == '(');
            bool is_xl = (tag[0] == 'x' && tag[1] == 'l' && tag[2] == '(');
            bool is_x  = (tag[0] == 'x' && tag[1] == '(');
            bool is_T  = (tag[0] == 'T' && tag[1] == '(');
            bool is_Fl = (tag[0] == 'F' && tag[1] == 'l' && tag[2] == '(');

            if (is_X || is_x || is_T) tag_len = 1;
            else if (is_V) tag_len = (tag[1] == '(') ? 1 : 2;
            else if (is_pb || is_pv || is_dr || is_Lb || is_Cl || is_xl || is_Fl) tag_len = 2;

            if (tag_len > 0) {
                const char *open_p = tag + tag_len;
                const char *close_p = strchr(open_p + 1, ')');
                if (close_p && (size_t)(close_p - open_p - 1) < 256) {
                    char argbuf[256];
                    size_t alen = (size_t)(close_p - open_p - 1);
                    memcpy(argbuf, open_p + 1, alen);
                    argbuf[alen] = '\0';
                    char *argv[12];
                    int argc = split_args(argbuf, argv, 12);

                    /* Write tag prefix e.g. "%Vl(" */
                    fwrite(p, 1, (size_t)(tag_len + 2), of);

                    for (int i = 0; i < argc; i++) {
                        if (i > 0) fputc(',', of);
                        bool scale_coord = false;
                        bool is_bmp_arg = false;
                        bool is_fnt_arg = false;
                        bool is_bd = false;

                        if (is_X && i == 0) { is_bmp_arg = true; is_bd = true; }
                        else if (is_Fl && i == 1) { is_fnt_arg = true; }
                        else if (is_V) {
                            int off = (tag[1] == 'l') ? 1 : 0;
                            if (i >= off && i < off + 4) scale_coord = true;
                        } else if (is_pb || is_pv) {
                            if (i < 4) scale_coord = true;
                            else if (strstr(argv[i], ".bmp") || strstr(argv[i], ".BMP")) is_bmp_arg = true;
                        } else if (is_dr || is_Cl || is_T) {
                            if (i < 4) scale_coord = true;
                        } else if (is_Lb) {
                            if (i == 1 || i == 2) scale_coord = true;
                        } else if (is_xl || is_x) {
                            if (i == 1) is_bmp_arg = true;
                            else if (i == 2 || i == 3) scale_coord = true;
                        }

                        if (is_fnt_arg) {
                            char new_rb[256];
                            if (upscale_and_rewrite_fnt(argv[i], new_rb, sizeof(new_rb)))
                                fputs(new_rb, of);
                            else
                                fputs(argv[i], of);
                        } else if (is_bmp_arg) {
                            char new_rb[256];
                            if (upscale_and_rewrite_bmp(argv[i], skin_stem_dir,
                                                        cache_img_fs, cache_img_rb,
                                                        is_bd, new_rb, sizeof(new_rb))) {
                                fputs(new_rb, of);
                            } else {
                                fputs(argv[i], of);
                            }
                        } else if (scale_coord) {
                            int val = 0;
                            if (parse_int_token(argv[i], &val))
                                fprintf(of, "%d", scale_1_5x(val));
                            else
                                fputs(argv[i], of);
                        } else {
                            fputs(argv[i], of);
                        }
                    }

                    fputc(')', of);
                    p = close_p + 1;
                    continue;
                }
            }
        }
        fputc(*p++, of);
    }

    fclose(of);
    free(src_txt);

    sf = fopen(stamp_fs, "w");
    if (sf) {
        fprintf(sf, "%s\n", expected_stamp);
        fclose(sf);
    }

    snprintf(out_path, out_size, "%s", cache_skin_rb);
    return true;
}

#endif /* INNIOASIS_Y1 */
