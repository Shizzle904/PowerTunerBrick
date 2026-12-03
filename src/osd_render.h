#ifndef POWERTUNER_OSD_RENDER_H
#define POWERTUNER_OSD_RENDER_H

#include "pmic.h"

typedef enum {
    OSD_PRESET_MINI_VERT = 0,   /* 极简竖排：功耗 + CPU频率 + 剩余时间 */
    OSD_PRESET_TOP_STRIP,       /* 横向小字条：单行紧凑横条 */
    OSD_PRESET_RTSS,            /* RTSS / Afterburner 经典竖排 */
    OSD_PRESET_MANGOHUD,        /* MangoHud 双行栏 + 电量条 */
    OSD_PRESET_DETAILED,        /* 详细面板 + 功耗曲线 & CPU频率曲线 */
    OSD_PRESET_MINI_GRAPHS,     /* 极客微窗：精简数值 + 双波形曲线 */
    OSD_PRESET_COUNT
} OsdPreset;

typedef enum {
    OSD_CORNER_TL = 0,          /* 左上（横条居顶） */
    OSD_CORNER_TR,              /* 右上（横条居顶） */
    OSD_CORNER_BL,              /* 左下（横条居底） */
    OSD_CORNER_BR,              /* 右下（横条居底） */
    OSD_CORNER_COUNT
} OsdCorner;

typedef enum {
    OSD_ALPHA_TEXT_ONLY = 0,    /* 纯文字无底框 (0%) */
    OSD_ALPHA_ULTRA,            /* 极高透明 (30%) */
    OSD_ALPHA_HIGH,             /* 高透明 (45%, 默认) */
    OSD_ALPHA_MEDIUM,           /* 半透明 (60%) */
    OSD_ALPHA_SOLID,            /* 偏实 (78%) */
    OSD_ALPHA_COUNT
} OsdAlphaLevel;

void osd_render_init(void);
void osd_render_shutdown(void);

const char *osd_preset_name(OsdPreset p);
const char *osd_corner_name(OsdCorner c);
const char *osd_alpha_name(OsdAlphaLevel a);

/* Render chosen PC-style preset to /tmp RGBA PNG and submit to trimui_osdd */
void osd_render_push(const PowerTelemetry *t,
                     const float *hist_pwr, const float *hist_cpu_mhz,
                     int hist_head, int hist_count,
                     OsdPreset preset, OsdCorner corner, OsdAlphaLevel alpha,
                     int duration_ms);

typedef struct {
    const char *label;
    char        value[72];
    int         tone; /* 0=white, 1=green, 2=cyan, 3=amber, 4=red, 5=muted */
} OsdMenuRow;

void osd_render_hide(void);
void osd_render_notice(const char *msg, int duration_ms);

/* Render centered hardware-overlay Main Settings Menu via trimui_osdd */
void osd_render_menu_push(const PowerTelemetry *t,
                          const OsdMenuRow *rows, int row_count, int sel_idx,
                          const char *footer_hint, int duration_ms);
void osd_render_menu_hide(void);

#endif /* POWERTUNER_OSD_RENDER_H */
