#define _POSIX_C_SOURCE 200809L

#include <SDL.h>
#include <SDL_ttf.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "osd_render.h"
#include "platform.h"
#include "pmic.h"
#include "ui_gfx.h"

#define SCREEN_W 1024
#define SCREEN_H 768

#define PID_FILE "/tmp/powertuner.pid"
#define UI_FILE  "/tmp/powertuner.ui"
#define CTL_FILE "/tmp/powertuner.ctl"

enum {
    TAB_OVERVIEW = 0,
    TAB_TUNING,
    TAB_LED,
    TAB_OSD,
    TAB_USB,
    TAB_COUNT
};

typedef struct {
    int   valid;
    float pwr_mw;
    float curr_ma;
    int   vbat_mv;
    float tte_sec;
    char  label[64];
} BaselineSnap;

typedef struct {
    int            running;
    int            in_fg;
    int            tab;
    int            sel[TAB_COUNT];

    int            osd_enabled;
    OsdPreset      osd_preset;
    OsdCorner      osd_corner;
    OsdAlphaLevel  osd_alpha;

    PowerTelemetry tel;
    float          hist_pwr[HIST_CAP];
    float          hist_vbat[HIST_CAP];
    float          hist_cpu[HIST_CAP];
    int            hist_head;
    int            hist_count;
    uint32_t       last_seq;
    uint32_t       last_rgb_rev;

    BaselineSnap   base;

    char           toast[128];
    uint32_t       toast_until;
    int            dirty;
} AppState;

static volatile sig_atomic_t g_term_sig = 0;

static void term_handler(int sig) {
    (void)sig;
    g_term_sig = 1;
}

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void write_pid_file(void) {
    FILE *f = fopen(PID_FILE, "w");
    if (f) {
        fprintf(f, "%d\n", (int)getpid());
        fclose(f);
    }
}

static int read_ctl_cmd(char *out, size_t n) {
    int fd = open(CTL_FILE, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t nr = read(fd, out, n - 1);
    close(fd);
    unlink(CTL_FILE);
    if (nr <= 0) return 0;
    out[nr] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    return out[0] != '\0';
}

static void set_toast(AppState *app, const char *msg, uint32_t duration_ms) {
    snprintf(app->toast, sizeof(app->toast), "%s", msg);
    app->toast_until = platform_now_ms() + duration_ms;
    app->dirty = 1;
}

static void fmt_duration(int sec, char *out, size_t n) {
    if (sec <= 0) {
        snprintf(out, n, "--");
        return;
    }
    int mins = sec / 60;
    int h = mins / 60;
    int m = mins % 60;
    if (h > 0) snprintf(out, n, "%dh %02dm", h, m);
    else       snprintf(out, n, "%d min", m);
}

static void fmt_signed_duration(int sec, char *out, size_t n) {
    int neg = (sec < 0);
    int a = neg ? -sec : sec;
    int mins = a / 60;
    int h = mins / 60;
    int m = mins % 60;
    if (h > 0) snprintf(out, n, "%s%dh%02dm", neg ? "-" : "+", h, m);
    else       snprintf(out, n, "%s%dm", neg ? "-" : "+", m);
}

static void capture_baseline(AppState *app) {
    const PowerTelemetry *t = &app->tel;
    if (t->ema_power_mw < 1.0f) {
        set_toast(app, "暂无有效功耗采样，请稍候 1-2 秒再按 X", 2200);
        return;
    }
    app->base.valid   = 1;
    app->base.pwr_mw  = t->ema_power_mw;
    app->base.curr_ma = t->ema_current_ma;
    app->base.vbat_mv = t->vbat_mv;
    app->base.tte_sec = t->ema_tte_sec;
    if (t->usb_dev_count > 0) {
        snprintf(app->base.label, sizeof(app->base.label), "BL%d %.18s",
                 t->backlight, t->usb_devs[0].product);
    } else {
        snprintf(app->base.label, sizeof(app->base.label), "BL%d 无USB外设",
                 t->backlight);
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "已锁定基准: %.0f mW (%.0f mA) [%s]",
             app->base.pwr_mw, app->base.curr_ma, app->base.label);
    set_toast(app, msg, 2500);
}

static void step_rgb_driver(AppState *app, int in_fg) {
    const PowerTelemetry *t = &app->tel;
    int has_5v = (t->usb_online || t->charging ||
                  ((t->reg_19 & 0x10u) && (t->reg_13 & 0x01u)) ||
                  (t->usbc0_vmid_en && t->usbc0_drivevbus_en));
    platform_rgb_tick(platform_now_ms(), t->capacity, t->charging,
                      t->discharging, has_5v, in_fg);
    RgbLiveState st;
    platform_rgb_get_live_state(&st);
    if (st.visual_rev != app->last_rgb_rev) {
        app->last_rgb_rev = st.visual_rev;
        if (in_fg && app->tab == TAB_LED) {
            app->dirty = 1;
        }
    }
}

static void toggle_csv_logging(AppState *app) {
    if (pmic_csv_is_active()) {
        pmic_csv_stop();
        set_toast(app, "已停止 CSV 功耗日志录制", 2200);
    } else {
        char path[256] = "";
        if (pmic_csv_start(path, sizeof(path)) == 0) {
            char msg[128];
            snprintf(msg, sizeof(msg), "开始录制 CSV: %.90s", path);
            set_toast(app, msg, 2800);
        } else {
            set_toast(app, "无法创建 logs/*.csv 文件", 2500);
        }
    }
}

/* ---------------- Rendering: Top & Bottom Bars ---------------- */

static void draw_top_bar(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    ui_fill_rect(ren, 0, 0, SCREEN_W, 64, COL_CARD);
    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 0, 63, SCREEN_W, 63);

    int cy = 32;
    int fh_lg = TTF_FontHeight(f->lg);
    ui_draw_text(ren, f->lg, 20, cy - fh_lg / 2, "PowerTuner", COL_TEXT);

    static const char *TABS[TAB_COUNT] = { "总览", "频压", "灯光", "OSD", "USB" };
    int tx = 184;
    ui_draw_text(ren, f->sm, tx, cy - TTF_FontHeight(f->sm) / 2, "L1", COL_SUB);
    tx += 28;
    for (int i = 0; i < TAB_COUNT; i++) {
        int pw = 0;
        SDL_Color bg = (app->tab == i) ? COL_ACCENT : COL_CARD2;
        SDL_Color fg = (app->tab == i) ? COL_TEXT : COL_SUB;
        ui_draw_pill(ren, f->md, tx, cy, 12, TABS[i], bg, fg, &pw);
        tx += pw + 8;
    }
    ui_draw_text(ren, f->sm, tx, cy - TTF_FontHeight(f->sm) / 2, "R1", COL_SUB);

    const PowerTelemetry *t = &app->tel;
    char bat_str[64];
    const char *st_cn = t->discharging ? "放电" : (t->charging ? "充电" : "已满");
    snprintf(bat_str, sizeof(bat_str), "%d%% %s %.2fV",
             t->capacity, st_cn, (float)t->vbat_mv / 1000.0f);
    SDL_Color bcol = t->discharging
        ? (t->capacity <= 15 ? COL_RED : COL_GREEN)
        : COL_AMBER;

    int bw = 0, bh = 0;
    TTF_SizeUTF8(f->sm, bat_str, &bw, &bh);
    int bx = SCREEN_W - 20 - (bw + 24);
    ui_draw_pill(ren, f->sm, bx, cy, 12, bat_str, COL_CARD2, bcol, NULL);

    if (pmic_csv_is_active()) {
        ui_draw_pill(ren, f->sm, bx - 78, cy, 10, "REC", COL_RED, COL_TEXT, NULL);
    }
}

static void draw_footer(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    ui_fill_rect(ren, 0, 720, SCREEN_W, 48, COL_CARD);
    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 0, 720, SCREEN_W, 720);

    int cy = 744;
    int fh = TTF_FontHeight(f->sm);
    if (app->toast[0] && platform_now_ms() < app->toast_until) {
        ui_draw_text(ren, f->sm, 20, cy - fh / 2, app->toast, COL_AMBER);
        return;
    }

    const char *hint = "START 后台   X 基准   Y 录CSV   SELECT 息屏   B 退出";
    if (app->tab == TAB_TUNING) {
        hint = "上下选  左右/A调   X 锁基准   START 后台   B 退出(复原默认)";
    } else if (app->tab == TAB_LED) {
        hint = "上下选  左右/A调 (自动存配置)   X 锁基准   START 后台   B 退出";
    } else if (app->tab == TAB_OSD) {
        hint = "上下选  左右/A调   START 后台   L2 重置   B 退出";
    } else if (app->tab == TAB_USB) {
        hint = "上下选  左右/A调   START 后台   B 退出(复原默认)";
    }
    ui_draw_text(ren, f->sm, 20, cy - fh / 2, hint, COL_SUB);
}

/* ---------------- Tab 0: Overview ---------------- */

