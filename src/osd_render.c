#define _POSIX_C_SOURCE 200809L

#include "osd_render.h"

#include <SDL.h>
#include <SDL_ttf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define OSD_TOAST_PATH "/tmp/trimui_osd/osd_toast_msg"
#define OSD_PNG_TMP    "/tmp/pt_osd_tmp.png"
#define OSD_PNG_0      "/tmp/pt_osd_0.png"
#define OSD_PNG_1      "/tmp/pt_osd_1.png"
#define OSD_MENU_PNG_0 "/tmp/pt_osd_menu_0.png"
#define OSD_MENU_PNG_1 "/tmp/pt_osd_menu_1.png"
#define OSD_NOTE_PNG_0 "/tmp/pt_osd_note_0.png"
#define OSD_NOTE_PNG_1 "/tmp/pt_osd_note_1.png"

#define SCREEN_W 1024
#define SCREEN_H 768

typedef struct {
    uint8_t r, g, b, a;
} Rgba;

typedef struct {
    int      w;
    int      h;
    uint8_t *px; /* RGBA8888, w * h * 4 */
} Canvas;

static TTF_Font *g_f_xs = NULL; /* 14px */
static TTF_Font *g_f_sm = NULL; /* 16px */
static TTF_Font *g_f_md = NULL; /* 18px */
static int       g_ttf_owned = 0;
static int       g_png_flip = 0;
static int       g_menu_flip = 0;
static int       g_note_flip = 0;

/* ---------------- Minimal Zero-Dep RGBA PNG Encoder (RFC 1950 Stored Blocks) ---------------- */

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    static uint32_t tbl[256];
    static int inited = 0;
    if (!inited) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            tbl[i] = c;
        }
        inited = 1;
    }
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        c = tbl[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >>  8) & 0xFFu);
    p[3] = (uint8_t)( v        & 0xFFu);
}

static int write_chunk(FILE *fp, const char type[4], const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    put_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    if (fwrite(hdr, 1, 8, fp) != 8) return -1;
    if (len > 0 && fwrite(data, 1, len, fp) != len) return -1;
    uint32_t crc = crc32_update(0, (const uint8_t *)type, 4);
    if (len > 0) crc = crc32_update(crc, data, len);
    uint8_t cbuf[4];
    put_be32(cbuf, crc);
    if (fwrite(cbuf, 1, 4, fp) != 4) return -1;
    return 0;
}

static int save_canvas_png(const Canvas *c, const char *path) {
    if (!c || !c->px || c->w <= 0 || c->h <= 0) return -1;
    size_t row_bytes = 1u + (size_t)c->w * 4u;
    size_t raw_len   = (size_t)c->h * row_bytes;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return -1;

    for (int y = 0; y < c->h; y++) {
        uint8_t *dst = raw + (size_t)y * row_bytes;
        dst[0] = 0; /* filter type 0 (None) */
        memcpy(dst + 1, c->px + (size_t)y * (size_t)c->w * 4u, (size_t)c->w * 4u);
    }

    size_t num_blks = (raw_len + 65534u) / 65535u;
    if (num_blks == 0) num_blks = 1;
    size_t zcap = 2u + num_blks * 5u + raw_len + 4u;
    uint8_t *zbuf = (uint8_t *)malloc(zcap);
    if (!zbuf) {
        free(raw);
        return -1;
    }

    size_t zpos = 0;
    zbuf[zpos++] = 0x78; /* CMF: DEFLATE 32K window */
    zbuf[zpos++] = 0x01; /* FLG: check bits */

    uint32_t s1 = 1, s2 = 0;
    size_t off = 0;
    while (off < raw_len) {
        size_t rem = raw_len - off;
        uint16_t blen = (rem > 65535u) ? 65535u : (uint16_t)rem;
        uint8_t bfinal = (off + blen >= raw_len) ? 0x01u : 0x00u;
        uint16_t nlen = (uint16_t)(~blen);

        zbuf[zpos++] = bfinal;
        zbuf[zpos++] = (uint8_t)(blen & 0xFFu);
        zbuf[zpos++] = (uint8_t)((blen >> 8) & 0xFFu);
        zbuf[zpos++] = (uint8_t)(nlen & 0xFFu);
        zbuf[zpos++] = (uint8_t)((nlen >> 8) & 0xFFu);
        memcpy(zbuf + zpos, raw + off, blen);
        zpos += blen;

        for (size_t i = 0; i < blen; i++) {
            s1 += raw[off + i];
            if (s1 >= 65521u) s1 -= 65521u;
            s2 += s1;
            if (s2 >= 65521u) s2 -= 65521u;
        }
        off += blen;
    }
    put_be32(zbuf + zpos, (s2 << 16) | s1);
    zpos += 4;
    free(raw);

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(zbuf);
        return -1;
    }

    static const uint8_t SIG[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    int rc = 0;
    if (fwrite(SIG, 1, 8, fp) != 8) rc = -1;

    uint8_t ihdr[13];
    put_be32(ihdr + 0, (uint32_t)c->w);
    put_be32(ihdr + 4, (uint32_t)c->h);
    ihdr[8]  = 8; /* bit depth */
    ihdr[9]  = 6; /* RGBA */
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    if (rc == 0) rc = write_chunk(fp, "IHDR", ihdr, 13);
    if (rc == 0) rc = write_chunk(fp, "IDAT", zbuf, (uint32_t)zpos);
    if (rc == 0) rc = write_chunk(fp, "IEND", NULL, 0);

    fclose(fp);
    free(zbuf);
    return rc;
}

