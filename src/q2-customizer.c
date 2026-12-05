#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "stb_image.h"

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* Single-folder Customizer (takeover=1):
 * - At boot (before S90play creates /tmp/q2-bt): applies bind mounts and exits 0 in <0.2s.
 * - From Library -> Apps -> Customizer (/tmp/q2-bt exists): opens a theme-matched /dev/fb0
 *   UI rendered with stb_truetype (UTF-8) + live background preview, then applies mounts
 *   and exits 0 back to Q2 Pod.
 * - Never writes /mnt/data/boot-target and never creates any folder outside .customizer/. */

#define BASE_DIR         "/mnt/mmc/.customizer"
#define FONTS_DIR        BASE_DIR "/fonts"
#define BGS_DIR          BASE_DIR "/backgrounds"
#define ACTIVE_FONT_FILE BASE_DIR "/active_font.txt"
#define ACTIVE_BG_FILE   BASE_DIR "/active_bg.txt"
#define THEME_FILE_SD    "/mnt/mmc/Q2Pod/theme.txt"
#define THEME_FILE_DATA  "/mnt/data/q2pod-theme"
#define BOOT_MARKER_DIR  "/tmp/q2-bt"

#define SYS_FONT_DST     "/release/assets/default/raw/fonts/default.ttf"
#define SYS_NP_BIN_DST   "/release/assets/default/raw/ui/playing_page.bin"
#define SYS_NP_BG_DST    "/release/assets/default/raw/images/xx/menu_coverflowdown.png"
#define TMP_FONT         "/tmp/q2-custom-font.ttf"
#define TMP_NP_BIN       "/tmp/q2-custom-playing_page.bin"
#define TMP_NP_BG        "/tmp/q2-custom-np_bg.png"

#define LOGICAL_W        375
#define LOGICAL_H        320
#define PANEL_W          320
#define PANEL_H          375
#define MAX_ITEMS        48

/* Shanling Q2 Linux evdev keycodes (from /module_driver/keyboard_gpio_add.sh) */
#define Q2_KEY_CENTER    116 /* KEY_POWER */
#define Q2_KEY_BACK      103 /* KEY_UP (Return) */
#define Q2_KEY_PREV      165 /* KEY_PREVIOUSSONG */
#define Q2_KEY_NEXT      163 /* KEY_NEXTSONG */
#define Q2_KEY_PLAY      108 /* KEY_DOWN */

static int dir_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int ends_with_ci(const char *s, const char *ext) {
    size_t n = strlen(s), m = strlen(ext);
    if (n <= m || s[0] == '.') return 0;
    const char *e = s + n - m;
    for (size_t i = 0; i < m; i++) {
        if (tolower((unsigned char)e[i]) != tolower((unsigned char)ext[i])) return 0;
    }
    return 1;
}

static int is_font_file(const char *s) { return ends_with_ci(s, ".ttf"); }
static int is_bg_file(const char *s) {
    return ends_with_ci(s, ".png") || ends_with_ci(s, ".jpg") || ends_with_ci(s, ".jpeg");
}
static int safe_name(const char *name) {
    if (!name || !name[0]) return 0;
    return !strchr(name, '/') && !strchr(name, '\\') && !strstr(name, "..");
}

static void read_line_file(const char *path, char *buf, size_t cap) {
    buf[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(buf, (int)cap, f)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
    }
    fclose(f);
}

static int copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return 0;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    char buf[8192];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    }
    fclose(in);
    fclose(out);
    return ok;
}

/* Live-patch /release/assets/default/raw/ui/playing_page.bin:
 * Only injects bg_image properties on the root window; all child widgets & tr_text
 * translations remain 100% byte-identical across Q2 Pod firmware versions. */
static int is_injected_bg_prop(const char *k) {
    return strcmp(k, "style:normal:bg_image") == 0 ||
           strcmp(k, "style:normal:bg_image_draw_type") == 0 ||
           strcmp(k, "style:disable:bg_image") == 0 ||
           strcmp(k, "style:disable:bg_image_draw_type") == 0 ||
           strcmp(k, "style:focused:bg_image") == 0 ||
           strcmp(k, "style:focused:bg_image_draw_type") == 0;
}