static void draw_tab_overview(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    const PowerTelemetry *t = &app->tel;
    char buf[128];

    /* Row 1: 3 KPI Cards (y=78, h=154) */
    ui_draw_card(ren, 20, 78, 316, 154, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->sm, 36, 90, "整机功耗", COL_SUB);
    if (t->ema_power_mw > 1.0f) {
        snprintf(buf, sizeof(buf), "%.2f W", t->ema_power_mw / 1000.0f);
        ui_draw_text(ren, f->xl, 36, 118, buf, COL_CYAN);
        snprintf(buf, sizeof(buf), "%.0f mW  |  %.0f mA", t->ema_power_mw, t->ema_current_ma);
        ui_draw_text(ren, f->sm, 36, 174, buf, COL_TEXT);
    } else {
        ui_draw_text(ren, f->xl, 36, 118, "-- W", COL_SUB);
    }
    if (t->discharging) {
        ui_draw_text(ren, f->sm, 36, 202, "电池供电", COL_GREEN);
    } else {
        snprintf(buf, sizeof(buf), "充电中 (%d mA)", t->ichg_ma);
        ui_draw_text(ren, f->sm, 36, 202, buf, COL_AMBER);
    }

    ui_draw_card(ren, 354, 78, 316, 154, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->sm, 370, 90, t->charging ? "预计充满" : "剩余续航", COL_SUB);
    char tte_s[32], raw_s[32];
    if (t->charging && t->ttf_sec > 0) {
        fmt_duration(t->ttf_sec, tte_s, sizeof(tte_s));
        snprintf(buf, sizeof(buf), "充满 %s", tte_s);
        ui_draw_text(ren, f->xl, 370, 118, buf, COL_AMBER);
    } else {
        fmt_duration((int)t->ema_tte_sec, tte_s, sizeof(tte_s));
        ui_draw_text(ren, f->xl, 370, 118, tte_s, COL_GREEN);
    }
    fmt_duration(t->tte_sec, raw_s, sizeof(raw_s));
    snprintf(buf, sizeof(buf), "硬件 TTE: %s", raw_s);
    ui_draw_text(ren, f->sm, 370, 174, buf, COL_TEXT);
    if (t->slope_valid) {
        char sl_s[32];
        fmt_duration((int)t->slope_tte_sec, sl_s, sizeof(sl_s));
        snprintf(buf, sizeof(buf), "斜率: %s (%.2fW)", sl_s, t->slope_power_mw / 1000.0f);
        ui_draw_text(ren, f->sm, 370, 202, buf, COL_CYAN);
    } else if (t->discharging) {
        snprintf(buf, sizeof(buf), "斜率累计: %ds (-%d%%)", t->slope_elapsed_s, t->slope_drop_pct);
        ui_draw_text(ren, f->sm, 370, 202, buf, COL_SUB);
    } else {
        ui_draw_text(ren, f->sm, 370, 202, "拔线自动校准", COL_SUB);
    }

    ui_draw_card(ren, 688, 78, 316, 154, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->sm, 704, 90, "电压与温度", COL_SUB);
    snprintf(buf, sizeof(buf), "VBAT %.2fV   VSYS %.2fV",
             t->vbat_mv / 1000.0f, t->vsys_mv / 1000.0f);
    ui_draw_text(ren, f->md, 704, 122, buf, COL_TEXT);
    snprintf(buf, sizeof(buf), "VBUS %.2fV   %d mAh",
             t->vbus_mv / 1000.0f, t->charge_full_mah);
    ui_draw_text(ren, f->sm, 704, 158, buf, t->vbus_mv > 4200 ? COL_AMBER : COL_SUB);
    snprintf(buf, sizeof(buf), "电池 %.1fC   CPU %.1fC",
             t->bat_temp_dc / 10.0f, t->cpu_temp_dc / 10.0f);
    ui_draw_text(ren, f->sm, 704, 194, buf,
                 (t->bat_temp_dc >= 450 || t->cpu_temp_dc >= 700) ? COL_RED : COL_TEXT);

    /* Row 2: System/OSD summary & Differential Baseline (y=246, h=128) */
    ui_draw_card(ren, 20, 246, 483, 128, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->sm, 36, 256, "系统状态", COL_SUB);
    snprintf(buf, sizeof(buf), "CPU %dMHz x%d   背光 %d   RGB %d",
             t->cpu_cur_khz / 1000, t->cpu_online_cnt, t->backlight,
             platform_rgb_get_brightness());
    ui_draw_text(ren, f->sm, 36, 286, buf, COL_TEXT);
    if (t->usb_dev_count > 0) {
        const UsbDevInfo *u = &t->usb_devs[0];
        snprintf(buf, sizeof(buf), "USB [%s] %.22s", u->port_label, u->product);
        ui_draw_text(ren, f->sm, 36, 314, buf, COL_CYAN);
    } else {
        ui_draw_text(ren, f->sm, 36, 314, "USB: 未接入", COL_SUB);
    }
    snprintf(buf, sizeof(buf), "OSD: %s (%s)",
             osd_preset_name(app->osd_preset), osd_corner_name(app->osd_corner));
    ui_draw_text(ren, f->sm, 36, 342, buf, COL_GREEN);

    ui_draw_card(ren, 521, 246, 483, 128, COL_CARD,
                 app->base.valid ? COL_CYAN : COL_BORDER);
    ui_draw_text(ren, f->sm, 537, 256, "差分对比 (X 锁基准)", COL_SUB);
    if (app->base.valid && t->ema_power_mw > 1.0f) {
        float dp = t->ema_power_mw - app->base.pwr_mw;
        float di = t->ema_current_ma - app->base.curr_ma;
        int dtte = (int)(t->ema_tte_sec - app->base.tte_sec);
        char dt_s[32];
        fmt_signed_duration(dtte, dt_s, sizeof(dt_s));

        snprintf(buf, sizeof(buf), "基准: %.0f mW [%s]", app->base.pwr_mw, app->base.label);
        ui_draw_text(ren, f->sm, 537, 286, buf, COL_SUB);

        snprintf(buf, sizeof(buf), "差值: %+.0f mW (%+.0f mA)  %s", dp, di, dt_s);
        SDL_Color dc = (dp > 40.0f) ? COL_RED : ((dp < -40.0f) ? COL_GREEN : COL_TEXT);
        ui_draw_text(ren, f->md, 537, 316, buf, dc);

        snprintf(buf, sizeof(buf), "电压差: %+d mV", t->vbat_mv - app->base.vbat_mv);
        ui_draw_text(ren, f->sm, 537, 346, buf, COL_SUB);
    } else {
        ui_draw_text(ren, f->sm, 537, 304, "按 X 锁定当前功耗，用于对比增耗", COL_SUB);
    }

    /* Row 3: Dual-Series Real-time Chart (y=388, h=316) */
    ui_draw_dual_chart(ren, f, 20, 388, 984, 316,
                       app->hist_pwr, app->hist_vbat,
                       app->hist_count, app->hist_head, HIST_CAP);
}

/* ---------------- Tab 1: Dedicated CPU Freq/Voltage/Thermal Tuning ---------------- */

#define TUNING_ITEM_COUNT 6

static void draw_tab_tuning(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    const PowerTelemetry *t = &app->tel;
    char buf[128];

    ui_draw_card(ren, 20, 78, 566, 626, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 36, 94, "CPU 频压调校与温控墙", COL_TEXT);
    ui_draw_text(ren, f->sm, 36, 128, "稳压预设一键切换，也支持单项微调 (退出自动复原)", COL_SUB);

    const char *labels[TUNING_ITEM_COUNT] = {
        "稳压预设",
        "CPU 频率",
        "CPU 降压",
        "CPU 核心",
        "温控墙",
        "CPU 压测"
    };
    char vals[TUNING_ITEM_COUNT][64];

    TunePreset tp = platform_tune_get_preset();
    snprintf(vals[0], sizeof(vals[0]), "%s", platform_tune_preset_name(tp));

    platform_cpu_freq_step_label(platform_cpu_freq_get_step(), vals[1], sizeof(vals[1]));

    int uvs = platform_cpu_uv_get_steps();
    platform_cpu_uv_label(uvs, vals[2], sizeof(vals[2]));

    int cores = platform_cpu_cores_get();
    snprintf(vals[3], sizeof(vals[3]), "%d 核", cores);

    ThermalWallMode tm = platform_thermal_get_mode();
    snprintf(vals[4], sizeof(vals[4]), "%s", platform_thermal_mode_name(tm));

    int st = platform_stress_get_threads();
    if (st == 0) snprintf(vals[5], sizeof(vals[5]), "关");
    else         snprintf(vals[5], sizeof(vals[5]), "%d 线程满载", st);

    int iy = 172;
    for (int i = 0; i < TUNING_ITEM_COUNT; i++) {
        int sel = (app->sel[TAB_TUNING] == i);
        ui_draw_card(ren, 34, iy, 538, 68,
                     sel ? COL_SEL_BG : COL_CARD2,
                     sel ? COL_CYAN : COL_BORDER);
        ui_draw_text(ren, f->md, 50, iy + 20, labels[i], sel ? COL_TEXT : COL_SUB);
        SDL_Color vc = COL_TEXT;
        if (i == 0 && tp != TUNE_PRESET_STOCK) vc = COL_GREEN;
        if (i == 1 && platform_cpu_freq_get_step() > 0) vc = COL_CYAN;
        if (i == 2 && uvs > 0) vc = COL_GREEN;
        if (i == 3 && cores < 4) vc = COL_AMBER;
        if (i == 4 && tm != THERMAL_STOCK) vc = COL_AMBER;
        if (i == 5 && st > 0) vc = COL_RED;
        ui_draw_text_right(ren, f->md, 554, iy + 20, vals[i], vc);
        iy += 82;
    }

    /* Right Top Card: Live CPU/GPU Freq, Voltage & Thermal (x=602, w=402, y=78, h=308) */
    ui_draw_card(ren, 602, 78, 402, 308, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 620, 94, "实时频压与温度", COL_TEXT);

    snprintf(buf, sizeof(buf), "%.1f mV", (float)t->cpu_uv / 1000.0f);
    ui_draw_text(ren, f->xl, 620, 134, buf, uvs > 0 ? COL_GREEN : COL_CYAN);
    snprintf(buf, sizeof(buf), "CPU %d MHz  x%d核  (%s)",
             t->cpu_cur_khz / 1000, t->cpu_online_cnt, t->cpu_gov);
    ui_draw_text(ren, f->sm, 620, 188, buf, COL_TEXT);

    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 620, 224, 986, 224);

    snprintf(buf, sizeof(buf), "GPU %d MHz  负载 %d%%", t->gpu_mhz, t->gpu_util_pct);
    ui_draw_text(ren, f->md, 620, 238, buf, COL_AMBER);
    snprintf(buf, sizeof(buf), "温度: CPU %.1fC   GPU %.1fC",
             t->cpu_temp_dc / 10.0f, t->gpu_temp_dc / 10.0f);
    ui_draw_text(ren, f->sm, 620, 276, buf,
                 t->cpu_temp_dc >= 700 ? COL_RED : COL_TEXT);
    snprintf(buf, sizeof(buf), "温控墙: %dC / %dC  (熔断 90C)",
             t->trip0_c, t->trip1_c);
    ui_draw_text(ren, f->sm, 620, 308, buf,
                 tm != THERMAL_STOCK ? COL_AMBER : COL_SUB);
    ui_draw_text(ren, f->sm, 620, 344, "降压需先锁频，降压底线保护 >=775mV", COL_SUB);

    /* Right Bottom Card: Live Power & Differential (x=602, w=402, y=402, h=302) */
    ui_draw_card(ren, 602, 402, 402, 302, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 620, 418, "降压省电反馈", COL_TEXT);

    snprintf(buf, sizeof(buf), "%.2f W", t->ema_power_mw / 1000.0f);
    ui_draw_text(ren, f->xl, 620, 458, buf, COL_CYAN);
    snprintf(buf, sizeof(buf), "%.0f mA  |  VBAT %.2fV", t->ema_current_ma, t->vbat_mv / 1000.0f);
    ui_draw_text(ren, f->sm, 620, 512, buf, COL_TEXT);

    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 620, 548, 986, 548);

    if (app->base.valid) {
        float dp = t->ema_power_mw - app->base.pwr_mw;
        float di = t->ema_current_ma - app->base.curr_ma;
        snprintf(buf, sizeof(buf), "基准 %.0f mW", app->base.pwr_mw);
        ui_draw_text(ren, f->sm, 620, 562, buf, COL_SUB);
        snprintf(buf, sizeof(buf), "%+.0f mW (%+.0f mA)", dp, di);
        ui_draw_text(ren, f->md, 620, 596, buf, dp > 40 ? COL_RED : (dp < -40 ? COL_GREEN : COL_TEXT));
        char dt_s[32];
        fmt_signed_duration((int)(t->ema_tte_sec - app->base.tte_sec), dt_s, sizeof(dt_s));
        snprintf(buf, sizeof(buf), "续航变化: %s", dt_s);
        ui_draw_text(ren, f->sm, 620, 636, buf, COL_AMBER);
    } else {
        ui_draw_text(ren, f->sm, 620, 574, "按 X 锁定当前功耗作为基准", COL_TEXT);
        ui_draw_text(ren, f->sm, 620, 608, "可开启压测边烤机边直读降压省电", COL_SUB);
    }
}