/* ---------------- Pure-CPU RGBA Drawing Primitives ---------------- */

static int canvas_init(Canvas *c, int w, int h) {
    c->w = w;
    c->h = h;
    c->px = (uint8_t *)calloc((size_t)w * (size_t)h * 4u, 1);
    return c->px ? 0 : -1;
}

static void canvas_free(Canvas *c) {
    free(c->px);
    c->px = NULL;
}

static inline void blend_px(Canvas *c, int x, int y, Rgba s) {
    if (x < 0 || y < 0 || x >= c->w || y >= c->h || s.a == 0) return;
    uint8_t *d = c->px + ((size_t)y * (size_t)c->w + (size_t)x) * 4u;
    if (s.a == 255 || d[3] == 0) {
        d[0] = s.r; d[1] = s.g; d[2] = s.b; d[3] = s.a;
        return;
    }
    uint32_t sa = s.a;
    uint32_t da = d[3];
    uint32_t inv_sa = 255u - sa;
    uint32_t out_a = sa + (da * inv_sa + 127u) / 255u;
    if (out_a == 0) return;
    d[0] = (uint8_t)((s.r * sa + d[0] * da * inv_sa / 255u) / out_a);
    d[1] = (uint8_t)((s.g * sa + d[1] * da * inv_sa / 255u) / out_a);
    d[2] = (uint8_t)((s.b * sa + d[2] * da * inv_sa / 255u) / out_a);
    d[3] = (uint8_t)out_a;
}

static void c_fill_rect(Canvas *c, int x, int y, int w, int h, Rgba col) {
    if (col.a == 0) return;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + w > c->w) ? c->w : (x + w);
    int y1 = (y + h > c->h) ? c->h : (y + h);
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            blend_px(c, px, py, col);
        }
    }
}

static void c_draw_rect(Canvas *c, int x, int y, int w, int h, Rgba col) {
    if (col.a == 0 || w <= 0 || h <= 0) return;
    c_fill_rect(c, x, y, w, 1, col);
    c_fill_rect(c, x, y + h - 1, w, 1, col);
    c_fill_rect(c, x, y + 1, 1, h - 2, col);
    c_fill_rect(c, x + w - 1, y + 1, 1, h - 2, col);
}

static void c_draw_panel(Canvas *c, uint8_t bg_alpha) {
    if (bg_alpha == 0) return;
    Rgba bg = { 10, 14, 20, bg_alpha };
    Rgba bd = { 88, 166, 255, (uint8_t)(bg_alpha + 40 > 220 ? 220 : bg_alpha + 40) };
    c_fill_rect(c, 0, 0, c->w, c->h, bg);
    c_draw_rect(c, 0, 0, c->w, c->h, bd);
    /* Clear 4 single corner pixels for crisp subtle rounded look */
    int pts[4][2] = { {0,0}, {c->w-1,0}, {0,c->h-1}, {c->w-1,c->h-1} };
    for (int i = 0; i < 4; i++) {
        uint8_t *d = c->px + ((size_t)pts[i][1] * (size_t)c->w + (size_t)pts[i][0]) * 4u;
        d[0] = d[1] = d[2] = d[3] = 0;
    }
}

static void c_draw_line(Canvas *c, int x0, int y0, int x1, int y1, Rgba col) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        blend_px(c, x0, y0, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void blit_surface_tinted(Canvas *c, SDL_Surface *s, int dx, int dy, Rgba tint) {
    if (!s) return;
    SDL_Surface *conv = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0);
    if (!conv) return;
    uint8_t *sp = (uint8_t *)conv->pixels;
    int pitch = conv->pitch;
    for (int y = 0; y < conv->h; y++) {
        uint8_t *row = sp + y * pitch;
        for (int x = 0; x < conv->w; x++) {
            uint8_t a = row[x * 4 + 3];
            if (a > 0) {
                Rgba p = { tint.r, tint.g, tint.b, (uint8_t)((uint32_t)a * tint.a / 255u) };
                blend_px(c, dx + x, dy + y, p);
            }
        }
    }
    SDL_FreeSurface(conv);
}