static int patch_live_playing_page(const char *src_path, const char *dst_path) {
    FILE *in = fopen(src_path, "rb");
    if (!in) return 0;
    fseek(in, 0, SEEK_END);
    long sz = ftell(in);
    if (sz < 54 || sz > 262144) { fclose(in); return 0; }
    fseek(in, 0, SEEK_SET);
    unsigned char *buf = (unsigned char *)malloc((size_t)sz);
    if (!buf) { fclose(in); return 0; }
    if (fread(buf, 1, (size_t)sz, in) != (size_t)sz) {
        free(buf); fclose(in); return 0;
    }
    fclose(in);
    if (buf[0] != 0x12 || buf[1] != 0x12 || buf[2] != 0x22 || buf[3] != 0x11) {
        free(buf); return 0;
    }

    FILE *out = fopen(dst_path, "wb");
    if (!out) { free(buf); return 0; }
    fwrite(buf, 1, 52, out);

    size_t i = 52, len = (size_t)sz;
    int ok = 1;
    while (i < len && buf[i] != 0) {
        const char *k = (const char *)(buf + i);
        size_t klen = strnlen(k, len - i);
        if (i + klen >= len) { ok = 0; break; }
        i += klen + 1;
        const char *v = (const char *)(buf + i);
        size_t vlen = strnlen(v, len - i);
        if (i + vlen >= len) { ok = 0; break; }
        i += vlen + 1;
        if (!is_injected_bg_prop(k)) {
            fwrite(k, 1, klen + 1, out);
            fwrite(v, 1, vlen + 1, out);
        }
    }
    if (!ok || i >= len || buf[i] != 0) {
        fclose(out); unlink(dst_path); free(buf); return 0;
    }

    static const char *const add_kv[][2] = {
        { "style:normal:bg_image", "menu_coverflowdown" },
        { "style:normal:bg_image_draw_type", "scale" },
        { "style:disable:bg_image", "menu_coverflowdown" },
        { "style:disable:bg_image_draw_type", "scale" },
        { "style:focused:bg_image", "menu_coverflowdown" },
        { "style:focused:bg_image_draw_type", "scale" },
    };
    for (size_t p = 0; p < sizeof(add_kv) / sizeof(add_kv[0]); p++) {
        fwrite(add_kv[p][0], 1, strlen(add_kv[p][0]) + 1, out);
        fwrite(add_kv[p][1], 1, strlen(add_kv[p][1]) + 1, out);
    }
    fwrite(buf + i, 1, len - i, out);
    fclose(out);
    free(buf);
    return 1;
}

static void apply_mounts(void) {
    char af[256], ab[256];
    read_line_file(ACTIVE_FONT_FILE, af, sizeof(af));
    read_line_file(ACTIVE_BG_FILE, ab, sizeof(ab));

    umount(SYS_FONT_DST);
    umount(SYS_NP_BIN_DST);
    umount(SYS_NP_BG_DST);
    unlink(TMP_FONT);
    unlink(TMP_NP_BIN);
    unlink(TMP_NP_BG);

    if (af[0] && safe_name(af) && is_font_file(af)) {
        char src[512];
        snprintf(src, sizeof(src), "%s/%s", FONTS_DIR, af);
        if (file_exists(src) && copy_file(src, TMP_FONT)) {
            mount(TMP_FONT, SYS_FONT_DST, NULL, MS_BIND, NULL);
        }
    }
    if (ab[0] && safe_name(ab) && is_bg_file(ab)) {
        char src[512];
        snprintf(src, sizeof(src), "%s/%s", BGS_DIR, ab);
        if (file_exists(src) && file_exists(SYS_NP_BIN_DST) && file_exists(SYS_NP_BG_DST)) {
            if (copy_file(src, TMP_NP_BG) &&
                patch_live_playing_page(SYS_NP_BIN_DST, TMP_NP_BIN)) {
                mount(TMP_NP_BG, SYS_NP_BG_DST, NULL, MS_BIND, NULL);
                mount(TMP_NP_BIN, SYS_NP_BIN_DST, NULL, MS_BIND, NULL);
            }
        }
    }
}

