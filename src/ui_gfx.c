#define _POSIX_C_SOURCE 200809L

#include "ui_gfx.h"

#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const SDL_Color COL_BG     = { 13, 17, 23, 255 };
const SDL_Color COL_CARD   = { 22, 27, 34, 255 };
const SDL_Color COL_CARD2  = { 30, 37, 47, 255 };
const SDL_Color COL_BORDER = { 48, 54, 61, 255 };
const SDL_Color COL_ACCENT = { 31, 111, 235, 255 };
const SDL_Color COL_CYAN   = { 88, 166, 255, 255 };
const SDL_Color COL_GREEN  = { 63, 185, 80, 255 };
const SDL_Color COL_AMBER  = { 210, 153, 34, 255 };
const SDL_Color COL_RED    = { 248, 81, 73, 255 };
const SDL_Color COL_TEXT   = { 240, 246, 252, 255 };
const SDL_Color COL_SUB    = { 139, 148, 158, 255 };
const SDL_Color COL_SEL_BG = { 26, 48, 82, 255 };

/* ---------------- Signals ---------------- */

static void crash_signal_handler(int sig) {
    char msg[64];
    int len = snprintf(msg, sizeof(msg), "\n[FATAL] PowerTuner caught signal %d\n", sig);
    if (len > 0) {
        ssize_t wr = write(STDERR_FILENO, msg, (size_t)len);
        (void)wr;
    }
    _exit(128 + sig);
}

void ui_install_signal_handlers(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGSEGV, crash_signal_handler);
    signal(SIGABRT, crash_signal_handler);
    signal(SIGBUS,  crash_signal_handler);
    signal(SIGFPE,  crash_signal_handler);
}

/* ---------------- Fonts ---------------- */

static TTF_Font *open_cjk_font(int pt) {
    static const char *PATHS[] = {
        "./fonts/font.otf",
        "./font.ttf",
        "/usr/trimui/res/full.ttf",
        "/mnt/SDCARD/Apps/SonataBrick/fonts/font.otf",
        "/mnt/SDCARD/Apps/Kikoeru/fonts/font.otf",
        "/mnt/SDCARD/Apps/Vibe/fonts/font.otf",
        "/usr/trimui/res/regular.ttf",
        "/mnt/SDCARD/Apps/FileManager/res/DroidSansFallback.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        NULL
    };
    static int logged = 0;
    for (int i = 0; PATHS[i]; i++) {
        TTF_Font *f = TTF_OpenFont(PATHS[i], pt);
        if (f) {
            if (!logged) {
                fprintf(stderr, "[ui_gfx] Loaded CJK font: %s\n", PATHS[i]);
                logged = 1;
            }
            return f;
        }
    }
    return NULL;
}

int ui_fonts_init(UiFonts *f) {
    memset(f, 0, sizeof(*f));
    f->sm = open_cjk_font(20);
    f->md = open_cjk_font(22);
    f->lg = open_cjk_font(28);
    f->xl = open_cjk_font(40);
    if (!f->sm || !f->md || !f->lg || !f->xl) {
        ui_fonts_quit(f);
        return -1;
    }
    return 0;
}

void ui_fonts_quit(UiFonts *f) {
    ui_text_cache_clear();
    if (f->sm) { TTF_CloseFont(f->sm); f->sm = NULL; }
    if (f->md) { TTF_CloseFont(f->md); f->md = NULL; }
    if (f->lg) { TTF_CloseFont(f->lg); f->lg = NULL; }
    if (f->xl) { TTF_CloseFont(f->xl); f->xl = NULL; }
}

/* ---------------- 256-slot LRU Text Cache ---------------- */

#define TC_CAP 256

typedef struct {
    uint32_t     hash;
    uint32_t     rgba;
    uint32_t     last_use;
    TTF_Font    *font;
    int          w;
    int          h;
    char        *text;
    SDL_Texture *tex;
} TextSlot;

static TextSlot g_tc[TC_CAP];
static uint32_t g_tc_tick = 0;

static uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static uint32_t pack_col(SDL_Color c) {
    return ((uint32_t)c.r << 24) | ((uint32_t)c.g << 16) | ((uint32_t)c.b << 8) | c.a;
}

void ui_text_cache_clear(void) {
    for (int i = 0; i < TC_CAP; i++) {
        if (g_tc[i].tex) SDL_DestroyTexture(g_tc[i].tex);
        free(g_tc[i].text);
        memset(&g_tc[i], 0, sizeof(g_tc[i]));
    }
    g_tc_tick = 0;
}