/* ---------------- Tab 2: Dedicated All-LED Marquee Test & Battery LED ---------------- */

#define LED_ITEM_COUNT 8

static void draw_led_dot(SDL_Renderer *ren, const UiFonts *f,
                         int x, int y, int w, int h,
                         uint8_t r, uint8_t g, uint8_t b,
                         int active_focus, const char *lbl) {
    int is_lit = (r > 4 || g > 4 || b > 4);
    SDL_Color fill = is_lit ? (SDL_Color){ r, g, b, 255 } : (SDL_Color){ 24, 30, 40, 255 };
    SDL_Color bd   = active_focus ? COL_TEXT : (is_lit ? COL_CYAN : COL_BORDER);
    ui_fill_rect(ren, x, y, w, h, fill);
    ui_draw_rect(ren, x, y, w, h, bd);
    if (active_focus) {
        ui_draw_rect(ren, x - 1, y - 1, w + 2, h + 2, COL_TEXT);
    }
    if (lbl && lbl[0]) {
        int luma = ((int)r * 299 + (int)g * 587 + (int)b * 114) / 1000;
        SDL_Color tc = (is_lit && luma > 135) ? (SDL_Color){ 12, 16, 22, 255 } : COL_TEXT;
        ui_draw_text_centered(ren, f->sm, x + w / 2, y + h / 2, lbl, tc);
    }
}

static void draw_tab_led(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    const PowerTelemetry *t = &app->tel;
    RgbLiveState st;
    platform_rgb_get_live_state(&st);
    char buf[128];

    /* Left Card: 8 LED Controls (x=20, w=540, y=78, h=626) */
    ui_draw_card(ren, 20, 78, 540, 626, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 36, 90, "全 LED 跑马测试与电量灯控", COL_TEXT);
    ui_draw_text(ren, f->sm, 36, 124, "偏好自动存 led_config.ini (退出硬件复原)", COL_SUB);

    const char *labels[LED_ITEM_COUNT] = {
        "RGB 模式",
        "RGB 亮度",
        "低电自动熄灭",
        "充电呼吸提示",
        "后台灯控礼让",
        "跑马灯速度",
        "跑马联动电源灯",
        "电源键红绿灯"
    };
    char vals[LED_ITEM_COUNT][64];

    RgbTestMode rm = platform_rgb_get_mode();
    snprintf(vals[0], sizeof(vals[0]), "%s", platform_rgb_mode_name(rm));

    int rgb_br = platform_rgb_get_brightness();
    snprintf(vals[1], sizeof(vals[1]), "%d (%d%%)", rgb_br, (rgb_br * 100 + 127) / 255);

    int cutoff = platform_rgb_get_bat_cutoff();
    if (cutoff <= 0) snprintf(vals[2], sizeof(vals[2]), "关");
    else             snprintf(vals[2], sizeof(vals[2]), "<= %d%%", cutoff);

    int chg_br = platform_rgb_get_charge_breath();
    snprintf(vals[3], sizeof(vals[3]), "%s", chg_br ? "开" : "关");

    int bg_y = platform_rgb_get_bg_yield();
    snprintf(vals[4], sizeof(vals[4]), "%s", bg_y ? "自动礼让" : "强制接管");

    RgbAnimSpeed spd = platform_rgb_get_speed();
    snprintf(vals[5], sizeof(vals[5]), "%s", platform_rgb_speed_name(spd));

    int psync = platform_rgb_get_pwrled_sync();
    snprintf(vals[6], sizeof(vals[6]), "%s", psync ? "开" : "关");

    ChgLedMode lm = pmic_get_chgled_mode();
    snprintf(vals[7], sizeof(vals[7]), "%s", pmic_chgled_mode_name(lm));

    int iy = 158;
    for (int i = 0; i < LED_ITEM_COUNT; i++) {
        int sel = (app->sel[TAB_LED] == i);
        ui_draw_card(ren, 34, iy, 512, 56,
                     sel ? COL_SEL_BG : COL_CARD2,
                     sel ? COL_CYAN : COL_BORDER);
        ui_draw_text(ren, f->md, 48, iy + 15, labels[i], sel ? COL_TEXT : COL_SUB);
        SDL_Color vc = COL_TEXT;
        if (i == 0) {
            if (rm == RGB_MODE_OFF) vc = COL_SUB;
            else if (platform_rgb_is_test_mode(rm)) vc = COL_CYAN;
            else if (rm == RGB_MODE_BAT_SOLID || rm == RGB_MODE_BAT_BAR) vc = COL_GREEN;
        } else if (i == 1) {
            vc = (rgb_br == 0) ? COL_SUB : COL_AMBER;
        } else if (i == 2) {
            vc = (cutoff > 0) ? (st.cutoff_active ? COL_RED : COL_AMBER) : COL_SUB;
        } else if (i == 3) {
            vc = chg_br ? COL_GREEN : COL_SUB;
        } else if (i == 4) {
            vc = bg_y ? COL_GREEN : COL_AMBER;
        } else if (i == 5) {
            vc = COL_CYAN;
        } else if (i == 6) {
            vc = psync ? COL_GREEN : COL_SUB;
        } else if (i == 7) {
            vc = (lm == CHGLED_RED) ? COL_RED
               : ((lm == CHGLED_GREEN) ? COL_GREEN
               : ((lm == CHGLED_AUTO) ? COL_TEXT : COL_CYAN));
        }
        ui_draw_text_right(ren, f->md, 532, iy + 15, vals[i], vc);
        iy += 65;
    }

    /* Right Top Card: Live 14-RGB + Power-Key LED Map (x=576, w=428, y=78, h=340) */
    ui_draw_card(ren, 576, 78, 428, 340, COL_CARD,
                 st.cutoff_active ? COL_RED : (platform_rgb_is_test_mode(rm) ? COL_CYAN : COL_BORDER));
    ui_draw_text(ren, f->md, 594, 90, "全 LED 实时示意图 (14 RGB + 电源灯)", COL_TEXT);

    /* Trimui Brick chassis schematic (x=594, y=126, w=392, h=202) */
    ui_draw_card(ren, 594, 126, 392, 202, COL_BG, COL_BORDER);

    /* Top bar: 8 physical LEDs #0..#7 */
    for (int i = 0; i < 8; i++) {
        char num[4];
        snprintf(num, sizeof(num), "%d", i + 1);
        int lx = 618 + i * 44;
        draw_led_dot(ren, f, lx, 138, 36, 26,
                     st.r[i], st.g[i], st.b[i], (st.chaser_step == i), num);
    }

    /* Left shoulders: L1 (#10), L2 (#11) */
    draw_led_dot(ren, f, 608, 182, 54, 28,
                 st.r[10], st.g[10], st.b[10], (st.chaser_step == 10), "L1");
    draw_led_dot(ren, f, 608, 222, 54, 28,
                 st.r[11], st.g[11], st.b[11], (st.chaser_step == 11), "L2");

    /* Right shoulders: R1 (#12), R2 (#13) */
    draw_led_dot(ren, f, 918, 182, 54, 28,
                 st.r[12], st.g[12], st.b[12], (st.chaser_step == 12), "R1");
    draw_led_dot(ren, f, 918, 222, 54, 28,
                 st.r[13], st.g[13], st.b[13], (st.chaser_step == 13), "R2");

    /* Inner screen mock */
    ui_draw_card(ren, 678, 180, 224, 90, COL_CARD2, COL_BORDER);
    ui_draw_text_centered(ren, f->sm, 790, 212, "Trimui Brick", COL_TEXT);
    ui_draw_text_centered(ren, f->sm, 790, 242,
                          st.cutoff_active ? "低电熄灭中"
                          : (st.hw_enabled ? platform_rgb_mode_name(rm) : "已关闭"),
                          st.cutoff_active ? COL_RED : (st.hw_enabled ? COL_CYAN : COL_SUB));

    /* Front Fn keys: F1 (#9) left, F2 (#8) right */
    draw_led_dot(ren, f, 718, 284, 58, 28,
                 st.r[9], st.g[9], st.b[9], (st.chaser_step == 9), "F1");
    draw_led_dot(ren, f, 804, 284, 58, 28,
                 st.r[8], st.g[8], st.b[8], (st.chaser_step == 8), "F2");

    /* Side Power-Key Dual-Color LED indicator */
    uint8_t pr = 0, pg = 0, pb = 0;
    if (st.pwr_led_has_5v) {
        if (st.pwr_led_override == 1) {
            pg = 230;
        } else if (st.pwr_led_override == 2) {
            pr = 245;
        } else if (st.pwr_led_override == 3) {
            if (((platform_now_ms() / 400u) & 1u) == 0) { pr = 245; }
            else                                        { pg = 230; }
        } else if (lm == CHGLED_GREEN) {
            pg = 230;
        } else if (lm == CHGLED_RED) {
            pr = 245;
        } else if (lm == CHGLED_BLINK_1HZ || lm == CHGLED_BLINK_4HZ || lm == CHGLED_BREATH) {
            if (((platform_now_ms() / 450u) & 1u) == 0) { pr = 245; }
            else                                        { pg = 230; }
        } else {
            /* Auto 0x00: charging red, full/OTG green */
            if (t->charging && t->capacity < 100) pr = 245;
            else                                  pg = 230;
        }
    }
    int pwr_focus = (st.chaser_step == 14 || st.chaser_step == 15);
    draw_led_dot(ren, f, 912, 278, 64, 34, pr, pg, pb, pwr_focus, "PWR");

    /* Status & 5V info below schematic */
    SDL_Color st_col = st.cutoff_active ? COL_RED
                     : (st.yielded_to_ext ? COL_AMBER
                     : (platform_rgb_is_test_mode(rm) ? COL_CYAN : COL_GREEN));
    ui_draw_text(ren, f->sm, 594, 342, st.status_text, st_col);
    ui_draw_text(ren, f->sm, 594, 376,
                 st.pwr_led_has_5v
                 ? "电源键灯: 5V 供电正常 (可联动测试)"
                 : "电源键灯: 断 5V 熄灭 (插电或开OTG可测)",
                 st.pwr_led_has_5v ? COL_GREEN : COL_SUB);

    /* Right Bottom Card: Battery Color Legend + Cutoff Marker & Live Power (x=576, w=428, y=434, h=270) */
    ui_draw_card(ren, 576, 434, 428, 270, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->md, 594, 446, "电量变色色带 & 熄灭阈值", COL_TEXT);

    int gx = 594, gy = 488, gw = 392, gh = 26;
    for (int s = 0; s < 49; s++) {
        int pct = (s * 100 + 24) / 48;
        uint8_t cr = 0, cg = 0, cb = 0;
        platform_rgb_battery_color(pct, &cr, &cg, &cb);
        ui_fill_rect(ren, gx + s * 8, gy, 8, gh, (SDL_Color){ cr, cg, cb, 255 });
    }
    ui_draw_rect(ren, gx, gy, gw, gh, COL_BORDER);

    /* Cutoff threshold marker */
    if (cutoff > 0) {
        int cx = gx + (gw * cutoff) / 100;
        ui_fill_rect(ren, cx - 1, gy - 6, 3, gh + 12, COL_RED);
    }
    /* Current battery percentage marker */
    int cap_clamped = t->capacity < 0 ? 0 : (t->capacity > 100 ? 100 : t->capacity);
    int bx = gx + (gw * cap_clamped) / 100;
    ui_fill_rect(ren, bx - 2, gy - 8, 4, gh + 16, COL_TEXT);

    snprintf(buf, sizeof(buf), "0%%   当前 %d%%   %s   100%%",
             cap_clamped, cutoff > 0 ? "红线:熄灭点" : "熄灭:关");
    ui_draw_text(ren, f->sm, 594, 526, buf, COL_SUB);

    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 594, 564, 986, 564);

    snprintf(buf, sizeof(buf), "实时功耗 %.2f W (%.0f mA)",
             t->ema_power_mw / 1000.0f, t->ema_current_ma);
    ui_draw_text(ren, f->md, 594, 578, buf, COL_CYAN);

    if (app->base.valid) {
        float dp = t->ema_power_mw - app->base.pwr_mw;
        float di = t->ema_current_ma - app->base.curr_ma;
        snprintf(buf, sizeof(buf), "差值: %+.0f mW (%+.0f mA)", dp, di);
        ui_draw_text(ren, f->sm, 594, 616, buf,
                     dp > 40 ? COL_RED : (dp < -40 ? COL_GREEN : COL_TEXT));
    } else {
        ui_draw_text(ren, f->sm, 594, 616, "按 X 锁基准，可直读开灯/跑马/灭灯耗电差", COL_SUB);
    }
    ui_draw_text(ren, f->sm, 594, 656,
                 "后台自动礼让外部灯控，覆盖桌面与默认灯效", COL_SUB);
}