/* --- Theme color palette (reads Q2Pod/theme.txt automatically) --- */
typedef struct {
    uint32_t bg, card, card_sel, divider, text, muted, accent, sel_text;
    int is_light;
} palette_t;

static uint32_t rgb_mix(uint32_t a, uint32_t b, int num, int den) {
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    int r = (ar * (den - num) + br * num) / den;
    int g = (ag * (den - num) + bg * num) / den;
    int bl = (ab * (den - num) + bb * num) / den;
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

static int parse_hex6(const char *s, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 6; i++) {
        char c = s[i];
        int d = (c >= '0' && c <= '9') ? c - '0'
              : (c >= 'a' && c <= 'f') ? c - 'a' + 10
              : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = (v << 4) | (uint32_t)d;
    }
    *out = 0xFF000000u | v;
    return 1;
}

static void load_palette(palette_t *pal) {
    uint32_t bg = 0xFF0E0E10u, accent = 0xFFD9D9DFu;
    int has_accent = 0;

    FILE *f = fopen(THEME_FILE_SD, "r");
    if (!f) f = fopen(THEME_FILE_DATA, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "color bg #", 10) == 0) {
                parse_hex6(line + 10, &bg);
            } else if (strncmp(line, "accent #", 8) == 0) {
                if (parse_hex6(line + 8, &accent)) has_accent = 1;
            }
        }
        fclose(f);
    }

    int lum = (int)(((bg >> 16 & 255) * 299 + (bg >> 8 & 255) * 587 + (bg & 255) * 114) / 1000);
    pal->is_light = (lum >= 128);
    pal->bg = bg;
    pal->accent = accent;
    if (pal->is_light) {
        pal->text = 0xFF161618u;
        pal->muted = rgb_mix(bg, 0xFF161618u, 52, 100);
        pal->card = rgb_mix(bg, 0xFF000000u, 6, 100);
        pal->card_sel = has_accent ? rgb_mix(bg, accent, 22, 100) : rgb_mix(bg, 0xFF000000u, 14, 100);
        pal->divider = rgb_mix(bg, 0xFF000000u, 12, 100);
        pal->sel_text = 0xFF111114u;
    } else {
        pal->text = 0xFFF5F5F7u;
        pal->muted = rgb_mix(bg, 0xFFFFFFFFu, 52, 100);
        pal->card = rgb_mix(bg, 0xFFFFFFFFu, 6, 100);
        pal->card_sel = has_accent ? rgb_mix(bg, accent, 24, 100) : rgb_mix(bg, 0xFFFFFFFFu, 16, 100);
        pal->divider = rgb_mix(bg, 0xFFFFFFFFu, 11, 100);
        pal->sel_text = 0xFFFFFFFFu;
    }
}

/* --- Framebuffer (/dev/fb0) + stb_truetype UTF-8 renderer --- */
typedef struct {
    int fd;
    uint8_t *mem;
    size_t bytes;
    struct fb_fix_screeninfo fix;
    struct fb_var_screeninfo var;
    unsigned orig_yoff, back_yoff;
    uint32_t buf[LOGICAL_W * LOGICAL_H];
} fb_t;

typedef struct {
    unsigned char *data;
    stbtt_fontinfo info;
    int ok;
    int ascent, descent, line_gap;
} ttf_t;

static void ttf_load(ttf_t *t, const char *path) {
    memset(t, 0, sizeof(*t));
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > (16L << 20)) { fclose(f); return; }
    fseek(f, 0, SEEK_SET);
    t->data = (unsigned char *)malloc((size_t)sz);
    if (!t->data) { fclose(f); return; }
    if (fread(t->data, 1, (size_t)sz, f) != (size_t)sz) {
        free(t->data); t->data = NULL; fclose(f); return;
    }
    fclose(f);
    if (!stbtt_InitFont(&t->info, t->data, 0)) {
        free(t->data); t->data = NULL; return;
    }
    stbtt_GetFontVMetrics(&t->info, &t->ascent, &t->descent, &t->line_gap);
    t->ok = 1;
}