static SDL_Texture *get_cached(SDL_Renderer *ren, TTF_Font *font,
                               const char *text, SDL_Color col,
                               int *out_w, int *out_h) {
    if (!ren || !font || !text || !text[0]) return NULL;
    uint32_t h = fnv1a(text);
    uint32_t rgba = pack_col(col);
    uint32_t now = ++g_tc_tick;

    int victim = 0;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < TC_CAP; i++) {
        if (g_tc[i].tex && g_tc[i].hash == h && g_tc[i].font == font &&
            g_tc[i].rgba == rgba && g_tc[i].text && strcmp(g_tc[i].text, text) == 0) {
            g_tc[i].last_use = now;
            if (out_w) *out_w = g_tc[i].w;
            if (out_h) *out_h = g_tc[i].h;
            return g_tc[i].tex;
        }
        if (!g_tc[i].tex) {
            victim = i;
            oldest = 0;
        } else if (g_tc[i].last_use < oldest) {
            oldest = g_tc[i].last_use;
            victim = i;
        }
    }

    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, text, col);
    if (!surf) return NULL;
    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, surf);
    int w = surf->w, hh = surf->h;
    SDL_FreeSurface(surf);
    if (!tex) return NULL;

    if (g_tc[victim].tex) SDL_DestroyTexture(g_tc[victim].tex);
    free(g_tc[victim].text);
    g_tc[victim].hash = h;
    g_tc[victim].rgba = rgba;
    g_tc[victim].last_use = now;
    g_tc[victim].font = font;
    g_tc[victim].w = w;
    g_tc[victim].h = hh;
    g_tc[victim].text = strdup(text);
    g_tc[victim].tex = tex;
    if (out_w) *out_w = w;
    if (out_h) *out_h = hh;
    return tex;
}

void ui_draw_text(SDL_Renderer *ren, TTF_Font *font, int x, int y,
                  const char *text, SDL_Color col) {
    int w = 0, h = 0;
    SDL_Texture *t = get_cached(ren, font, text, col, &w, &h);
    if (!t) return;
    SDL_Rect dst = { x, y, w, h };
    SDL_RenderCopy(ren, t, NULL, &dst);
}

void ui_draw_text_right(SDL_Renderer *ren, TTF_Font *font, int right_x, int y,
                        const char *text, SDL_Color col) {
    int w = 0, h = 0;
    SDL_Texture *t = get_cached(ren, font, text, col, &w, &h);
    if (!t) return;
    SDL_Rect dst = { right_x - w, y, w, h };
    SDL_RenderCopy(ren, t, NULL, &dst);
}

void ui_draw_text_centered(SDL_Renderer *ren, TTF_Font *font, int cx, int cy,
                           const char *text, SDL_Color col) {
    int w = 0, h = 0;
    SDL_Texture *t = get_cached(ren, font, text, col, &w, &h);
    if (!t) return;
    SDL_Rect dst = { cx - w / 2, cy - h / 2, w, h };
    SDL_RenderCopy(ren, t, NULL, &dst);
}

/* ---------------- Primitives ---------------- */

void ui_fill_rect(SDL_Renderer *ren, int x, int y, int w, int h, SDL_Color col) {
    SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
    SDL_Rect r = { x, y, w, h };
    SDL_RenderFillRect(ren, &r);
}

void ui_draw_rect(SDL_Renderer *ren, int x, int y, int w, int h, SDL_Color col) {
    SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
    SDL_Rect r = { x, y, w, h };
    SDL_RenderDrawRect(ren, &r);
}

void ui_draw_card(SDL_Renderer *ren, int x, int y, int w, int h,
                  SDL_Color fill, SDL_Color border) {
    ui_fill_rect(ren, x, y, w, h, fill);
    ui_draw_rect(ren, x, y, w, h, border);
}

void ui_draw_pill(SDL_Renderer *ren, TTF_Font *font, int x, int cy, int pad_x,
                  const char *text, SDL_Color bg, SDL_Color fg, int *out_w) {
    int tw = 0, th = 0;
    SDL_Texture *t = get_cached(ren, font, text, fg, &tw, &th);
    int fh = TTF_FontHeight(font);
    int ph = (fh + 8 > 32) ? (fh + 8) : 32;
    int pw = tw + pad_x * 2;
    ui_fill_rect(ren, x, cy - ph / 2, pw, ph, bg);
    if (t) {
        SDL_Rect dst = { x + pad_x, cy - th / 2, tw, th };
        SDL_RenderCopy(ren, t, NULL, &dst);
    }
    if (out_w) *out_w = pw;
}

void ui_draw_bar(SDL_Renderer *ren, int x, int y, int w, int h, float ratio,
                 SDL_Color bg, SDL_Color fg) {
    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;
    ui_fill_rect(ren, x, y, w, h, bg);
    int fw = (int)((float)w * ratio);
    if (fw > 0) ui_fill_rect(ren, x, y, fw, h, fg);
    ui_draw_rect(ren, x, y, w, h, COL_BORDER);
}

/* ---------------- Dual-Series Telemetry Chart ---------------- */

