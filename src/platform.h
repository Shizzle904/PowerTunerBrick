#ifndef POWERTUNER_PLATFORM_H
#define POWERTUNER_PLATFORM_H

#include <SDL.h>
#include <stddef.h>
#include <stdint.h>

enum {
    BT_UP = 0, BT_DOWN, BT_LEFT, BT_RIGHT,
    BT_A, BT_B, BT_X, BT_Y,
    BT_L1, BT_R1, BT_L2, BT_R2,
    BT_SELECT, BT_START, BT_MENU,
    BT_COUNT
};

enum {
    INPUT_NONE = 0,
    INPUT_PRESS,
    INPUT_DIR_PRESS,
    INPUT_DIR_RELEASE,
    INPUT_QUIT
};

typedef struct {
    int kind;
    int btn;
} InputEvent;

typedef enum {
    BG_HK_NONE = 0,
    BG_HK_OPEN_MENU         /* MENU + START: 唯一后台热键，呼出悬浮主设置菜单 */
} BgHotkey;

typedef enum {
    PWRKEY_NONE = 0,
    PWRKEY_SHORT_PRESS,
    PWRKEY_LONG_PRESS
} PowerKeyEvent;

typedef enum {
    THERMAL_STOCK = 0,     /* 默认: 58°C / 63°C (90°C 熔断) */
    THERMAL_RELAXED,       /* 放宽: 68°C / 75°C (90°C 熔断) */
    THERMAL_AGGRESSIVE,    /* 激进: 75°C / 82°C (90°C 熔断) */
    THERMAL_MODE_COUNT
} ThermalWallMode;

typedef enum {
    TUNE_PRESET_STOCK = 0, /* 0.原厂默认 (自动 / 4核 / 0mV / 58°C) */
    TUNE_PRESET_ULTRA_ECO, /* 1.极致省电 (600MHz / 2核 / -87.5mV) */
    TUNE_PRESET_RETRO,     /* 2.怀旧甜点 (1200MHz / 2核 / -62.5mV) */
    TUNE_PRESET_BALANCED,  /* 3.低热均衡 (1608MHz / 4核 / -62.5mV / 放宽) */
    TUNE_PRESET_FULL_PERF, /* 4.满血释能 (2000MHz / 4核 / -50mV / 放宽) */
    TUNE_PRESET_COUNT,
    TUNE_PRESET_CUSTOM = TUNE_PRESET_COUNT
} TunePreset;

typedef enum {
    RGB_MODE_STOCK = 0,     /* 原厂默认 */
    RGB_MODE_OFF,           /* 关闭 */
    RGB_MODE_WHITE,         /* 纯白 */
    RGB_MODE_RED,           /* 纯红 */
    RGB_MODE_GREEN,         /* 纯绿 */
    RGB_MODE_BLUE,          /* 纯蓝 */
    RGB_MODE_MARQUEE,       /* 彩虹跑马 (全LED测试) */
    RGB_MODE_CHASER,        /* 逐颗巡检 (全LED测试) */
    RGB_MODE_BAT_SOLID,     /* 电量变色 (全灯) */
    RGB_MODE_BAT_BAR,       /* 电量进度 (顶条8灯) */
    RGB_MODE_COUNT
} RgbTestMode;

typedef enum {
    RGB_SPEED_SLOW = 0,     /* 慢 */
    RGB_SPEED_NORMAL,       /* 中 */
    RGB_SPEED_FAST,         /* 快 */
    RGB_SPEED_COUNT
} RgbAnimSpeed;

#define BRICK_RGB_LED_COUNT 14

typedef struct {
    uint8_t  r[BRICK_RGB_LED_COUNT];
    uint8_t  g[BRICK_RGB_LED_COUNT];
    uint8_t  b[BRICK_RGB_LED_COUNT];
    int      hw_enabled;          /* 物理 RGB 是否处于点亮状态 */
    int      cutoff_active;       /* 是否正处于低电自动熄灭态 */
    int      yielded_to_ext;      /* 后台是否正自动礼让给外部灯控应用 */
    char     yielded_app[32];     /* 检测到的外部进程名 (仅供状态展示) */
    int      chaser_step;         /* -1 非巡检, 0..13 RGB灯珠, 14 电源绿灯, 15 电源红灯 */
    int      chaser_pass;         /* 0=白, 1=红, 2=绿, 3=蓝 */
    int      pwr_led_override;    /* 0=未覆写, 1=绿常亮, 2=红常亮, 3=红绿交替 */
    int      pwr_led_has_5v;      /* 当前是否有 5V 供电可点亮电源键灯 */
    uint32_t visual_rev;          /* 视图修订号，仅视觉变化时递增 */
    char     status_text[96];     /* 状态摘要文本 */
} RgbLiveState;

void platform_init(void);
void platform_shutdown(void);

/* Foreground/Background lifecycle for power key & stay_awake */
void platform_fg_enter(void);
void platform_fg_leave(void);

/* Direct /dev/input/js0 non-blocking input (immune to USB DAC unplug!) */
void     platform_js0_open(void);
void     platform_js0_close(void);
void     platform_js0_drain(void);
int      platform_js0_poll_fg(InputEvent *out, int max_ev);
BgHotkey platform_js0_poll_bg_hotkey(void);