static void ttf_free(ttf_t *t) {
    if (t->data) { free(t->data); t->data = NULL; }
    t->ok = 0;
}

static int fb_open(fb_t *fb) {
    memset(fb, 0, sizeof(*fb));
    fb->fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb->fd < 0) return 0;
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &fb->var) != 0 ||
        ioctl(fb->fd, FBIOGET_FSCREENINFO, &fb->fix) != 0 ||
        fb->var.xres != PANEL_W || fb->var.yres != PANEL_H ||
        fb->var.bits_per_pixel != 32) {
        close(fb->fd); fb->fd = -1; return 0;
    }
    fb->bytes = fb->fix.smem_len;
    fb->mem = (uint8_t *)mmap(NULL, fb->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->mem == MAP_FAILED) {
        fb->mem = NULL; close(fb->fd); fb->fd = -1; return 0;
    }
    fb->orig_yoff = fb->var.yoffset;
    fb->back_yoff = (fb->var.yres_virtual >= 2 * PANEL_H) ? (fb->var.yoffset == 0 ? PANEL_H : 0) : 0;
    return 1;
}

static void fb_present(fb_t *fb) {
    if (fb->fd < 0 || !fb->mem) return;
    size_t off = (size_t)fb->back_yoff * fb->fix.line_length;
    uint8_t *dst = fb->mem + off;
    size_t stride = fb->fix.line_length;
    for (unsigned ly = 0; ly < LOGICAL_H; ly++) {
        unsigned px = PANEL_W - 1 - ly;
        const uint32_t *src_row = fb->buf + ly * LOGICAL_W;
        for (unsigned lx = 0; lx < LOGICAL_W; lx++) {
            uint32_t c = src_row[lx];
            memcpy(dst + lx * stride + px * 4, &c, 4);
        }
    }
    if (fb->var.yres_virtual >= 2 * PANEL_H) {
        fb->var.yoffset = fb->back_yoff;
        ioctl(fb->fd, FBIOPAN_DISPLAY, &fb->var);
        fb->back_yoff = fb->back_yoff ? 0 : PANEL_H;
    }
}

static void fb_close(fb_t *fb) {
    if (fb->fd >= 0) {
        if (fb->var.yoffset != fb->orig_yoff) {
            fb->var.yoffset = fb->orig_yoff;
            ioctl(fb->fd, FBIOPAN_DISPLAY, &fb->var);
        }
        if (fb->mem) munmap(fb->mem, fb->bytes);
        close(fb->fd);
    }
    fb->fd = -1;
    fb->mem = NULL;
}

static inline void blend_px(fb_t *fb, int x, int y, uint32_t col, unsigned a) {
    if (x < 0 || x >= LOGICAL_W || y < 0 || y >= LOGICAL_H || a == 0) return;
    uint32_t *dst = &fb->buf[y * LOGICAL_W + x];
    if (a >= 255) { *dst = col; return; }
    uint32_t bg = *dst;
    unsigned inv = 255 - a;
    unsigned r = (((col >> 16) & 255) * a + ((bg >> 16) & 255) * inv) / 255;
    unsigned g = (((col >> 8) & 255) * a + ((bg >> 8) & 255) * inv) / 255;
    unsigned b = ((col & 255) * a + (bg & 255) * inv) / 255;
    *dst = 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void fill_rect(fb_t *fb, int x, int y, int w, int h, uint32_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LOGICAL_W) w = LOGICAL_W - x;
    if (y + h > LOGICAL_H) h = LOGICAL_H - y;
    for (int j = y; j < y + h; j++) {
        uint32_t *row = fb->buf + j * LOGICAL_W + x;
        for (int i = 0; i < w; i++) row[i] = col;
    }
}

static void fill_rrect(fb_t *fb, int x, int y, int w, int h, int rad, uint32_t col) {
    if (rad <= 0) { fill_rect(fb, x, y, w, h, col); return; }
    if (rad * 2 > w) rad = w / 2;
    if (rad * 2 > h) rad = h / 2;
    for (int j = 0; j < h; j++) {
        int dy = (j < rad) ? (rad - 1 - j) : (j >= h - rad) ? (j - (h - rad)) : 0;
        int inset = 0;
        if (dy > 0) {
            int dx = (int)sqrtf((float)(rad * rad - dy * dy));
            inset = rad - dx;
        }
        fill_rect(fb, x + inset, y + j, w - 2 * inset, 1, col);
    }
}