static int c_draw_text(Canvas *c, TTF_Font *font, int x, int y,
                       const char *txt, Rgba col, int right_align) {
    if (!font || !txt || !txt[0]) return 0;
    SDL_Color white = { 255, 255, 255, 255 };
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, txt, white);
    if (!s) return 0;
    int w = s->w;
    int ox = right_align ? (x - w) : x;
    /* Crisp dark drop-shadow so text stays readable even on 0% transparent background */
    Rgba sh = { 0, 0, 0, 225 };
    blit_surface_tinted(c, s, ox + 1, y + 1, sh);
    blit_surface_tinted(c, s, ox,     y,     col);
    SDL_FreeSurface(s);
    return w;
}

static void c_draw_sparkline(Canvas *c, TTF_Font *font,
                             int x, int y, int w, int h,
                             const float *ring, int head, int count, int cap,
                             float ymin, float ymax,
                             const char *title, const char *val_lbl,
                             Rgba line_col, uint8_t bg_alpha) {
    Rgba box_bg = { 6, 9, 14, (uint8_t)(bg_alpha > 30 ? bg_alpha : 70) };
    Rgba grid   = { 60, 72, 88, 120 };
    c_fill_rect(c, x, y, w, h, box_bg);
    c_draw_rect(c, x, y, w, h, grid);

    /* Mid horizontal dashed guide */
    int my = y + h / 2;
    for (int gx = x + 2; gx < x + w - 2; gx += 4) {
        blend_px(c, gx, my, grid);
    }

    int show_n = (count > 60) ? 60 : count;
    if (show_n >= 2 && ymax > ymin) {
        int gx0 = x + 2;
        int gw  = w - 4;
        int gy0 = y + 18;
        int gh  = h - 20;
        Rgba fill_col = { line_col.r, line_col.g, line_col.b, 55 };

        int prev_x = -1, prev_y = -1;
        for (int i = 0; i < show_n; i++) {
            int idx = (head - show_n + i + cap) % cap;
            float v = ring[idx];
            float r = (v - ymin) / (ymax - ymin);
            if (r < 0.0f) r = 0.0f;
            if (r > 1.0f) r = 1.0f;
            int px = gx0 + (int)((float)i / (float)(show_n - 1) * (float)gw);
            int py = gy0 + gh - (int)(r * (float)gh);

            /* Subtle vertical area fill under point */
            if (prev_x >= 0) {
                int span_x0 = prev_x;
                int span_x1 = px;
                for (int fx = span_x0; fx <= span_x1; fx++) {
                    float t = (span_x1 > span_x0) ? (float)(fx - span_x0) / (float)(span_x1 - span_x0) : 1.0f;
                    int fy = prev_y + (int)(t * (float)(py - prev_y));
                    c_fill_rect(c, fx, fy, 1, (gy0 + gh) - fy, fill_col);
                }
                c_draw_line(c, prev_x, prev_y, px, py, line_col);
            }
            prev_x = px;
            prev_y = py;
        }
    }

    if (font && title)   c_draw_text(c, font, x + 5, y + 1, title, line_col, 0);
    if (font && val_lbl) c_draw_text(c, font, x + w - 5, y + 1, val_lbl, (Rgba){240,246,252,255}, 1);
}

/* ---------------- Font Lifecycle (Pure CPU, No SDL_INIT_VIDEO needed!) ---------------- */

static TTF_Font *open_osd_font(int pt) {
    static const char *PATHS[] = {
        "/usr/trimui/res/full.ttf",
        "/mnt/SDCARD/Apps/SonataBrick/fonts/font.otf",
        "/mnt/SDCARD/Apps/Kikoeru/fonts/font.otf",
        "/usr/trimui/res/regular.ttf",
        "/mnt/SDCARD/Apps/FileManager/res/DroidSansFallback.ttf",
        NULL
    };
    for (int i = 0; PATHS[i]; i++) {
        TTF_Font *f = TTF_OpenFont(PATHS[i], pt);
        if (f) return f;
    }
    return NULL;
}

static void ensure_osd_fonts(void) {
    if (g_f_xs && g_f_sm && g_f_md) return;
    if (!TTF_WasInit()) {
        if (TTF_Init() != 0) return;
        g_ttf_owned = 1;
    }
    if (!g_f_xs) g_f_xs = open_osd_font(14);
    if (!g_f_sm) g_f_sm = open_osd_font(16);
    if (!g_f_md) g_f_md = open_osd_font(18);
}

void osd_render_init(void) {
    ensure_osd_fonts();
}

void osd_render_shutdown(void) {
    if (g_f_xs) { TTF_CloseFont(g_f_xs); g_f_xs = NULL; }
    if (g_f_sm) { TTF_CloseFont(g_f_sm); g_f_sm = NULL; }
    if (g_f_md) { TTF_CloseFont(g_f_md); g_f_md = NULL; }
    if (g_ttf_owned && TTF_WasInit()) {
        TTF_Quit();
        g_ttf_owned = 0;
    }
    unlink(OSD_PNG_TMP);
    unlink(OSD_PNG_0);
    unlink(OSD_PNG_1);
    unlink(OSD_MENU_PNG_0);
    unlink(OSD_MENU_PNG_1);
    unlink(OSD_NOTE_PNG_0);
    unlink(OSD_NOTE_PNG_1);
}