/* ---------------- Tab 3: Backlight & OSD Presets ---------------- */

#define OSD_ITEM_COUNT 5

static void draw_tab_osd(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    const PowerTelemetry *t = &app->tel;
    char buf[128];

    ui_draw_card(ren, 20, 78, 566, 626, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 36, 94, "背光与悬浮 OSD", COL_TEXT);
    ui_draw_text(ren, f->sm, 36, 128, "RGB 与电源键灯效已独立至「灯光」标签页", COL_SUB);

    const char *labels[OSD_ITEM_COUNT] = {
        "屏幕背光",
        "悬浮 OSD",
        "OSD 预设",
        "OSD 透明",
        "OSD 位置"
    };
    char vals[OSD_ITEM_COUNT][64];

    int bl = platform_get_target_brightness();
    snprintf(vals[0], sizeof(vals[0]), "%d (%d%%)", bl, (bl * 100 + 127) / 255);

    snprintf(vals[1], sizeof(vals[1]), "%s", app->osd_enabled ? "开" : "关");
    snprintf(vals[2], sizeof(vals[2]), "%s", osd_preset_name(app->osd_preset));
    snprintf(vals[3], sizeof(vals[3]), "%s", osd_alpha_name(app->osd_alpha));
    snprintf(vals[4], sizeof(vals[4]), "%s", osd_corner_name(app->osd_corner));

    int iy = 176;
    for (int i = 0; i < OSD_ITEM_COUNT; i++) {
        int sel = (app->sel[TAB_OSD] == i);
        ui_draw_card(ren, 34, iy, 538, 76,
                     sel ? COL_SEL_BG : COL_CARD2,
                     sel ? COL_CYAN : COL_BORDER);
        ui_draw_text(ren, f->md, 50, iy + 24, labels[i], sel ? COL_TEXT : COL_SUB);
        SDL_Color vc = COL_TEXT;
        if (i == 1) vc = app->osd_enabled ? COL_GREEN : COL_SUB;
        if (i >= 2) vc = COL_GREEN;
        ui_draw_text_right(ren, f->md, 554, iy + 24, vals[i], vc);
        iy += 96;
    }

    /* Right Top Card: Live Power (x=602, w=402, y=78, h=284) */
    ui_draw_card(ren, 602, 78, 402, 284, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 620, 92, "实时功耗", COL_TEXT);

    snprintf(buf, sizeof(buf), "%.2f W", t->ema_power_mw / 1000.0f);
    ui_draw_text(ren, f->xl, 620, 132, buf, COL_CYAN);
    snprintf(buf, sizeof(buf), "%.0f mA  |  %.2f V", t->ema_current_ma, t->vbat_mv / 1000.0f);
    ui_draw_text(ren, f->sm, 620, 184, buf, COL_TEXT);
    snprintf(buf, sizeof(buf), "CPU %dMHz x%d  %.0fmV",
             t->cpu_cur_khz / 1000, t->cpu_online_cnt, (float)t->cpu_uv / 1000.0f);
    ui_draw_text(ren, f->sm, 620, 214, buf, COL_SUB);

    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 620, 246, 986, 246);

    if (app->base.valid) {
        float dp = t->ema_power_mw - app->base.pwr_mw;
        float di = t->ema_current_ma - app->base.curr_ma;
        snprintf(buf, sizeof(buf), "基准 %.0f mW", app->base.pwr_mw);
        ui_draw_text(ren, f->sm, 620, 258, buf, COL_SUB);
        snprintf(buf, sizeof(buf), "%+.0f mW (%+.0f mA)", dp, di);
        ui_draw_text(ren, f->md, 620, 290, buf, dp > 40 ? COL_RED : (dp < -40 ? COL_GREEN : COL_TEXT));
        char dt_s[32];
        fmt_signed_duration((int)(t->ema_tte_sec - app->base.tte_sec), dt_s, sizeof(dt_s));
        snprintf(buf, sizeof(buf), "续航 %s", dt_s);
        ui_draw_text(ren, f->sm, 620, 326, buf, COL_AMBER);
    } else {
        ui_draw_text(ren, f->sm, 620, 274, "按 X 锁基准对比增耗", COL_SUB);
        ui_draw_text(ren, f->sm, 620, 306, "按 Y 录 CSV   按 L2 清空", COL_SUB);
    }

    /* Right Bottom Card: Background Hotkey (x=602, w=402, y=378, h=326) */
    ui_draw_card(ren, 602, 378, 402, 326, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 620, 392, "后台悬浮菜单", COL_TEXT);

    ui_draw_text(ren, f->xl, 620, 444, "MENU + START", COL_CYAN);
    ui_draw_text(ren, f->md, 620, 498, "游戏 / 桌面随时呼出", COL_GREEN);
    ui_draw_text(ren, f->sm, 620, 536, "统一调节 OSD / 频压 / 灯光 / OTG", COL_SUB);

    SDL_SetRenderDrawColor(ren, COL_BORDER.r, COL_BORDER.g, COL_BORDER.b, 255);
    SDL_RenderDrawLine(ren, 620, 580, 986, 580);

    snprintf(buf, sizeof(buf), "OSD 预设: %s", osd_preset_name(app->osd_preset));
    ui_draw_text(ren, f->sm, 620, 600, buf, COL_TEXT);
    snprintf(buf, sizeof(buf), "OSD 位置: %s  (%s)",
             osd_corner_name(app->osd_corner), osd_alpha_name(app->osd_alpha));
    ui_draw_text(ren, f->sm, 620, 632, buf, COL_SUB);
    snprintf(buf, sizeof(buf), "CSV 录制: %s (Y)", pmic_csv_is_active() ? "进行中" : "关闭");
    ui_draw_text(ren, f->sm, 620, 664, buf, pmic_csv_is_active() ? COL_RED : COL_SUB);
}