static void fill_circle(fb_t *fb, int cx, int cy, int r, uint32_t col) {
    for (int j = -r; j <= r; j++) {
        for (int i = -r; i <= r; i++) {
            if (i * i + j * j <= r * r) blend_px(fb, cx + i, cy + j, col, 255);
        }
    }
}

static int utf8_next(const char **ps) {
    const unsigned char *s = (const unsigned char *)*ps;
    if (!*s) return 0;
    unsigned c = *s++;
    if (c < 0x80) { *ps = (const char *)s; return (int)c; }
    if ((c & 0xE0) == 0xC0 && s[0]) {
        int cp = ((c & 0x1F) << 6) | (s[0] & 0x3F);
        *ps = (const char *)(s + 1);
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && s[0] && s[1]) {
        int cp = ((c & 0x0F) << 12) | ((s[0] & 0x3F) << 6) | (s[1] & 0x3F);
        *ps = (const char *)(s + 2);
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && s[0] && s[1] && s[2]) {
        int cp = ((c & 0x07) << 18) | ((s[0] & 0x3F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        *ps = (const char *)(s + 3);
        return cp;
    }
    *ps = (const char *)s;
    return '?';
}

static int draw_ttf_text(fb_t *fb, const ttf_t *t, int x, int y_top, float px,
                         const char *s, uint32_t col, int max_x) {
    if (!t->ok || !s || !*s) return x;
    float scale = stbtt_ScaleForPixelHeight(&t->info, px);
    int baseline = y_top + (int)(t->ascent * scale + 0.5f);
    float cur_x = (float)x;
    const char *p = s;
    while (*p) {
        int cp = utf8_next(&p);
        if (!cp) break;
        int adv = 0, lsb = 0;
        stbtt_GetCodepointHMetrics(&t->info, cp, &adv, &lsb);
        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(&t->info, cp, scale, scale, &x0, &y0, &x1, &y1);
        int gw = x1 - x0, gh = y1 - y0;
        if ((int)cur_x + x1 > max_x) break;
        if (gw > 0 && gh > 0) {
            unsigned char *bmp = stbtt_GetCodepointBitmap(&t->info, scale, scale, cp, &gw, &gh, &x0, &y0);
            if (bmp) {
                int gx = (int)cur_x + x0;
                int gy = baseline + y0;
                for (int r = 0; r < gh; r++) {
                    for (int c = 0; c < gw; c++) {
                        unsigned a = bmp[r * gw + c];
                        if (a) blend_px(fb, gx + c, gy + r, col, a);
                    }
                }
                stbtt_FreeBitmap(bmp, NULL);
            }
        }
        cur_x += adv * scale;
    }
    return (int)(cur_x + 0.5f);
}

typedef struct {
    char name[256];
    int w, h;
    unsigned char *rgb;
} preview_t;

static void preview_free(preview_t *pv) {
    if (pv->rgb) { stbi_image_free(pv->rgb); pv->rgb = NULL; }
    pv->name[0] = 0;
    pv->w = pv->h = 0;
}

static void preview_load(preview_t *pv, const char *bg_name) {
    if (!bg_name || !bg_name[0] || strcmp(bg_name, "__stock__") == 0) {
        preview_free(pv);
        return;
    }
    if (strcmp(pv->name, bg_name) == 0 && pv->rgb) return;
    preview_free(pv);
    char src[512];
    snprintf(src, sizeof(src), "%s/%s", BGS_DIR, bg_name);
    int w = 0, h = 0, comp = 0;
    unsigned char *img = stbi_load(src, &w, &h, &comp, 3);
    if (img && w > 0 && h > 0) {
        snprintf(pv->name, sizeof(pv->name), "%s", bg_name);
        pv->w = w; pv->h = h; pv->rgb = img;
    } else if (img) {
        stbi_image_free(img);
    }
}

static void draw_preview(fb_t *fb, const ttf_t *t, const palette_t *pal,
                         const preview_t *pv, int dx, int dy, int dw, int dh) {
    fill_rrect(fb, dx - 2, dy - 2, dw + 4, dh + 4, 9, pal->divider);
    if (!pv->rgb || pv->w <= 0 || pv->h <= 0) {
        fill_rrect(fb, dx, dy, dw, dh, 7, pal->bg);
        draw_ttf_text(fb, t, dx + 22, dy + dh / 2 - 8, 15.0f, "Solid Color", pal->muted, dx + dw - 6);
        return;
    }
    int rad = 7;
    for (int j = 0; j < dh; j++) {
        int dyc = (j < rad) ? (rad - 1 - j) : (j >= dh - rad) ? (j - (dh - rad)) : 0;
        int inset = (dyc > 0) ? (rad - (int)sqrtf((float)(rad * rad - dyc * dyc))) : 0;
        int sy = (j * pv->h) / dh;
        if (sy >= pv->h) sy = pv->h - 1;
        const unsigned char *srow = pv->rgb + (size_t)sy * (size_t)pv->w * 3;
        uint32_t *out = fb->buf + (dy + j) * LOGICAL_W + dx;
        for (int i = inset; i < dw - inset; i++) {
            int sx = (i * pv->w) / dw;
            if (sx >= pv->w) sx = pv->w - 1;
            const unsigned char *p = srow + (size_t)sx * 3;
            out[i] = 0xFF000000u | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
        }
    }
}

static int list_dir_files(const char *dir_path, int (*match_fn)(const char *), char items[][128], int max_n) {
    int n = 0;
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < max_n) {
        if (match_fn(e->d_name)) {
            snprintf(items[n], 128, "%s", e->d_name);
            n++;
        }
    }
    closedir(d);
    for (int i = 0; i < n - 1; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcasecmp(items[i], items[j]) > 0) {
                char tmp[128];
                memcpy(tmp, items[i], 128);
                memcpy(items[i], items[j], 128);
                memcpy(items[j], tmp, 128);
            }
        }
    }
    return n;
}