/* ---------------- Labels & Helpers ---------------- */

const char *osd_preset_name(OsdPreset p) {
    switch (p) {
    case OSD_PRESET_MINI_VERT:   return "1.极简竖排";
    case OSD_PRESET_TOP_STRIP:   return "2.横向小字条";
    case OSD_PRESET_RTSS:        return "3.RTSS 竖排";
    case OSD_PRESET_MANGOHUD:    return "4.MangoHud";
    case OSD_PRESET_DETAILED:    return "5.详细双曲线";
    case OSD_PRESET_MINI_GRAPHS: return "6.微窗双曲线";
    default:                     return "1.极简竖排";
    }
}

const char *osd_corner_name(OsdCorner c) {
    switch (c) {
    case OSD_CORNER_TL: return "左上 / 顶";
    case OSD_CORNER_TR: return "右上 / 顶";
    case OSD_CORNER_BL: return "左下 / 底";
    case OSD_CORNER_BR: return "右下 / 底";
    default:            return "左上 / 顶";
    }
}

const char *osd_alpha_name(OsdAlphaLevel a) {
    switch (a) {
    case OSD_ALPHA_TEXT_ONLY: return "0% 无底框";
    case OSD_ALPHA_ULTRA:     return "30% 极透";
    case OSD_ALPHA_HIGH:      return "45% 高透";
    case OSD_ALPHA_MEDIUM:    return "60% 半透";
    case OSD_ALPHA_SOLID:     return "78% 偏实";
    default:                  return "45% 高透";
    }
}

static uint8_t alpha_to_u8(OsdAlphaLevel a) {
    switch (a) {
    case OSD_ALPHA_TEXT_ONLY: return 0;
    case OSD_ALPHA_ULTRA:     return 76;
    case OSD_ALPHA_HIGH:      return 115;
    case OSD_ALPHA_MEDIUM:    return 153;
    case OSD_ALPHA_SOLID:     return 200;
    default:                  return 115;
    }
}

static void fmt_tte_short(const PowerTelemetry *t, char *out, size_t n) {
    int sec = (t->charging && t->ttf_sec > 0) ? t->ttf_sec : (int)t->ema_tte_sec;
    if (sec <= 60) {
        snprintf(out, n, t->charging ? "充电" : "--");
        return;
    }
    int mins = sec / 60;
    int h = mins / 60;
    int m = mins % 60;
    if (h > 0) snprintf(out, n, "%s%dh%02dm", t->charging ? "+" : "", h, m);
    else       snprintf(out, n, "%s%dm", t->charging ? "+" : "", m);
}

static void wait_osd_toast_consumed(void) {
    /* trimui_osdd removes /tmp/trimui_osd/osd_toast_msg once parsed; wait briefly so back-to-back slots never clobber */
    struct timespec ts = { 0, 10000000L }; /* 10ms */
    for (int i = 0; i < 12; i++) {
        if (access(OSD_TOAST_PATH, F_OK) != 0) break;
        nanosleep(&ts, NULL);
    }
}

static void write_osd_toast(const char *id, int duration_ms, int size_idx,
                            int x, int y, int w, int h,
                            const char *msg, const char *bg_path,
                            int fontsize, const char *fontcolor) {
    wait_osd_toast_consumed();
    char safe[256];
    size_t j = 0;
    for (size_t i = 0; msg && msg[i] && j + 2 < sizeof(safe); i++) {
        char ch = msg[i];
        if (ch == '"' || ch == '\\' || ch == '\n' || ch == '\r') ch = ' ';
        safe[j++] = ch;
    }
    safe[j] = '\0';

    char payload[768];
    int len = snprintf(payload, sizeof(payload),
        "{\n"
        "  \"type\":\"default\",\n"
        "  \"id\":\"%s\",\n"
        "  \"duration\":%d,\n"
        "  \"size\":%d,\n"
        "  \"x\":%d,\n"
        "  \"y\":%d,\n"
        "  \"w\":%d,\n"
        "  \"h\":%d,\n"
        "  \"message\":\"%s\",\n"
        "  \"font\":\"\",\n"
        "  \"bg\":\"%s\",\n"
        "  \"icon\":\"\",\n"
        "  \"fontsize\":%d,\n"
        "  \"fontcolor\":\"%s\"\n"
        "}\n",
        id, duration_ms, size_idx, x, y, w, h, safe, bg_path ? bg_path : "", fontsize, fontcolor);
    if (len <= 0) return;

    int fd = open(OSD_TOAST_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ssize_t wr = write(fd, payload, (size_t)len);
        (void)wr;
        close(fd);
    }
}

/* ---------------- 6 PC-Style OSD Renderers ---------------- */