/* ---------------- Tab 2: USB OTG / DAC Power ---------------- */

#define USB_ITEM_COUNT 5

static void draw_tab_usb(SDL_Renderer *ren, const UiFonts *f, const AppState *app) {
    const PowerTelemetry *t = &app->tel;
    char buf[160];

    int boost_bit = (t->reg_19 & 0x10u) ? 1 : 0;
    int drv_bit   = (t->reg_13 & 0x01u) ? 1 : 0;
    int otg_boost_on = (boost_bit && drv_bit) || (t->usbc0_vmid_en && t->usbc0_drivevbus_en);
    int is_host_role = (strcmp(t->usbc0_role, "usb_host") == 0);

    ui_draw_card(ren, 20, 78, 483, 186, COL_CARD, otg_boost_on ? COL_GREEN : COL_BORDER);
    ui_draw_text(ren, f->lg, 36, 92, "底部 USB-C (OTG)", COL_CYAN);
    snprintf(buf, sizeof(buf), "模式: %s", is_host_role ? "HOST 5V 输出" : "Device 充电");
    ui_draw_text(ren, f->md, 36, 132, buf, is_host_role ? COL_GREEN : COL_AMBER);
    snprintf(buf, sizeof(buf), "升压: Boost %s   DRV %s",
             boost_bit ? "开" : "关", drv_bit ? "开" : "关");
    ui_draw_text(ren, f->sm, 36, 172, buf, otg_boost_on ? COL_GREEN : COL_SUB);
    int lim_ma = pmic_otg_limit_ma(t->reg_1e);
    snprintf(buf, sizeof(buf), "限流: %d mA (0x%02X)   电源灯: 0x%02X",
             lim_ma, t->reg_1e, t->reg_70);
    ui_draw_text(ren, f->sm, 36, 206, buf, COL_TEXT);

    ui_draw_card(ren, 521, 78, 483, 186, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->lg, 537, 92, "顶部 USB-C (HOST)", COL_AMBER);
    snprintf(buf, sizeof(buf), "5V 供电: %s", t->usb1_vbus_en ? "已开启" : "已关闭");
    ui_draw_text(ren, f->md, 537, 132, buf, t->usb1_vbus_en ? COL_GREEN : COL_RED);
    ui_draw_text(ren, f->sm, 537, 172, "独立 5V 电路 (500 mA，不受限流控制)", COL_SUB);
    ui_draw_text(ren, f->sm, 537, 206, "日常小尾巴推荐直插顶部口", COL_TEXT);

    ui_draw_card(ren, 20, 280, 984, 152, COL_CARD, COL_BORDER);
    snprintf(buf, sizeof(buf), "USB 外设 (%d)", t->usb_dev_count);
    ui_draw_text(ren, f->md, 36, 294, buf, COL_TEXT);
    if (t->usb_dev_count == 0) {
        ui_draw_text(ren, f->sm, 36, 340, "未接入外设", COL_SUB);
    } else {
        int dy = 334;
        for (int i = 0; i < t->usb_dev_count && i < 2; i++) {
            const UsbDevInfo *u = &t->usb_devs[i];
            snprintf(buf, sizeof(buf), "[%s] %s  (%sMbps  声明%dmA)%s",
                     u->port_label, u->product, u->speed,
                     u->max_power_ma, u->is_audio ? "  [音频]" : "");
            ui_draw_text(ren, f->sm, 36, dy, buf, COL_CYAN);
            dy += 34;
        }
    }
    ui_draw_text(ren, f->sm, 36, 400, "注: 100mA 为设备静态声明，实耗请看总览差分", COL_SUB);

    ui_draw_card(ren, 20, 448, 984, 256, COL_CARD, COL_BORDER);
    ui_draw_text(ren, f->md, 36, 460, "OTG / 电源键双色灯控制 (退出自动复原)", COL_TEXT);

    const char *items[USB_ITEM_COUNT] = {
        "底部 OTG 5V 开关 (请先拔充电线)",
        "电源键红绿灯 (需有5V供电，断5V熄灭)",
        "底部限流 500 mA (默认)",
        "底部限流 900 mA (推荐)",
        "底部限流 1500 mA (上限)"
    };
    int cur_bits = (int)(t->reg_1e & 0x03u);
    ChgLedMode led_m = pmic_get_chgled_mode();
    int iy = 498;
    for (int i = 0; i < USB_ITEM_COUNT; i++) {
        int sel = (app->sel[TAB_USB] == i);
        ui_draw_card(ren, 36, iy, 952, 36,
                     sel ? COL_SEL_BG : COL_CARD2,
                     sel ? COL_CYAN : COL_BORDER);
        ui_draw_text(ren, f->sm, 52, iy + 6, items[i], sel ? COL_TEXT : COL_SUB);
        if (i == 0) {
            ui_draw_text_right(ren, f->sm, 970, iy + 6,
                               otg_boost_on ? "HOST 5V 开" : "Device 充电",
                               otg_boost_on ? COL_GREEN : COL_AMBER);
        } else if (i == 1) {
            SDL_Color lc = (led_m == CHGLED_RED) ? COL_RED
                         : ((led_m == CHGLED_GREEN) ? COL_GREEN
                         : ((led_m == CHGLED_AUTO) ? COL_TEXT : COL_CYAN));
            ui_draw_text_right(ren, f->sm, 970, iy + 6, pmic_chgled_mode_name(led_m), lc);
        } else {
            if (cur_bits == (i - 2)) {
                ui_draw_text_right(ren, f->sm, 970, iy + 6, "生效中", COL_GREEN);
            }
        }
        iy += 40;
    }
}

/* ---------------- Foreground Action Handling ---------------- */

static void switch_to_background(AppState *app) {
    app->in_fg = 0;
}

static void adjust_tuning_item(AppState *app, int delta) {
    int idx = app->sel[TAB_TUNING];
    if (idx == 0) {
        int cur = (int)platform_tune_get_preset();
        if (cur >= TUNE_PRESET_COUNT) cur = 0;
        int next = (cur + delta + TUNE_PRESET_COUNT) % TUNE_PRESET_COUNT;
        platform_tune_apply_preset((TunePreset)next);
        char msg[112];
        snprintf(msg, sizeof(msg), "已应用稳压预设: %s", platform_tune_preset_name((TunePreset)next));
        set_toast(app, msg, 2000);
    } else if (idx == 1) {
        int nsteps = platform_cpu_freq_step_count();
        int cur = platform_cpu_freq_get_step();
        int next = (cur + delta + nsteps) % nsteps;
        platform_cpu_freq_set_step(next);
        char lbl[64], msg[112];
        platform_cpu_freq_step_label(next, lbl, sizeof(lbl));
        snprintf(msg, sizeof(msg), "CPU 频率: %s", lbl);
        set_toast(app, msg, 1600);
    } else if (idx == 2) {
        int maxs = platform_cpu_uv_max_steps();
        int cur = platform_cpu_uv_get_steps();
        int next = cur + delta;
        if (next < 0) next = 0;
        if (next > maxs) next = maxs;
        int rc = platform_cpu_uv_set_steps(next);
        if (rc == 0) {
            char lbl[48], msg[112];
            platform_cpu_uv_label(platform_cpu_uv_get_steps(), lbl, sizeof(lbl));
            snprintf(msg, sizeof(msg), "CPU 降压偏移: %s", lbl);
            set_toast(app, msg, 1600);
        } else if (rc == -2) {
            set_toast(app, "请先选择固定 CPU 频率或稳压预设再降压", 2200);
        } else {
            set_toast(app, "写入 tcs4838 电压寄存器失败", 2000);
        }
    } else if (idx == 3) {
        int cur = platform_cpu_cores_get();
        int next = cur + delta;
        if (next < 1) next = 4;
        if (next > 4) next = 1;
        platform_cpu_cores_set(next);
        char msg[64];
        snprintf(msg, sizeof(msg), "CPU 核心: %d 核", next);
        set_toast(app, msg, 1500);
    } else if (idx == 4) {
        int next = ((int)platform_thermal_get_mode() + delta + THERMAL_MODE_COUNT) % THERMAL_MODE_COUNT;
        platform_thermal_set_mode((ThermalWallMode)next);
        char msg[96];
        snprintf(msg, sizeof(msg), "温控墙: %s (90C 熔断不变)", platform_thermal_mode_name((ThermalWallMode)next));
        set_toast(app, msg, 1800);
    } else if (idx == 5) {
        int cur = platform_stress_get_threads();
        int next = (cur + delta + 5) % 5;
        platform_stress_set_threads(next);
        char msg[64];
        snprintf(msg, sizeof(msg), "CPU 压测: %d 线程", next);
        set_toast(app, msg, 1400);
    }
    app->dirty = 1;
}

static int cycle_cutoff_preset(int cur_pct, int delta) {
    static const int PRESETS[6] = { 0, 10, 15, 20, 30, 50 };
    int pos = 0;
    for (int i = 0; i < 6; i++) {
        if (cur_pct <= PRESETS[i]) { pos = i; break; }
        pos = i;
    }
    pos = (pos + delta + 6) % 6;
    return PRESETS[pos];
}

