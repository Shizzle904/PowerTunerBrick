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
    RGB_MODE_STOCK = 0,
    RGB_MODE_OFF,
    RGB_MODE_WHITE,
    RGB_MODE_RED,
    RGB_MODE_GREEN,
    RGB_MODE_BLUE,
    RGB_MODE_COUNT
} RgbTestMode;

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

/* RGB LED switch/mode & brightness (0..255) */
void platform_rgb_set_mode(RgbTestMode mode);
RgbTestMode platform_rgb_get_mode(void);
const char *platform_rgb_mode_name(RgbTestMode mode);
int  platform_rgb_get_brightness(void);
void platform_rgb_set_brightness(int scale);

/* Monotonic milliseconds */
uint32_t platform_now_ms(void);

#endif /* POWERTUNER_PLATFORM_H */