static const Rgba C_WHITE = { 244, 248, 252, 255 };
static const Rgba C_MUTED = { 170, 182, 196, 255 };
static const Rgba C_CYAN  = {  88, 196, 255, 255 };
static const Rgba C_GREEN = {  74, 222, 128, 255 };
static const Rgba C_AMBER = { 251, 191,  36, 255 };
static const Rgba C_ORG   = { 255, 138,  76, 255 };
static const Rgba C_RED   = { 248, 113, 113, 255 };

void osd_render_push(const PowerTelemetry *t,
                     const float *hist_pwr, const float *hist_cpu_mhz,
                     int hist_head, int hist_count,
                     OsdPreset preset, OsdCorner corner, OsdAlphaLevel alpha,
                     int duration_ms) {
    if (!t) return;
    ensure_osd_fonts();
    if (!g_f_xs || !g_f_sm || !g_f_md) return;

    uint8_t bg_a = alpha_to_u8(alpha);
    char tte[24], b1[128], b2[128];
    fmt_tte_short(t, tte, sizeof(tte));
    const char *usb_tag = (t->usb_dev_count > 0)
        ? (t->usb_devs[0].is_audio ? "DAC" : "USB")
        : "无USB";

    int w = 160, h = 76;
    int is_horiz_bar = 0;

    switch (preset) {
    case OSD_PRESET_MINI_VERT:   w = 154; h = 74;  is_horiz_bar = 0; break;
    case OSD_PRESET_TOP_STRIP:   w = 640; h = 30;  is_horiz_bar = 1; break;
    case OSD_PRESET_RTSS:        w = 220; h = 138; is_horiz_bar = 0; break;
    case OSD_PRESET_MANGOHUD:    w = 424; h = 54;  is_horiz_bar = 1; break;
    case OSD_PRESET_DETAILED:    w = 328; h = 232; is_horiz_bar = 0; break;
    case OSD_PRESET_MINI_GRAPHS: w = 230; h = 126; is_horiz_bar = 0; break;
    default:                     w = 154; h = 74;  is_horiz_bar = 0; break;
    }

    Canvas cv;
    if (canvas_init(&cv, w, h) != 0) return;
    c_draw_panel(&cv, bg_a);

    if (preset == OSD_PRESET_MINI_VERT) {
        /* Preset 1: 最精简竖排（功耗 / CPU频率 / 剩余时间） */
        c_draw_text(&cv, g_f_sm, 8,  6, "PWR", C_CYAN, 0);
        snprintf(b1, sizeof(b1), "%.2fW", t->ema_power_mw / 1000.0f);
        c_draw_text(&cv, g_f_sm, w - 8, 6, b1, C_WHITE, 1);

        c_draw_text(&cv, g_f_sm, 8, 27, "CPU", C_AMBER, 0);
        snprintf(b1, sizeof(b1), "%dM", t->cpu_cur_khz / 1000);
        c_draw_text(&cv, g_f_sm, w - 8, 27, b1, C_WHITE, 1);

        c_draw_text(&cv, g_f_sm, 8, 48, "TTE", C_GREEN, 0);
        c_draw_text(&cv, g_f_sm, w - 8, 48, tte, C_WHITE, 1);

    } else if (preset == OSD_PRESET_TOP_STRIP) {
        /* Preset 2: 超细上方横向小字条 (640x30) */
        int tx = 10;
        snprintf(b1, sizeof(b1), "PWR %.2fW(%.0fmA)", t->ema_power_mw / 1000.0f, t->ema_current_ma);
        tx += c_draw_text(&cv, g_f_xs, tx, 6, b1, C_CYAN, 0) + 14;

        snprintf(b1, sizeof(b1), "BAT %d%% %.2fV %s", t->capacity, t->vbat_mv / 1000.0f, tte);
        tx += c_draw_text(&cv, g_f_xs, tx, 6, b1, t->capacity <= 15 ? C_RED : C_GREEN, 0) + 14;

        snprintf(b1, sizeof(b1), "CPU %dMx%d %.0fC",
                 t->cpu_cur_khz / 1000, t->cpu_online_cnt, t->cpu_temp_dc / 10.0f);
        tx += c_draw_text(&cv, g_f_xs, tx, 6, b1, C_AMBER, 0) + 14;

        c_draw_text(&cv, g_f_xs, w - 10, 6, usb_tag,
                    t->usb_dev_count > 0 ? C_WHITE : C_MUTED, 1);

    } else if (preset == OSD_PRESET_RTSS) {
        /* Preset 3: PC RivaTuner / MSI Afterburner 经典竖排 */
        int ry = 7;
        c_draw_text(&cv, g_f_sm, 8, ry, "PWR", C_CYAN, 0);
        snprintf(b1, sizeof(b1), "%.2fW  %.0fmA", t->ema_power_mw / 1000.0f, t->ema_current_ma);
        c_draw_text(&cv, g_f_sm, w - 8, ry, b1, C_WHITE, 1); ry += 21;

        c_draw_text(&cv, g_f_sm, 8, ry, "BAT", C_GREEN, 0);
        snprintf(b1, sizeof(b1), "%d%%  %.2fV", t->capacity, t->vbat_mv / 1000.0f);
        c_draw_text(&cv, g_f_sm, w - 8, ry, b1, C_WHITE, 1); ry += 21;

        c_draw_text(&cv, g_f_sm, 8, ry, "TTE", C_GREEN, 0);
        snprintf(b1, sizeof(b1), "%s  %.1fC", tte, t->bat_temp_dc / 10.0f);
        c_draw_text(&cv, g_f_sm, w - 8, ry, b1, C_WHITE, 1); ry += 21;

        c_draw_text(&cv, g_f_sm, 8, ry, "CPU", C_ORG, 0);
        snprintf(b1, sizeof(b1), "%dMHz  %d核", t->cpu_cur_khz / 1000, t->cpu_online_cnt);
        c_draw_text(&cv, g_f_sm, w - 8, ry, b1, C_WHITE, 1); ry += 21;

        c_draw_text(&cv, g_f_sm, 8, ry, "TMP", C_AMBER, 0);
        snprintf(b1, sizeof(b1), "SoC %.1fC  BL %d", t->cpu_temp_dc / 10.0f, t->backlight);
        c_draw_text(&cv, g_f_sm, w - 8, ry, b1, C_WHITE, 1); ry += 21;

        c_draw_text(&cv, g_f_sm, 8, ry, "USB", C_CYAN, 0);
        if (t->usb_dev_count > 0) {
            snprintf(b1, sizeof(b1), "%s %dmA", usb_tag, t->usb_devs[0].max_power_ma);
        } else {
            snprintf(b1, sizeof(b1), "未接入");
        }
        c_draw_text(&cv, g_f_sm, w - 8, ry, b1, t->usb_dev_count > 0 ? C_WHITE : C_MUTED, 1);

    } else if (preset == OSD_PRESET_MANGOHUD) {
        /* Preset 4: MangoHud / Steam Deck 双行信息条 + 彩色电量条 */
        snprintf(b1, sizeof(b1), "PWR %.2fW %.0fmA", t->ema_power_mw / 1000.0f, t->ema_current_ma);
        c_draw_text(&cv, g_f_sm, 10, 5, b1, C_CYAN, 0);

        snprintf(b1, sizeof(b1), "CPU %dMx%d %.0fC  %s",
                 t->cpu_cur_khz / 1000, t->cpu_online_cnt, t->cpu_temp_dc / 10.0f, usb_tag);
        c_draw_text(&cv, g_f_sm, w - 10, 5, b1, C_AMBER, 1);

        snprintf(b1, sizeof(b1), "BAT %d%% %.2fV %s", t->capacity, t->vbat_mv / 1000.0f, tte);
        c_draw_text(&cv, g_f_xs, 10, 29, b1, C_GREEN, 0);

        /* Mini battery progress bar */
        int bx = 198, by = 33, bw = 136, bh = 11;
        c_fill_rect(&cv, bx, by, bw, bh, (Rgba){40, 48, 60, 180});
        int fw = (bw * t->capacity) / 100;
        if (fw > bw) fw = bw;
        Rgba bc = t->capacity <= 15 ? C_RED : (t->charging ? C_AMBER : C_GREEN);
        if (fw > 0) c_fill_rect(&cv, bx, by, fw, bh, bc);
        c_draw_rect(&cv, bx, by, bw, bh, (Rgba){130, 145, 165, 200});

        snprintf(b1, sizeof(b1), "BL %d", t->backlight);
        c_draw_text(&cv, g_f_xs, w - 10, 29, b1, C_MUTED, 1);

    } else if (preset == OSD_PRESET_DETAILED) {
        /* Preset 5: 详细监控 + 功耗曲线 & CPU频率曲线 */
        int ry = 6;
        snprintf(b1, sizeof(b1), "PWR %.2fW (%.0fmA)", t->ema_power_mw / 1000.0f, t->ema_current_ma);
        c_draw_text(&cv, g_f_md, 8, ry, b1, C_CYAN, 0);
        c_draw_text(&cv, g_f_md, w - 8, ry, tte, C_GREEN, 1);
        ry += 24;

        snprintf(b1, sizeof(b1), "BAT %d%%  VBAT %.2fV  VSYS %.2fV",
                 t->capacity, t->vbat_mv / 1000.0f, t->vsys_mv / 1000.0f);
        c_draw_text(&cv, g_f_xs, 8, ry, b1, C_WHITE, 0);
        ry += 19;

        snprintf(b1, sizeof(b1), "CPU %dMHz (%d核)  SoC %.1fC  电池 %.1fC",
                 t->cpu_cur_khz / 1000, t->cpu_online_cnt,
                 t->cpu_temp_dc / 10.0f, t->bat_temp_dc / 10.0f);
        c_draw_text(&cv, g_f_xs, 8, ry, b1, C_AMBER, 0);
        ry += 19;

        snprintf(b1, sizeof(b1), "背光 %d/255   OTG %dmA   USB: %s",
                 t->backlight, pmic_otg_limit_ma(t->reg_1e), usb_tag);
        c_draw_text(&cv, g_f_xs, 8, ry, b1, C_MUTED, 0);
        ry += 22;

        /* Compute dynamic power max for sparkline */
        float pmax = 2500.0f;
        int sn = (hist_count > 60) ? 60 : hist_count;
        for (int i = 0; i < sn; i++) {
            int idx = (hist_head - sn + i + HIST_CAP) % HIST_CAP;
            if (hist_pwr[idx] > pmax - 300.0f) pmax = hist_pwr[idx] + 400.0f;
        }
        snprintf(b2, sizeof(b2), "%.2fW", t->ema_power_mw / 1000.0f);
        c_draw_sparkline(&cv, g_f_xs, 8, ry, w - 16, 66,
                         hist_pwr, hist_head, hist_count, HIST_CAP,
                         0.0f, pmax, "功耗曲线 (60s)", b2, C_CYAN, bg_a);
        ry += 72;

        snprintf(b2, sizeof(b2), "%dMHz", t->cpu_cur_khz / 1000);
        c_draw_sparkline(&cv, g_f_xs, 8, ry, w - 16, 64,
                         hist_cpu_mhz, hist_head, hist_count, HIST_CAP,
                         300.0f, 2100.0f, "CPU频率 (MHz)", b2, C_ORG, bg_a);

    } else {
        /* Preset 6: 极客微窗双曲线 (230x126) */
        snprintf(b1, sizeof(b1), "%.2fW  %d%%  %s", t->ema_power_mw / 1000.0f, t->capacity, tte);
        c_draw_text(&cv, g_f_xs, 8, 4, b1, C_WHITE, 0);

        float pmax = 2500.0f;
        int sn = (hist_count > 60) ? 60 : hist_count;
        for (int i = 0; i < sn; i++) {
            int idx = (hist_head - sn + i + HIST_CAP) % HIST_CAP;
            if (hist_pwr[idx] > pmax - 300.0f) pmax = hist_pwr[idx] + 400.0f;
        }
        snprintf(b2, sizeof(b2), "%.2fW", t->ema_power_mw / 1000.0f);
        c_draw_sparkline(&cv, g_f_xs, 6, 23, w - 12, 47,
                         hist_pwr, hist_head, hist_count, HIST_CAP,
                         0.0f, pmax, "PWR", b2, C_CYAN, bg_a);

        snprintf(b2, sizeof(b2), "%dMx%d", t->cpu_cur_khz / 1000, t->cpu_online_cnt);
        c_draw_sparkline(&cv, g_f_xs, 6, 74, w - 12, 46,
                         hist_cpu_mhz, hist_head, hist_count, HIST_CAP,
                         300.0f, 2100.0f, "CPU", b2, C_ORG, bg_a);
    }

    /* Atomic write to alternating /tmp PNG file so trimui_osdd always reloads fresh frame */
    const char *dst_png = g_png_flip ? OSD_PNG_1 : OSD_PNG_0;
    g_png_flip ^= 1;
    if (save_canvas_png(&cv, OSD_PNG_TMP) == 0 && rename(OSD_PNG_TMP, dst_png) == 0) {
        int pad = 10;
        int ox = pad, oy = pad;
        if (is_horiz_bar) {
            ox = (SCREEN_W - w) / 2;
            oy = (corner == OSD_CORNER_BL || corner == OSD_CORNER_BR) ? (SCREEN_H - h - pad) : pad;
        } else {
            ox = (corner == OSD_CORNER_TR || corner == OSD_CORNER_BR) ? (SCREEN_W - w - pad) : pad;
            oy = (corner == OSD_CORNER_BL || corner == OSD_CORNER_BR) ? (SCREEN_H - h - pad) : pad;
        }
        write_osd_toast("com.trimui.osd.msg.powertuner", duration_ms, 0,
                        ox, oy, w, h, " ", dst_png, 14, "00000000");
    }
    canvas_free(&cv);
}