static int open_input_fds(struct pollfd *pfds, int max_fds) {
    int nfds = 0;
    for (int i = 0; i < 8 && nfds < max_fds; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            pfds[nfds].fd = fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
    }
    return nfds;
}

static void run_ui(void) {
    fb_t fb;
    if (!fb_open(&fb)) return;

    palette_t pal;
    load_palette(&pal);

    ttf_t ttf;
    ttf_load(&ttf, SYS_FONT_DST);

    struct pollfd pfds[8];
    int nfds = open_input_fds(pfds, 8);

    char fonts[MAX_ITEMS][128], bgs[MAX_ITEMS][128];
    int nfonts = list_dir_files(FONTS_DIR, is_font_file, fonts, MAX_ITEMS);
    int nbgs = list_dir_files(BGS_DIR, is_bg_file, bgs, MAX_ITEMS);

    char active_font[256], active_bg[256];
    read_line_file(ACTIVE_FONT_FILE, active_font, sizeof(active_font));
    read_line_file(ACTIVE_BG_FILE, active_bg, sizeof(active_bg));

    int screen = 0, sel = 0, scroll = 0;
    int wheel_last = -1, wheel_acc = 0;
    preview_t pv = {0};

    for (;;) {
        int total = (screen == 0) ? 3 : (screen == 1) ? (nfonts + 1) : (nbgs + 1);
        if (sel < 0) sel = 0;
        if (sel >= total) sel = total - 1;
        int visible = (screen == 0) ? 3 : 5;
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + visible) scroll = sel - visible + 1;

        /* Clean Minimal/Modern flat background matching user's theme.txt */
        fill_rect(&fb, 0, 0, LOGICAL_W, LOGICAL_H, pal.bg);

        /* Header (inset to clear Q2's rounded glass corners) */
        const char *title = (screen == 0) ? "CUSTOMIZER"
                          : (screen == 1) ? "FONTS"
                                          : "NOW PLAYING BG";
        draw_ttf_text(&fb, &ttf, 56, 14, 19.0f, title, pal.text, LOGICAL_W - 56);
        fill_rect(&fb, 48, 44, LOGICAL_W - 96, 1, pal.divider);

        if (screen == 0) {
            /* Main screen: 3 generous rounded cards with title + active subtitle */
            int y0 = 56, row_h = 62;
            const char *titles[3] = { "Fonts", "Now Playing Background", "Save & Return" };
            char subs[3][256];
            snprintf(subs[0], sizeof(subs[0]), "%s", active_font[0] ? active_font : "Stock");
            snprintf(subs[1], sizeof(subs[1]), "%s", active_bg[0] ? active_bg : "Stock (Solid Color)");
            snprintf(subs[2], sizeof(subs[2]), "Apply changes and return to Q2 Pod");

            for (int i = 0; i < 3; i++) {
                int ry = y0 + i * row_h;
                int is_sel = (i == sel);
                fill_rrect(&fb, 20, ry, LOGICAL_W - 40, row_h - 8, 10, is_sel ? pal.card_sel : pal.card);
                if (is_sel) fill_circle(&fb, 34, ry + (row_h - 8) / 2, 3, pal.accent);
                if (i == 1) {
                    int nx = draw_ttf_text(&fb, &ttf, 46, ry + 9, 16.0f, "Now Playing Background ",
                                           is_sel ? pal.sel_text : pal.text, LOGICAL_W - 48);
                    draw_ttf_text(&fb, &ttf, nx, ry + 12, 11.5f, "(Minimal/Modern only)",
                                  pal.accent, LOGICAL_W - 44);
                } else {
                    draw_ttf_text(&fb, &ttf, 46, ry + 8, 18.0f, titles[i],
                                  is_sel ? pal.sel_text : pal.text, LOGICAL_W - 48);
                }
                draw_ttf_text(&fb, &ttf, 46, ry + 30, 14.0f, subs[i],
                              pal.muted, LOGICAL_W - 48);
                if (i < 2) draw_ttf_text(&fb, &ttf, LOGICAL_W - 40, ry + 16, 18.0f, ">", pal.muted, LOGICAL_W - 22);
            }
        } else {
            /* Submenus: compact rounded rows; Backgrounds shows live preview card on right */
            int list_w = (screen == 2) ? 196 : (LOGICAL_W - 40);
            int y0 = 54, row_h = 40;
            for (int i = 0; i < visible && scroll + i < total; i++) {
                int idx = scroll + i;
                int ry = y0 + i * row_h;
                int is_sel = (idx == sel);
                fill_rrect(&fb, 20, ry, list_w, row_h - 6, 8, is_sel ? pal.card_sel : pal.card);

                const char *label = "";
                int is_act = 0;
                if (screen == 1) {
                    if (idx < nfonts) {
                        label = fonts[idx];
                        is_act = (active_font[0] && strcmp(active_font, fonts[idx]) == 0);
                    } else {
                        label = "Stock Font";
                        is_act = !active_font[0];
                    }
                } else {
                    if (idx < nbgs) {
                        label = bgs[idx];
                        is_act = (active_bg[0] && strcmp(active_bg, bgs[idx]) == 0);
                    } else {
                        label = "Stock (Solid Color)";
                        is_act = !active_bg[0];
                    }
                }

                if (is_act) fill_circle(&fb, 33, ry + (row_h - 6) / 2, 4, pal.accent);
                draw_ttf_text(&fb, &ttf, 44, ry + 8, 15.0f, label,
                              is_sel ? pal.sel_text : pal.text, 20 + list_w - 8);
            }

            if (screen == 2) {
                const char *cur_bg = (sel < nbgs) ? bgs[sel] : "__stock__";
                preview_load(&pv, cur_bg);
                draw_preview(&fb, &ttf, &pal, &pv, 228, 72, 128, 98);
                draw_ttf_text(&fb, &ttf, 228, 178, 13.0f,
                              (sel < nbgs) ? "Live Preview" : "Theme Solid BG",
                              pal.muted, LOGICAL_W - 14);
                draw_ttf_text(&fb, &ttf, 228, 196, 12.0f,
                              "Minimal & Modern only",
                              pal.accent, LOGICAL_W - 14);
            }
        }

        /* Subtle footer hint (inset to clear Q2's rounded bottom corners) */
        fill_rect(&fb, 48, LOGICAL_H - 46, LOGICAL_W - 96, 1, pal.divider);
        if (screen == 0) {
            draw_ttf_text(&fb, &ttf, 56, LOGICAL_H - 40, 12.0f,
                          "Auto-boot: Power > Boot to > Customizer", pal.muted, LOGICAL_W - 56);
            draw_ttf_text(&fb, &ttf, 56, LOGICAL_H - 24, 12.0f,
                          "Wheel: Move  Centre: Open  Back: Apply", pal.muted, LOGICAL_W - 56);
        } else {
            draw_ttf_text(&fb, &ttf, 56, LOGICAL_H - 32, 13.0f,
                          "Wheel: Move  Centre: Pick  Back: Menu", pal.muted, LOGICAL_W - 56);
        }

        fb_present(&fb);

        int pr = poll(pfds, (nfds_t)nfds, 1000);
        if (pr <= 0) continue;

        int action = 0; /* 1=up, 2=down, 3=select, 4=back */
        for (int f = 0; f < nfds; f++) {
            if (!(pfds[f].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(pfds[f].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == Q2_KEY_PREV) action = 1;
                    else if (ev.code == Q2_KEY_NEXT || ev.code == Q2_KEY_PLAY) action = 2;
                    else if (ev.code == Q2_KEY_CENTER) action = 3;
                    else if (ev.code == Q2_KEY_BACK) action = 4;
                } else if (ev.type == EV_ABS && (ev.code == ABS_Y || ev.code == ABS_X)) {
                    if (ev.value >= 1 && ev.value <= 200) {
                        if (wheel_last >= 0) {
                            int d = ev.value - wheel_last;
                            if (d > 100) d -= 200;
                            if (d < -100) d += 200;
                            wheel_acc += d;
                            if (wheel_acc >= 28) { action = 2; wheel_acc = 0; }
                            else if (wheel_acc <= -28) { action = 1; wheel_acc = 0; }
                        }
                        wheel_last = ev.value;
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) {
                    wheel_last = -1;
                    wheel_acc = 0;
                }
            }
        }

        if (action == 1) {
            sel = (sel > 0) ? (sel - 1) : (total - 1);
        } else if (action == 2) {
            sel = (sel + 1 < total) ? (sel + 1) : 0;
        } else if (action == 4) {
            if (screen == 0) break;
            screen = 0; sel = 0; scroll = 0;
        } else if (action == 3) {
            if (screen == 0) {
                if (sel == 0) { screen = 1; sel = 0; scroll = 0; }
                else if (sel == 1) { screen = 2; sel = 0; scroll = 0; }
                else break;
            } else if (screen == 1) {
                if (sel < nfonts) {
                    FILE *f = fopen(ACTIVE_FONT_FILE, "w");
                    if (f) { fprintf(f, "%s\n", fonts[sel]); fclose(f); }
                    snprintf(active_font, sizeof(active_font), "%s", fonts[sel]);
                } else {
                    unlink(ACTIVE_FONT_FILE);
                    active_font[0] = 0;
                }
                sync();
            } else if (screen == 2) {
                if (sel < nbgs) {
                    FILE *f = fopen(ACTIVE_BG_FILE, "w");
                    if (f) { fprintf(f, "%s\n", bgs[sel]); fclose(f); }
                    snprintf(active_bg, sizeof(active_bg), "%s", bgs[sel]);
                } else {
                    unlink(ACTIVE_BG_FILE);
                    active_bg[0] = 0;
                }
                sync();
            }
        }
    }

    preview_free(&pv);
    ttf_free(&ttf);
    for (int f = 0; f < nfds; f++) close(pfds[f].fd);
    fb_close(&fb);
}

int main(void) {
    /* If /tmp/q2-bt exists, demo has already started once -> user opened Customizer from Apps.
     * If /tmp/q2-bt does NOT exist -> S90play is running us at boot (Boot to: Customizer). */
    if (dir_exists(BOOT_MARKER_DIR)) {
        run_ui();
    }
    apply_mounts();
    return 0;
}