static void adjust_led_item(AppState *app, int delta) {
    static const int RGB_STEPS[8] = { 0, 16, 32, 64, 96, 128, 192, 255 };
    int idx = app->sel[TAB_LED];
    int save_cfg = 0;

    if (idx == 0) {
        int m = ((int)platform_rgb_get_mode() + delta + RGB_MODE_COUNT) % RGB_MODE_COUNT;
        platform_rgb_set_mode((RgbTestMode)m);
        if (!platform_rgb_is_test_mode((RgbTestMode)m)) save_cfg = 1;
        char msg[112];
        snprintf(msg, sizeof(msg), "RGB 模式: %s%s",
                 platform_rgb_mode_name((RgbTestMode)m),
                 platform_rgb_is_test_mode((RgbTestMode)m) ? " (测试模式不覆盖默认)" : "");
        set_toast(app, msg, 1800);
    } else if (idx == 1) {
        int cur = platform_rgb_get_brightness();
        int pos = 0;
        for (int i = 0; i < 8; i++) {
            if (cur <= RGB_STEPS[i]) { pos = i; break; }
            pos = i;
        }
        pos += delta;
        if (pos < 0) pos = 0;
        if (pos > 7) pos = 7;
        platform_rgb_set_brightness(RGB_STEPS[pos]);
        save_cfg = 1;
        char msg[64];
        snprintf(msg, sizeof(msg), "RGB 亮度: %d", RGB_STEPS[pos]);
        set_toast(app, msg, 1300);
    } else if (idx == 2) {
        int next = cycle_cutoff_preset(platform_rgb_get_bat_cutoff(), delta);
        platform_rgb_set_bat_cutoff(next);
        save_cfg = 1;
        char msg[96];
        if (next <= 0) snprintf(msg, sizeof(msg), "低电自动熄灭 LED: 关闭");
        else           snprintf(msg, sizeof(msg), "低电自动熄灭 LED: <= %d%% (放电熄灭，充电恢复)", next);
        set_toast(app, msg, 2000);
    } else if (idx == 3) {
        int next = !platform_rgb_get_charge_breath();
        platform_rgb_set_charge_breath(next);
        save_cfg = 1;
        set_toast(app, next ? "电量模式充电呼吸提示: 开" : "电量模式充电呼吸提示: 关", 1500);
    } else if (idx == 4) {
        int next = !platform_rgb_get_bg_yield();
        platform_rgb_set_bg_yield(next);
        save_cfg = 1;
        set_toast(app, next
                  ? "后台灯控: 自动礼让外部覆写 (覆盖桌面/默认)"
                  : "后台灯控: 强制接管 (忽略外部覆写)", 2000);
    } else if (idx == 5) {
        int next = ((int)platform_rgb_get_speed() + delta + RGB_SPEED_COUNT) % RGB_SPEED_COUNT;
        platform_rgb_set_speed((RgbAnimSpeed)next);
        save_cfg = 1;
        char msg[64];
        snprintf(msg, sizeof(msg), "跑马灯速度: %s", platform_rgb_speed_name((RgbAnimSpeed)next));
        set_toast(app, msg, 1400);
    } else if (idx == 6) {
        int next = !platform_rgb_get_pwrled_sync();
        platform_rgb_set_pwrled_sync(next);
        save_cfg = 1;
        set_toast(app, next ? "跑马/巡检联动电源键灯: 开 (需5V)" : "跑马/巡检联动电源键灯: 关", 1800);
    } else if (idx == 7) {
        int next = ((int)pmic_get_chgled_mode() + delta + CHGLED_COUNT) % CHGLED_COUNT;
        if (pmic_set_chgled((ChgLedMode)next) == 0) {
            pmic_read_reg(AXP2202_REG_CHGLED, &app->tel.reg_70);
            char msg[96];
            snprintf(msg, sizeof(msg), "电源键红绿灯: %s", pmic_chgled_mode_name((ChgLedMode)next));
            set_toast(app, msg, 1800);
        } else {
            set_toast(app, "写入 REG 0x70 失败", 1800);
        }
    }

    if (save_cfg) {
        platform_rgb_config_save(NULL);
    }
    app->dirty = 1;
}

static void adjust_osd_item(AppState *app, int delta) {
    static const int BL_STEPS[8] = { 2, 16, 32, 64, 96, 128, 192, 255 };
    int idx = app->sel[TAB_OSD];

    if (idx == 0) {
        int cur = platform_get_target_brightness();
        int pos = 5;
        for (int i = 0; i < 8; i++) {
            if (cur <= BL_STEPS[i]) { pos = i; break; }
            pos = i;
        }
        pos += delta;
        if (pos < 0) pos = 0;
        if (pos > 7) pos = 7;
        platform_set_user_brightness(BL_STEPS[pos]);
        app->tel.backlight = BL_STEPS[pos];
        char msg[64];
        snprintf(msg, sizeof(msg), "屏幕背光: %d", BL_STEPS[pos]);
        set_toast(app, msg, 1300);
    } else if (idx == 1) {
        app->osd_enabled = !app->osd_enabled;
        set_toast(app, app->osd_enabled ? "悬浮 OSD: 开" : "悬浮 OSD: 关", 1500);
    } else if (idx == 2) {
        app->osd_preset = (OsdPreset)(((int)app->osd_preset + delta + OSD_PRESET_COUNT) % OSD_PRESET_COUNT);
        char msg[96];
        snprintf(msg, sizeof(msg), "OSD 预设: %s", osd_preset_name(app->osd_preset));
        set_toast(app, msg, 1600);
    } else if (idx == 3) {
        app->osd_alpha = (OsdAlphaLevel)(((int)app->osd_alpha + delta + OSD_ALPHA_COUNT) % OSD_ALPHA_COUNT);
        char msg[96];
        snprintf(msg, sizeof(msg), "OSD 透明: %s", osd_alpha_name(app->osd_alpha));
        set_toast(app, msg, 1500);
    } else if (idx == 4) {
        app->osd_corner = (OsdCorner)(((int)app->osd_corner + delta + OSD_CORNER_COUNT) % OSD_CORNER_COUNT);
        char msg[96];
        snprintf(msg, sizeof(msg), "OSD 位置: %s", osd_corner_name(app->osd_corner));
        set_toast(app, msg, 1500);
    }
    app->dirty = 1;
}

static void handle_fg_button(AppState *app, SDL_Renderer *ren, int btn) {
    if (platform_is_screen_off()) {
        platform_screen_wake();
        app->dirty = 1;
        set_toast(app, "已唤醒屏幕，可在总览曲线查看息屏功耗凹槽", 2500);
        return;
    }

    switch (btn) {
    case BT_L1:
        app->tab = (app->tab + TAB_COUNT - 1) % TAB_COUNT;
        app->dirty = 1;
        break;
    case BT_R1:
        app->tab = (app->tab + 1) % TAB_COUNT;
        app->dirty = 1;
        break;
    case BT_SELECT:
        platform_screen_off(ren);
        break;
    case BT_START:
        switch_to_background(app);
        break;
    case BT_B:
    case BT_MENU:
        app->running = 0;
        app->in_fg = 0;
        break;
    case BT_X:
        capture_baseline(app);
        break;
    case BT_Y:
        toggle_csv_logging(app);
        break;
    case BT_L2:
        app->base.valid = 0;
        pmic_sampler_reset_history();
        set_toast(app, "已清空历史曲线、基准与斜率统计", 2000);
        break;
    case BT_UP:
    case BT_DOWN: {
        int step = (btn == BT_DOWN) ? 1 : -1;
        int lim = 0;
        if (app->tab == TAB_TUNING) lim = TUNING_ITEM_COUNT;
        if (app->tab == TAB_LED)    lim = LED_ITEM_COUNT;
        if (app->tab == TAB_OSD)    lim = OSD_ITEM_COUNT;
        if (app->tab == TAB_USB)    lim = USB_ITEM_COUNT;
        if (lim > 0) {
            app->sel[app->tab] = (app->sel[app->tab] + step + lim) % lim;
            app->dirty = 1;
        }
        break;
    }
    case BT_LEFT:
    case BT_RIGHT: {
        int delta = (btn == BT_RIGHT) ? 1 : -1;
        if (app->tab == TAB_TUNING) {
            adjust_tuning_item(app, delta);
        } else if (app->tab == TAB_LED) {
            adjust_led_item(app, delta);
        } else if (app->tab == TAB_OSD) {
            adjust_osd_item(app, delta);
        } else if (app->tab == TAB_USB && app->sel[TAB_USB] == 1) {
            int next = ((int)pmic_get_chgled_mode() + delta + CHGLED_COUNT) % CHGLED_COUNT;
            if (pmic_set_chgled((ChgLedMode)next) == 0) {
                pmic_read_reg(AXP2202_REG_CHGLED, &app->tel.reg_70);
                char msg[96];
                snprintf(msg, sizeof(msg), "电源键红绿灯: %s", pmic_chgled_mode_name((ChgLedMode)next));
                set_toast(app, msg, 1800);
            } else {
                set_toast(app, "写入 REG 0x70 失败", 1800);
            }
        }
        break;
    }
    case BT_A:
        if (app->tab == TAB_TUNING) {
            adjust_tuning_item(app, 1);
        } else if (app->tab == TAB_LED) {
            adjust_led_item(app, 1);
        } else if (app->tab == TAB_OSD) {
            adjust_osd_item(app, 1);
        } else if (app->tab == TAB_USB) {
            int s = app->sel[TAB_USB];
            if (s == 0) {
                int cur_on = ((app->tel.reg_19 & 0x10u) && (app->tel.reg_13 & 0x01u)) ||
                             (strcmp(app->tel.usbc0_role, "usb_host") == 0 && app->tel.usbc0_axp5v);
                int rc = pmic_set_usbc0_host_5v(!cur_on);
                if (rc == 0) {
                    set_toast(app, !cur_on
                              ? "已开启底部 USB-C HOST 5V 升压输出！(请勿插入充电器)"
                              : "已切回底部 USB-C Device 充电模式", 2800);
                } else if (rc == -2) {
                    set_toast(app, "安全拦截: 检测到充电线已接入，请先拔掉充电器再开 HOST 5V！", 3000);
                } else {
                    set_toast(app, "切换底部 USB-C 模式失败", 2200);
                }
            } else if (s == 1) {
                int next = ((int)pmic_get_chgled_mode() + 1) % CHGLED_COUNT;
                if (pmic_set_chgled((ChgLedMode)next) == 0) {
                    pmic_read_reg(AXP2202_REG_CHGLED, &app->tel.reg_70);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "电源键充电 LED: %s", pmic_chgled_mode_name((ChgLedMode)next));
                    set_toast(app, msg, 2000);
                } else {
                    set_toast(app, "写入 REG 0x70 失败", 2000);
                }
            } else if (s >= 2 && s <= 4) {
                if (pmic_set_otg_limit((OtgLimitLevel)(s - 2)) == 0) {
                    pmic_read_reg(AXP2202_REG_BOOST_CTRL, &app->tel.reg_1e);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "底部 OTG 限流已设为 %d mA (REG 0x1E=0x%02X)",
                             pmic_otg_limit_ma(app->tel.reg_1e), app->tel.reg_1e);
                    set_toast(app, msg, 2500);
                } else {
                    set_toast(app, "写入 REG 0x1E 失败", 2200);
                }
            }
        }
        break;
    default:
        break;
    }
}