void osd_render_hide(void) {
    write_osd_toast("com.trimui.osd.msg.powertuner", 1, 0,
                    10, 10, 10, 10, " ", "", 14, "00000000");
}

void osd_render_notice(const char *msg, int duration_ms) {
    ensure_osd_fonts();
    if (!g_f_sm) {
        write_osd_toast("com.trimui.osd.msg.powertuner_note", duration_ms, 2,
                        212, 700, 600, 48, msg, "", 20, "FF3FB950");
        return;
    }
    int tw = 0, th = 0;
    TTF_SizeUTF8(g_f_sm, msg, &tw, &th);
    int w = tw + 28;
    if (w < 220) w = 220;
    if (w > 960) w = 960;
    int h = th + 14;
    Canvas cv;
    if (canvas_init(&cv, w, h) != 0) return;
    c_draw_panel(&cv, 150);
    c_draw_text(&cv, g_f_sm, 14, 7, msg, C_GREEN, 0);
    const char *dst_png = g_note_flip ? OSD_NOTE_PNG_1 : OSD_NOTE_PNG_0;
    g_note_flip ^= 1;
    if (save_canvas_png(&cv, OSD_PNG_TMP) == 0 && rename(OSD_PNG_TMP, dst_png) == 0) {
        write_osd_toast("com.trimui.osd.msg.powertuner_note", duration_ms, 0,
                        (SCREEN_W - w) / 2, SCREEN_H - h - 14, w, h, " ", dst_png, 14, "00000000");
    }
    canvas_free(&cv);
}

