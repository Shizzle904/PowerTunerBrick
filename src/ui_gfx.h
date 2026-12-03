#ifndef POWERTUNER_UI_GFX_H
#define POWERTUNER_UI_GFX_H

#include <SDL.h>
#include <SDL_ttf.h>

typedef struct {
    TTF_Font *sm;  /* 20px */
    TTF_Font *md;  /* 22px */
    TTF_Font *lg;  /* 28px */
    TTF_Font *xl;  /* 40px */
} UiFonts;

/* Palette */
extern const SDL_Color COL_BG;
extern const SDL_Color COL_CARD;
extern const SDL_Color COL_CARD2;
extern const SDL_Color COL_BORDER;
extern const SDL_Color COL_ACCENT;
extern const SDL_Color COL_CYAN;
extern const SDL_Color COL_GREEN;
extern const SDL_Color COL_AMBER;
extern const SDL_Color COL_RED;
extern const SDL_Color COL_TEXT;
extern const SDL_Color COL_SUB;
extern const SDL_Color COL_SEL_BG;

void ui_install_signal_handlers(void);
int  ui_fonts_init(UiFonts *f);
void ui_fonts_quit(UiFonts *f);
void ui_text_cache_clear(void);

/* Text rendering (cached) */
void ui_draw_text(SDL_Renderer *ren, TTF_Font *font, int x, int y,
                  const char *text, SDL_Color col);
void ui_draw_text_right(SDL_Renderer *ren, TTF_Font *font, int right_x, int y,
                        const char *text, SDL_Color col);
void ui_draw_text_centered(SDL_Renderer *ren, TTF_Font *font, int cx, int cy,
                           const char *text, SDL_Color col);

/* Primitives */
void ui_fill_rect(SDL_Renderer *ren, int x, int y, int w, int h, SDL_Color col);
void ui_draw_rect(SDL_Renderer *ren, int x, int y, int w, int h, SDL_Color col);
void ui_draw_card(SDL_Renderer *ren, int x, int y, int w, int h,
                  SDL_Color fill, SDL_Color border);
void ui_draw_pill(SDL_Renderer *ren, TTF_Font *font, int x, int cy, int pad_x,
                  const char *text, SDL_Color bg, SDL_Color fg, int *out_w);
void ui_draw_bar(SDL_Renderer *ren, int x, int y, int w, int h, float ratio,
                 SDL_Color bg, SDL_Color fg);

/* Dual-series sparkline chart */
void ui_draw_dual_chart(SDL_Renderer *ren, const UiFonts *f,
                        int x, int y, int w, int h,
                        const float *pwr_mw, const float *vbat_mv,
                        int count, int head, int cap);

#endif /* POWERTUNER_UI_GFX_H */