void ui_draw_dual_chart(SDL_Renderer *ren, const UiFonts *f,
                        int x, int y, int w, int h,
                        const float *pwr_mw, const float *vbat_mv,
                        int count, int head, int cap) {
    ui_draw_card(ren, x, y, w, h, COL_CARD, COL_BORDER);

    int gx = x + 78;
    int gy = y + 40;
    int gw = w - 156;
    int gh = h - 66;
    if (gw < 40 || gh < 40) return;

    /* Grid lines */
    SDL_Color grid = { 33, 39, 48, 255 };
    for (int i = 0; i <= 4; i++) {
        int ly = gy + (gh * i) / 4;
        SDL_SetRenderDrawColor(ren, grid.r, grid.g, grid.b, 255);
        SDL_RenderDrawLine(ren, gx, ly, gx + gw, ly);
    }
    ui_draw_rect(ren, gx, gy, gw, gh, COL_BORDER);

    /* Compute dynamic Y scale for Power (mW) and Voltage (mV) */
    float p_min = 0.0f, p_max = 2500.0f;
    float v_min = 3400.0f, v_max = 4300.0f;
    float p_sum = 0.0f, p_hi = 0.0f, p_lo = 99999.0f;
    int valid_n = 0;

    if (count > 0) {
        for (int i = 0; i < count; i++) {
            int idx = (head - count + i + cap) % cap;
            float pm = pwr_mw[idx];
            if (pm > 1.0f) {
                if (pm > p_hi) p_hi = pm;
                if (pm < p_lo) p_lo = pm;
                p_sum += pm;
                valid_n++;
            }
        }
        if (p_hi > 2200.0f) {
            p_max = ((int)(p_hi / 500.0f) + 1) * 500.0f;
        }
    }

    /* Header legend inside chart card */
    char hdr[128];
    if (valid_n > 0) {
        snprintf(hdr, sizeof(hdr), "实时曲线 (%ds)  均 %.2fW  峰 %.2fW  谷 %.2fW",
                 count, (p_sum / (float)valid_n) / 1000.0f, p_hi / 1000.0f, p_lo / 1000.0f);
    } else {
        snprintf(hdr, sizeof(hdr), "实时功耗 & 电压曲线 (等待采样...)");
    }
    ui_draw_text(ren, f->sm, x + 16, y + 8, hdr, COL_TEXT);
    ui_draw_text_right(ren, f->sm, x + w - 16, y + 8, "蓝:功耗(W)  黄:电压(V)", COL_SUB);

    /* Left axis (Power W) & Right axis (Voltage V) */
    char lb[24];
    snprintf(lb, sizeof(lb), "%.1fW", p_max / 1000.0f);
    ui_draw_text(ren, f->sm, x + 8, gy - 10, lb, COL_CYAN);
    snprintf(lb, sizeof(lb), "%.1fW", (p_max * 0.5f) / 1000.0f);
    ui_draw_text(ren, f->sm, x + 8, gy + gh / 2 - 10, lb, COL_CYAN);
    ui_draw_text(ren, f->sm, x + 8, gy + gh - 14, "0.0W", COL_CYAN);

    ui_draw_text_right(ren, f->sm, x + w - 8, gy - 10, "4.3V", COL_AMBER);
    ui_draw_text_right(ren, f->sm, x + w - 8, gy + gh / 2 - 10, "3.85V", COL_AMBER);
    ui_draw_text_right(ren, f->sm, x + w - 8, gy + gh - 14, "3.4V", COL_AMBER);

    if (count < 2) return;

    /* Plot Voltage (Amber) then Power (Cyan, 2px thick) */
    int prev_vx = -1, prev_vy = -1;
    int prev_px = -1, prev_py = -1;
    for (int i = 0; i < count; i++) {
        int idx = (head - count + i + cap) % cap;
        int px = gx + (int)((float)i / (float)(cap - 1) * (float)gw);

        float vm = vbat_mv[idx];
        if (vm > 2500.0f) {
            float vr = (vm - v_min) / (v_max - v_min);
            if (vr < 0.0f) vr = 0.0f;
            if (vr > 1.0f) vr = 1.0f;
            int vy = gy + gh - (int)(vr * (float)gh);
            if (prev_vx >= 0) {
                SDL_SetRenderDrawColor(ren, COL_AMBER.r, COL_AMBER.g, COL_AMBER.b, 255);
                SDL_RenderDrawLine(ren, prev_vx, prev_vy, px, vy);
            }
            prev_vx = px;
            prev_vy = vy;
        }

        float pm = pwr_mw[idx];
        if (pm > 1.0f) {
            float pr = (pm - p_min) / (p_max - p_min);
            if (pr < 0.0f) pr = 0.0f;
            if (pr > 1.0f) pr = 1.0f;
            int py = gy + gh - (int)(pr * (float)gh);
            if (prev_px >= 0) {
                SDL_SetRenderDrawColor(ren, COL_CYAN.r, COL_CYAN.g, COL_CYAN.b, 255);
                SDL_RenderDrawLine(ren, prev_px, prev_py, px, py);
                SDL_RenderDrawLine(ren, prev_px, prev_py + 1, px, py + 1);
            }
            prev_px = px;
            prev_py = py;
        }
    }
}