static Rgba tone_to_color(int tone) {
    switch (tone) {
    case 1:  return C_GREEN;
    case 2:  return C_CYAN;
    case 3:  return C_AMBER;
    case 4:  return C_RED;
    case 5:  return C_MUTED;
    default: return C_WHITE;
    }
}

void osd_render_menu_push(const PowerTelemetry *t,
                          const OsdMenuRow *rows, int row_count, int sel_idx,
                          const char *footer_hint, int duration_ms) {
    if (!rows || row_count <= 0) return;
    ensure_osd_fonts();
    if (!g_f_xs || !g_f_sm || !g_f_md) return;

    int w = 520;
    int row_h = (row_count > 10) ? 36 : 40;
    int row_step = (row_count > 10) ? 40 : 44;
    int hdr_h = 46;
    int ftr_h = 34;
    int h = hdr_h + row_count * row_step + ftr_h + 10;
    if (h > SCREEN_H - 36) h = SCREEN_H - 36;

    Canvas cv;
    if (canvas_init(&cv, w, h) != 0) return;

    /* Translucent sleek dark glass backdrop */
    c_draw_panel(&cv, 212);

    /* Top header strip */
    c_fill_rect(&cv, 2, 2, w - 4, hdr_h - 4, (Rgba){18, 26, 38, 230});
    c_fill_rect(&cv, 2, hdr_h - 2, w - 4, 1, (Rgba){64, 118, 188, 190});
    c_draw_text(&cv, g_f_md, 16, 12, "PowerTuner 设置", C_CYAN, 0);

    if (t) {
        char stat[96];
        snprintf(stat, sizeof(stat), "%.2fW | %d%% | %dMHz",
                 t->ema_power_mw / 1000.0f, t->capacity, t->cpu_cur_khz / 1000);
        c_draw_text(&cv, g_f_xs, w - 16, 16, stat, C_GREEN, 1);
    }

    int y = hdr_h + 6;
    for (int i = 0; i < row_count; i++) {
        int is_sel = (i == sel_idx);
        Rgba rbg = is_sel ? (Rgba){31, 64, 108, 225} : (Rgba){16, 22, 32, 165};
        Rgba rbd = is_sel ? (Rgba){88, 196, 255, 240} : (Rgba){46, 58, 74, 150};
        c_fill_rect(&cv, 14, y, w - 28, row_h, rbg);
        c_draw_rect(&cv, 14, y, w - 28, row_h, rbd);

        if (is_sel) {
            c_fill_rect(&cv, 14, y + 4, 4, row_h - 8, C_CYAN);
        }
        int ty = y + (row_h - 18) / 2;
        c_draw_text(&cv, g_f_sm, 28, ty, rows[i].label,
                    is_sel ? C_WHITE : C_MUTED, 0);
        c_draw_text(&cv, g_f_sm, w - 26, ty, rows[i].value,
                    tone_to_color(rows[i].tone), 1);
        y += row_step;
    }

    /* Footer bar */
    int fy = h - ftr_h;
    c_fill_rect(&cv, 2, fy, w - 4, 1, (Rgba){46, 58, 74, 170});
    c_draw_text(&cv, g_f_xs, 16, fy + 10,
                footer_hint ? footer_hint : "上下选择  左右/A调节  B或MENU+START关闭菜单",
                C_MUTED, 0);

    const char *dst_png = g_menu_flip ? OSD_MENU_PNG_1 : OSD_MENU_PNG_0;
    g_menu_flip ^= 1;
    if (save_canvas_png(&cv, OSD_PNG_TMP) == 0 && rename(OSD_PNG_TMP, dst_png) == 0) {
        int ox = (SCREEN_W - w) / 2;
        int oy = (SCREEN_H - h) / 2;
        write_osd_toast("com.trimui.osd.msg.powertuner_menu", duration_ms, 0,
                        ox, oy, w, h, " ", dst_png, 14, "00000000");
    }
    canvas_free(&cv);
}

void osd_render_menu_hide(void) {
    write_osd_toast("com.trimui.osd.msg.powertuner_menu", 1, 0,
                    10, 10, 10, 10, " ", "", 14, "00000000");
}