/* ---------------- Foreground Session (SDL_INIT_VIDEO only!) ---------------- */

static void run_foreground_session(AppState *app) {
    osd_render_hide();
    osd_render_shutdown();

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL_Init(VIDEO) failed: %s\n", SDL_GetError());
        app->running = 0;
        app->in_fg = 0;
        return;
    }
    if (TTF_Init() != 0) {
        fprintf(stderr, "TTF_Init failed: %s\n", TTF_GetError());
        SDL_Quit();
        app->running = 0;
        app->in_fg = 0;
        return;
    }

    SDL_Window *win = SDL_CreateWindow("PowerTuner",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       SCREEN_W, SCREEN_H, SDL_WINDOW_SHOWN);
    SDL_Renderer *ren = NULL;
    if (win) {
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    }
    UiFonts fonts;
    if (!win || !ren || ui_fonts_init(&fonts) != 0) {
        fprintf(stderr, "Failed to initialize SDL window/renderer/fonts\n");
        if (ren) SDL_DestroyRenderer(ren);
        if (win) SDL_DestroyWindow(win);
        TTF_Quit();
        SDL_Quit();
        app->running = 0;
        app->in_fg = 0;
        return;
    }

    platform_fg_enter();
    app->dirty = 1;

    while (app->running && app->in_fg && !g_term_sig) {
        pmic_sampler_set_context(platform_get_target_brightness(),
                                 platform_is_screen_off(),
                                 platform_stress_get_threads(), 1);

        InputEvent js_evs[16];
        int nj = platform_js0_poll_fg(js_evs, 16);
        for (int i = 0; i < nj && app->running && app->in_fg; i++) {
            handle_fg_button(app, ren, js_evs[i].btn);
        }

        SDL_Event e;
        int drained = 0;
        while (drained < 16 && SDL_PollEvent(&e)) {
            drained++;
            InputEvent ie;
            platform_translate_sdl_event(&e, &ie);
            if (ie.kind == INPUT_QUIT) {
                app->running = 0;
                app->in_fg = 0;
            } else if (ie.kind == INPUT_PRESS || ie.kind == INPUT_DIR_PRESS) {
                handle_fg_button(app, ren, ie.btn);
            }
        }

        uint32_t now = platform_now_ms();
        PowerKeyEvent pke = platform_powerkey_poll(now);
        if (pke == PWRKEY_SHORT_PRESS) {
            if (platform_is_screen_off()) {
                platform_screen_wake();
                app->dirty = 1;
                set_toast(app, "电源键已唤醒屏幕", 1800);
            } else {
                platform_screen_off(ren);
            }
        } else if (pke == PWRKEY_LONG_PRESS) {
            if (platform_is_screen_off()) platform_screen_wake();
            app->running = 0;
            app->in_fg = 0;
        }

        PowerTelemetry snap;
        pmic_sampler_get_snapshot(&snap, app->hist_pwr, app->hist_vbat, app->hist_cpu,
                                  &app->hist_head, &app->hist_count);
        if (snap.seq != app->last_seq) {
            app->tel = snap;
            app->last_seq = snap.seq;
            app->dirty = 1;
        }

        step_rgb_driver(app, 1);

        if (app->toast[0] && now >= app->toast_until) {
            app->toast[0] = '\0';
            app->dirty = 1;
        }

        if (app->dirty && app->in_fg && !platform_is_screen_off()) {
            SDL_SetRenderDrawColor(ren, COL_BG.r, COL_BG.g, COL_BG.b, 255);
            SDL_RenderClear(ren);

            draw_top_bar(ren, &fonts, app);
            switch (app->tab) {
            case TAB_OVERVIEW: draw_tab_overview(ren, &fonts, app); break;
            case TAB_TUNING:   draw_tab_tuning(ren, &fonts, app);   break;
            case TAB_LED:      draw_tab_led(ren, &fonts, app);      break;
            case TAB_OSD:      draw_tab_osd(ren, &fonts, app);      break;
            case TAB_USB:      draw_tab_usb(ren, &fonts, app);      break;
            default: break;
            }
            draw_footer(ren, &fonts, app);

            SDL_RenderPresent(ren);
            app->dirty = 0;
        }

        char ctl[32];
        if (read_ctl_cmd(ctl, sizeof(ctl)) && strcmp(ctl, "quit") == 0) {
            app->running = 0;
            app->in_fg = 0;
        }

        sleep_ms(40);
    }

    platform_fg_leave();
    ui_fonts_quit(&fonts);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    TTF_Quit();
    SDL_Quit();

    unlink(UI_FILE);
}

/* ---------------- Background Overlay Settings Menu & Daemon Loop ---------------- */

static void push_live_osd(AppState *app) {
    pmic_sampler_get_snapshot(&app->tel, app->hist_pwr, app->hist_vbat, app->hist_cpu,
                              &app->hist_head, &app->hist_count);
    osd_render_push(&app->tel, app->hist_pwr, app->hist_cpu,
                    app->hist_head, app->hist_count,
                    app->osd_preset, app->osd_corner, app->osd_alpha, 2500);
}

#define OV_MENU_ROWS 13

static void build_overlay_menu_rows(const AppState *app, OsdMenuRow rows[OV_MENU_ROWS]) {
    memset(rows, 0, sizeof(OsdMenuRow) * OV_MENU_ROWS);

    rows[0].label = "悬浮 OSD";
    snprintf(rows[0].value, sizeof(rows[0].value), "%s", app->osd_enabled ? "开" : "关");
    rows[0].tone = app->osd_enabled ? 1 : 5;

    rows[1].label = "OSD 预设";
    snprintf(rows[1].value, sizeof(rows[1].value), "%s", osd_preset_name(app->osd_preset));
    rows[1].tone = 2;

    rows[2].label = "OSD 位置";
    snprintf(rows[2].value, sizeof(rows[2].value), "%s", osd_corner_name(app->osd_corner));
    rows[2].tone = 1;

    rows[3].label = "OSD 透明";
    snprintf(rows[3].value, sizeof(rows[3].value), "%s", osd_alpha_name(app->osd_alpha));
    rows[3].tone = 3;

    TunePreset tp = platform_tune_get_preset();
    rows[4].label = "稳压预设";
    snprintf(rows[4].value, sizeof(rows[4].value), "%s", platform_tune_preset_name(tp));
    rows[4].tone = (tp == TUNE_PRESET_STOCK) ? 0 : 1;

    rows[5].label = "CPU 频率";
    platform_cpu_freq_step_label(platform_cpu_freq_get_step(), rows[5].value, sizeof(rows[5].value));
    rows[5].tone = (platform_cpu_freq_get_step() > 0) ? 2 : 0;

    int uvs = platform_cpu_uv_get_steps();
    rows[6].label = "CPU 降压";
    platform_cpu_uv_label(uvs, rows[6].value, sizeof(rows[6].value));
    rows[6].tone = (uvs > 0) ? 1 : 0;

    ThermalWallMode tm = platform_thermal_get_mode();
    rows[7].label = "温控墙";
    snprintf(rows[7].value, sizeof(rows[7].value), "%s", platform_thermal_mode_name(tm));
    rows[7].tone = (tm == THERMAL_STOCK) ? 0 : 3;

    RgbLiveState rst;
    platform_rgb_get_live_state(&rst);
    RgbTestMode rm = platform_rgb_get_mode();
    rows[8].label = "RGB 灯光";
    if (rst.yielded_to_ext) {
        snprintf(rows[8].value, sizeof(rows[8].value), "已礼让(%.14s)", rst.yielded_app);
        rows[8].tone = 3;
    } else if (rst.cutoff_active) {
        snprintf(rows[8].value, sizeof(rows[8].value), "低电熄灭(<=%d%%)", platform_rgb_get_bat_cutoff());
        rows[8].tone = 4;
    } else {
        snprintf(rows[8].value, sizeof(rows[8].value), "%s", platform_rgb_mode_name(rm));
        rows[8].tone = (rm == RGB_MODE_OFF) ? 5
                     : (platform_rgb_is_test_mode(rm) ? 2 : ((rm == RGB_MODE_STOCK) ? 0 : 1));
    }

    int cutoff = platform_rgb_get_bat_cutoff();
    rows[9].label = "低电熄灭LED";
    if (cutoff <= 0) snprintf(rows[9].value, sizeof(rows[9].value), "关");
    else             snprintf(rows[9].value, sizeof(rows[9].value), "<= %d%%", cutoff);
    rows[9].tone = (cutoff > 0) ? (rst.cutoff_active ? 4 : 3) : 5;

    ChgLedMode lm = pmic_get_chgled_mode();
    rows[10].label = "电源键红绿灯";
    snprintf(rows[10].value, sizeof(rows[10].value), "%s", pmic_chgled_mode_name(lm));
    rows[10].tone = (lm == CHGLED_RED) ? 4 : ((lm == CHGLED_GREEN) ? 1 : ((lm == CHGLED_AUTO) ? 0 : 2));

    int boost_on = ((app->tel.reg_19 & 0x10u) && (app->tel.reg_13 & 0x01u)) ||
                   (app->tel.usbc0_vmid_en && app->tel.usbc0_drivevbus_en);
    rows[11].label = "底部 OTG 5V";
    snprintf(rows[11].value, sizeof(rows[11].value), "%s", boost_on ? "HOST 5V 开" : "Device 充电");
    rows[11].tone = boost_on ? 1 : 3;

    rows[12].label = "退出后台";
    snprintf(rows[12].value, sizeof(rows[12].value), "按 A 复原并退出");
    rows[12].tone = 4;
}