/* Exclusive evdev grab on TRIMUI Player1 for background overlay settings menu */
int      platform_overlay_grab_start(void);
void     platform_overlay_grab_stop(void);
int      platform_overlay_poll(InputEvent *out, int max_ev, int *out_combo_close);

/* Optional SDL keyboard/quit translation */
void platform_translate_sdl_event(const SDL_Event *e, InputEvent *out);

/* Display & safe screen-off */
int  platform_disp_get_brightness(void);
int  platform_disp_set_brightness(int v);
void platform_screen_off(SDL_Renderer *ren);
void platform_screen_wake(void);
int  platform_is_screen_off(void);
int  platform_get_target_brightness(void);
void platform_set_user_brightness(int v);

/* Power key & stay awake */
void platform_keep_awake_set(int enabled);
int  platform_keep_awake_get(void);
PowerKeyEvent platform_powerkey_poll(unsigned int now_ms);

/* Granular CPU frequency stepping (0 = stock auto, 1..N = exact freq step) */
int  platform_cpu_freq_step_count(void);
int  platform_cpu_freq_get_step(void);
void platform_cpu_freq_set_step(int step_idx);
void platform_cpu_freq_step_label(int step_idx, char *out, size_t n);

/* Independent CPU online core count (1..4) */
int  platform_cpu_cores_get(void);
void platform_cpu_cores_set(int cores);

/* CPU Undervolting via tcs4838 (6-0041 REG 0x00, 12.5mV per step, 0..9 = 0..-112.5mV) */
int  platform_cpu_uv_max_steps(void);
int  platform_cpu_uv_get_steps(void);
int  platform_cpu_uv_set_steps(int steps); /* Returns 0 ok, -2 if CPU freq is auto (must lock freq first), -1 IO err */
void platform_cpu_uv_label(int steps, char *out, size_t n);

/* Thermal Wall Tuning (relaxes passive trip_point_0/1 only; 90C critical untouched!) */
ThermalWallMode platform_thermal_get_mode(void);
void            platform_thermal_set_mode(ThermalWallMode mode);
const char     *platform_thermal_mode_name(ThermalWallMode mode);

/* One-click Verified Stable Freq/Volt/Thermal Presets */
TunePreset  platform_tune_get_preset(void);
void        platform_tune_apply_preset(TunePreset preset);
const char *platform_tune_preset_name(TunePreset preset);

/* CPU stress threads (0..4) */
void platform_stress_set_threads(int n);
int  platform_stress_get_threads(void);

/* RGB LED switch/mode, brightness (0..255), marquee test, battery color/cutoff & zero-whitelist bg yield */
void         platform_rgb_set_mode(RgbTestMode mode);
RgbTestMode  platform_rgb_get_mode(void);
const char  *platform_rgb_mode_name(RgbTestMode mode);
int          platform_rgb_is_test_mode(RgbTestMode mode);
int          platform_rgb_get_brightness(void);
void         platform_rgb_set_brightness(int scale);

int          platform_rgb_get_bat_cutoff(void);
void         platform_rgb_set_bat_cutoff(int pct);
int          platform_rgb_get_charge_breath(void);
void         platform_rgb_set_charge_breath(int enabled);
RgbAnimSpeed platform_rgb_get_speed(void);
void         platform_rgb_set_speed(RgbAnimSpeed spd);
const char  *platform_rgb_speed_name(RgbAnimSpeed spd);
int          platform_rgb_get_pwrled_sync(void);
void         platform_rgb_set_pwrled_sync(int enabled);
int          platform_rgb_get_bg_yield(void);
void         platform_rgb_set_bg_yield(int enabled);

/* Pure logic helpers (also directly unit-testable) */
void         platform_rgb_battery_color(int cap_pct, uint8_t *r, uint8_t *g, uint8_t *b);
void         platform_rgb_compute_bat_bar(int cap_pct, float scale,
                                          uint8_t out_r[BRICK_RGB_LED_COUNT],
                                          uint8_t out_g[BRICK_RGB_LED_COUNT],
                                          uint8_t out_b[BRICK_RGB_LED_COUNT]);
int          platform_rgb_eval_cutoff(int cur_active, int cutoff_pct,
                                      int bat_pct, int discharging, RgbTestMode mode);
void         platform_rgb_format_frame_23(const uint8_t r[BRICK_RGB_LED_COUNT],
                                          const uint8_t g[BRICK_RGB_LED_COUNT],
                                          const uint8_t b[BRICK_RGB_LED_COUNT],
                                          char *out, size_t out_sz);
const char  *platform_rgb_led_name(int led_idx);

/* Non-blocking periodic driver (call from fg / overlay / bg loops) & live preview snapshot */
void         platform_rgb_tick(uint32_t now_ms, int bat_pct, int charging,
                               int discharging, int has_5v_rail, int in_fg);
void         platform_rgb_get_live_state(RgbLiveState *out);

/* Local INI persistence (./led_config.ini, written atomically only on user edit) */
void         platform_rgb_config_load(const char *path);
int          platform_rgb_config_save(const char *path);

/* Monotonic milliseconds */
uint32_t platform_now_ms(void);

#endif /* POWERTUNER_PLATFORM_H */