static void adjust_overlay_menu_row(AppState *app, int idx, int delta, int is_press_a) {
    switch (idx) {
    case 0:
        app->osd_enabled = !app->osd_enabled;
        if (app->osd_enabled) push_live_osd(app);
        else osd_render_hide();
        break;
    case 1:
        app->osd_preset = (OsdPreset)(((int)app->osd_preset + delta + OSD_PRESET_COUNT) % OSD_PRESET_COUNT);
        app->osd_enabled = 1;
        osd_render_hide();
        push_live_osd(app);
        break;
    case 2:
        app->osd_corner = (OsdCorner)(((int)app->osd_corner + delta + OSD_CORNER_COUNT) % OSD_CORNER_COUNT);
        app->osd_enabled = 1;
        osd_render_hide();
        push_live_osd(app);
        break;
    case 3:
        app->osd_alpha = (OsdAlphaLevel)(((int)app->osd_alpha + delta + OSD_ALPHA_COUNT) % OSD_ALPHA_COUNT);
        app->osd_enabled = 1;
        push_live_osd(app);
        break;
    case 4: {
        int cur = (int)platform_tune_get_preset();
        if (cur >= TUNE_PRESET_COUNT) cur = 0;
        platform_tune_apply_preset((TunePreset)((cur + delta + TUNE_PRESET_COUNT) % TUNE_PRESET_COUNT));
        break;
    }
    case 5: {
        int nsteps = platform_cpu_freq_step_count();
        int cur = platform_cpu_freq_get_step();
        platform_cpu_freq_set_step((cur + delta + nsteps) % nsteps);
        break;
    }
    case 6: {
        int maxs = platform_cpu_uv_max_steps();
        int next = platform_cpu_uv_get_steps() + delta;
        if (next < 0) next = 0;
        if (next > maxs) next = maxs;
        platform_cpu_uv_set_steps(next);
        break;
    }
    case 7: {
        int next = ((int)platform_thermal_get_mode() + delta + THERMAL_MODE_COUNT) % THERMAL_MODE_COUNT;
        platform_thermal_set_mode((ThermalWallMode)next);
        break;
    }
    case 8: {
        int m = ((int)platform_rgb_get_mode() + delta + RGB_MODE_COUNT) % RGB_MODE_COUNT;
        platform_rgb_set_mode((RgbTestMode)m);
        if (!platform_rgb_is_test_mode((RgbTestMode)m)) platform_rgb_config_save(NULL);
        break;
    }
    case 9: {
        int next = cycle_cutoff_preset(platform_rgb_get_bat_cutoff(), delta);
        platform_rgb_set_bat_cutoff(next);
        platform_rgb_config_save(NULL);
        break;
    }
    case 10: {
        int next = ((int)pmic_get_chgled_mode() + delta + CHGLED_COUNT) % CHGLED_COUNT;
        if (pmic_set_chgled((ChgLedMode)next) == 0) {
            pmic_read_reg(AXP2202_REG_CHGLED, &app->tel.reg_70);
        }
        break;
    }
    case 11: {
        int cur_on = ((app->tel.reg_19 & 0x10u) && (app->tel.reg_13 & 0x01u)) ||
                     (app->tel.usbc0_vmid_en && app->tel.usbc0_drivevbus_en);
        int rc = pmic_set_usbc0_host_5v(!cur_on);
        if (rc == 0) {
            pmic_read_reg(AXP2202_REG_DRIVEVBUS, &app->tel.reg_13);
            pmic_read_reg(AXP2202_REG_BOOST_EN,  &app->tel.reg_19);
        }
        break;
    }
    case 12:
        if (is_press_a) {
            app->running = 0;
        }
        break;
    default:
        break;
    }
}

static void run_overlay_settings_menu(AppState *app) {
    platform_overlay_grab_start();

    int sel = 0;
    int menu_open = 1;
    int need_redraw = 1;
    uint32_t last_menu_ms = 0;
    uint32_t last_osd_ms = 0;

    while (menu_open && app->running && !app->in_fg && !g_term_sig) {
        int cur_bl = platform_disp_get_brightness();
        pmic_sampler_set_context(cur_bl >= 0 ? cur_bl : 128, (cur_bl == 0),
                                 platform_stress_get_threads(), 1);

        InputEvent evs[16];
        int combo_close = 0;
        int n = platform_overlay_poll(evs, 16, &combo_close);
        if (combo_close) {
            menu_open = 0;
            break;
        }
        for (int i = 0; i < n && menu_open && app->running; i++) {
            int b = evs[i].btn;
            if (b == BT_B) {
                menu_open = 0;
                break;
            } else if (b == BT_UP) {
                sel = (sel + OV_MENU_ROWS - 1) % OV_MENU_ROWS;
                need_redraw = 1;
            } else if (b == BT_DOWN) {
                sel = (sel + 1) % OV_MENU_ROWS;
                need_redraw = 1;
            } else if (b == BT_LEFT) {
                adjust_overlay_menu_row(app, sel, -1, 0);
                need_redraw = 1;
            } else if (b == BT_RIGHT) {
                adjust_overlay_menu_row(app, sel, 1, 0);
                need_redraw = 1;
            } else if (b == BT_A) {
                adjust_overlay_menu_row(app, sel, 1, 1);
                need_redraw = 1;
            }
        }

        uint32_t now = platform_now_ms();
        {
            PowerTelemetry snap;
            pmic_sampler_get_snapshot(&snap, NULL, NULL, NULL, NULL, NULL);
            if (snap.seq != app->last_seq) {
                app->tel = snap;
                app->last_seq = snap.seq;
            }
        }
        step_rgb_driver(app, 0);
        if (app->osd_enabled && (now - last_osd_ms) >= 1000u) {
            pmic_sampler_get_snapshot(&app->tel, app->hist_pwr, app->hist_vbat, app->hist_cpu,
                                      &app->hist_head, &app->hist_count);
            osd_render_push(&app->tel, app->hist_pwr, app->hist_cpu,
                            app->hist_head, app->hist_count,
                            app->osd_preset, app->osd_corner, app->osd_alpha, 2600);
            last_osd_ms = now;
        }
        if (need_redraw || (now - last_menu_ms) >= 1000u) {
            pmic_sampler_get_snapshot(&app->tel, app->hist_pwr, app->hist_vbat, app->hist_cpu,
                                      &app->hist_head, &app->hist_count);
            if (menu_open && app->running) {
                OsdMenuRow rows[OV_MENU_ROWS];
                build_overlay_menu_rows(app, rows);
                osd_render_menu_push(&app->tel, rows, OV_MENU_ROWS, sel,
                                     "上下选  左右/A调  B / MENU+START 关闭", 2800);
            }
            last_menu_ms = now;
            need_redraw = 0;
        }

        char ctl[32];
        if (read_ctl_cmd(ctl, sizeof(ctl))) {
            if (strcmp(ctl, "show") == 0) {
                app->in_fg = 1;
                menu_open = 0;
            } else if (strcmp(ctl, "quit") == 0) {
                app->running = 0;
                menu_open = 0;
            }
        }

        sleep_ms(35);
    }

    osd_render_menu_hide();
    platform_overlay_grab_stop();
}

static void run_background_daemon(AppState *app) {
    osd_render_init();
    platform_js0_drain();
    osd_render_notice("已切后台 | 按 MENU + START 打开设置", 2000);
    uint32_t last_osd_ms = 0;

    if (app->osd_enabled) {
        push_live_osd(app);
        last_osd_ms = platform_now_ms();
    }

    while (app->running && !app->in_fg && !g_term_sig) {
        int want_fast = app->osd_enabled || pmic_csv_is_active();
        int cur_bl = platform_disp_get_brightness();
        pmic_sampler_set_context(cur_bl >= 0 ? cur_bl : 128, (cur_bl == 0),
                                 platform_stress_get_threads(), want_fast);

        BgHotkey hk = platform_js0_poll_bg_hotkey();
        if (hk == BG_HK_OPEN_MENU) {
            run_overlay_settings_menu(app);
            if (!app->running || app->in_fg) break;
            if (app->osd_enabled) {
                push_live_osd(app);
                last_osd_ms = platform_now_ms();
            } else {
                osd_render_hide();
            }
        }

        uint32_t now = platform_now_ms();
        if (app->osd_enabled && (now - last_osd_ms) >= 1000u) {
            last_osd_ms = now;
            push_live_osd(app);
        } else {
            PowerTelemetry snap;
            pmic_sampler_get_snapshot(&snap, NULL, NULL, NULL, NULL, NULL);
            if (snap.seq != app->last_seq) {
                app->tel = snap;
                app->last_seq = snap.seq;
            }
        }
        step_rgb_driver(app, 0);

        char ctl[32];
        if (read_ctl_cmd(ctl, sizeof(ctl))) {
            if (strcmp(ctl, "show") == 0) {
                app->in_fg = 1;
                break;
            } else if (strcmp(ctl, "quit") == 0) {
                app->running = 0;
                break;
            }
        }

        sleep_ms(40);
    }

    osd_render_menu_hide();
    osd_render_hide();
    osd_render_shutdown();
}

/* ---------------- Main ---------------- */

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    ui_install_signal_handlers();
    signal(SIGTERM, term_handler);
    signal(SIGINT,  term_handler);

    write_pid_file();
    platform_init();
    pmic_init();
    pmic_sampler_start();

    AppState app;
    memset(&app, 0, sizeof(app));
    app.running     = 1;
    app.in_fg       = 1;
    app.osd_enabled = 1;                    /* 默认切后台后开启悬浮 OSD */
    app.osd_preset  = OSD_PRESET_MINI_VERT; /* 默认精简竖排 */
    app.osd_corner  = OSD_CORNER_TL;        /* 默认左上角 */
    app.osd_alpha   = OSD_ALPHA_HIGH;       /* 默认高透明 45% */
    pmic_sampler_get_snapshot(&app.tel, app.hist_pwr, app.hist_vbat, app.hist_cpu,
                              &app.hist_head, &app.hist_count);
    app.last_seq = app.tel.seq;

    /* Load saved LED preferences (./led_config.ini) and apply immediately */
    platform_rgb_config_load(NULL);
    step_rgb_driver(&app, 1);

    while (app.running && !g_term_sig) {
        if (app.in_fg) {
            run_foreground_session(&app);
        } else {
            run_background_daemon(&app);
        }
    }

    osd_render_menu_hide();
    osd_render_hide();
    osd_render_shutdown();
    platform_shutdown();
    pmic_shutdown();
    unlink(UI_FILE);
    unlink(CTL_FILE);
    unlink(PID_FILE);
    return 0;
}
