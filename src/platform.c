#define _POSIX_C_SOURCE 200809L

#include "platform.h"
#include "pmic.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define DISP_LCD_SET_BRIGHTNESS 0x102UL
#define DISP_LCD_GET_BRIGHTNESS 0x103UL

#define STAY_AWAKE_FILE   "/tmp/stay_awake"
#define STAY_ALIVE_FILE   "/tmp/stay_alive"
#define KEEP_AWAKE_MARKER "/tmp/powertuner_keep_awake"

static const int BRICK_JMAP[BT_COUNT] = {
    [BT_UP] = -1, [BT_DOWN] = -1, [BT_LEFT] = -1, [BT_RIGHT] = -1,
    [BT_B] = 0, [BT_A] = 1, [BT_Y] = 2, [BT_X] = 3,
    [BT_L1] = 4, [BT_R1] = 5, [BT_L2] = -1, [BT_R2] = -1,
    [BT_SELECT] = 6, [BT_START] = 7, [BT_MENU] = 8
};

#define BRICK_AXIS_L2  2
#define BRICK_AXIS_R2  5
#define BRICK_DEADZONE 16000

/* Direct /dev/input/js0 state */
static int      g_js_fd = -1;
static uint32_t g_js_btn_mask = 0;
static int      g_js_ax_prev[8];
static int      g_js_trig_prev[2];
static uint32_t g_bg_hk_cooldown_until = 0;

/* Exclusive evdev grab on TRIMUI Player1 for overlay settings menu */
static int      g_ov_fd = -1;
static int      g_ov_menu_held = 0;
static int      g_ov_start_held = 0;
static int      g_ov_hat_prev[2];
static int      g_ov_stick_prev[2];
static uint32_t g_ov_open_ms = 0;

/* Display state */
static int g_bl_orig = 128;
static int g_bl_target = 128;
static int g_screen_off = 0;

/* Power key & stay awake */
static int          g_keep_awake_pref = 1;
static int          g_keep_awake_active = 0;
static int          g_stay_awake_owned = 0;
static int          g_stay_alive_owned = 0;
static int          g_pwr_fd = -1;
static int          g_pwr_down = 0;
static unsigned int g_pwr_down_ms = 0;
static int          g_pwr_long_fired = 0;

/* CPU backup, discrete frequency table, online cores, UV & thermal wall */
#define MAX_CPU_FREQS      16
#define CPU_UV_MAX_STEPS   9     /* 0..-112.5 mV (12.5 mV per step) */
#define CPU_UV_MIN_VSEL    5     /* Hard safety floor: 712.5 + 5*12.5 = 775.0 mV */
#define TCS4838_REGMAP     "/sys/kernel/debug/regmap/6-0041/registers"
#define THERMAL_TRIP0_PATH "/sys/class/thermal/thermal_zone0/trip_point_0_temp"
#define THERMAL_TRIP1_PATH "/sys/class/thermal/thermal_zone0/trip_point_1_temp"

static int             g_cpu_saved = 0;
static char            g_cpu_orig_gov[32] = "ondemand";
static int             g_cpu_orig_min = 408000;
static int             g_cpu_orig_max = 1800000;
static int             g_cpu_freqs[MAX_CPU_FREQS];
static int             g_cpu_freq_cnt = 0;
static int             g_cpu_freq_step = 0;
static int             g_cpu_online_target = 4;
static int             g_cpu_uv_steps = 0;
static uint8_t         g_cpu_stock_reg0 = 0xCF;
static int             g_cpu_have_stock_reg0 = 0;
static int             g_trip0_orig = 58000;
static int             g_trip1_orig = 63000;
static int             g_trip_saved = 0;
static ThermalWallMode g_thermal_mode = THERMAL_STOCK;
static TunePreset      g_tune_preset = TUNE_PRESET_STOCK;

/* CPU stress worker threads */
static volatile sig_atomic_t g_stress_run = 0;
static int                   g_stress_count = 0;
static pthread_t             g_stress_tids[4];

/* RGB LED backup, marquee/chaser test, battery color/cutoff & zero-whitelist bg yield */
#define LED_STOPPED_PIDS_FILE "/tmp/powertuner_led_stopped_pids"
#define LED_OWNER_LOCK_FILE   "/tmp/brick_led_owner"
#define LED_CANARY_PATH       "/sys/class/led_anim/effect_duration_l"
#define LED_DEFAULT_CFG_PATH  "led_config.ini"
#define MAX_LED_STOPPED_PIDS  16

static const char *LED_ZONES[4]     = { "m", "f1", "f2", "lr" };
static const char *LED_ALL_ZONES[6] = { "m", "f1", "f2", "lr", "l", "r" };
static const char *LED_SCALES[3]    = { "max_scale", "max_scale_f1f2", "max_scale_lr" };

static RgbTestMode  g_rgb_mode = RGB_MODE_STOCK;
static RgbTestMode  g_rgb_persist_mode = RGB_MODE_STOCK;
static RgbAnimSpeed g_rgb_speed = RGB_SPEED_NORMAL;
static int          g_rgb_inited = 0;
static int          g_rgb_dirty = 0;
static int          g_rgb_hw_owned = 0;       /* 1 if we currently own led_anim HW */
static int          g_rgb_hw_lit = 0;         /* 1 if we enabled HW LEDs, 0 if off/cutoff */
static int          g_rgb_brightness = 64;
static int          g_rgb_bat_cutoff = 0;     /* 0 = off, else 10/15/20/30/50 */
static int          g_rgb_cutoff_active = 0;
static int          g_rgb_charge_breath = 1;
static int          g_rgb_pwrled_sync = 1;
static int          g_rgb_bg_yield = 1;       /* 1 = zero-whitelist auto yield in bg */
static int          g_rgb_need_reassert = 0;

/* Saved stock led_anim state for clean exit restoration */
static char         g_rgb_saved_hex[4][16];
static int          g_rgb_saved_fx[4];
static int          g_rgb_saved_scale[3] = { -1, -1, -1 };
static int          g_rgb_saved_anim_en = -1;
static int          g_rgb_saved_en = 1;
static int          g_rgb_saved_fx_en = 1;

/* Paused led_daemon.sh PIDs */
static pid_t        g_led_stopped_pids[MAX_LED_STOPPED_PIDS];
static int          g_led_stopped_cnt = 0;

/* Frame deduplication & readback capability */
static char         g_rgb_last_frame[256] = "";
static char         g_rgb_last_canon14[96] = "";
static int          g_rgb_readback_probed = 0;
static int          g_rgb_can_readback = 0;
static int          g_rgb_canary_armed = 0;

/* Animation & live preview state */
static uint32_t     g_rgb_last_anim_ms = 0;
static uint32_t     g_rgb_last_probe_ms = 0;
static uint32_t     g_rgb_last_fd_scan_ms = 0;
static float        g_marquee_phase = 0.0f;
static int          g_chaser_step = 0;
static int          g_chaser_pass = 0;
static RgbLiveState g_rgb_live;
static uint32_t     g_rgb_visual_rev = 1;

/* Zero-whitelist background yield & auto-reclaim state */
static int          g_rgb_yielded = 0;
static char         g_rgb_yielded_app[32] = "";
static pid_t        g_yield_fg_child = 0;
static char         g_yield_obs_canon14[96] = "";
static uint32_t     g_yield_last_change_ms = 0;
static uint32_t     g_yield_last_check_ms = 0;

/* Cached last tick context so interactive setters apply immediately */
static int          g_rgb_have_ctx = 0;
static int          g_rgb_ctx_bat = 50;
static int          g_rgb_ctx_chg = 0;
static int          g_rgb_ctx_dis = 1;
static int          g_rgb_ctx_5v  = 0;
static int          g_rgb_ctx_fg  = 1;

static int sysfs_read(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t nr = fread(out, 1, n - 1, f);
    fclose(f);
    out[nr] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    return nr > 0;
}

static void sysfs_write(const char *path, const char *val) {
    FILE *f = fopen(path, "w");
    if (f) {
        fputs(val, f);
        fclose(f);
    }
}

uint32_t platform_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

/* ---------------- Direct /dev/input/js0 (Immune to USB DAC hotplug!) ---------------- */

void platform_js0_open(void) {
    if (g_js_fd >= 0) return;
    g_js_fd = open("/dev/input/js0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    g_js_btn_mask = 0;
    memset(g_js_ax_prev, 0, sizeof(g_js_ax_prev));
    memset(g_js_trig_prev, 0, sizeof(g_js_trig_prev));
    if (g_js_fd >= 0) {
        /* Drain initial synthetic JS_EVENT_INIT events */
        struct js_event ev;
        while (read(g_js_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type & JS_EVENT_INIT) continue;
        }
    }
}

void platform_js0_close(void) {
    if (g_js_fd >= 0) {
        close(g_js_fd);
        g_js_fd = -1;
    }
    g_js_btn_mask = 0;
}

void platform_js0_drain(void) {
    if (g_js_fd < 0) return;
    struct js_event ev;
    while (read(g_js_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}
    g_js_btn_mask = 0;
    memset(g_js_ax_prev, 0, sizeof(g_js_ax_prev));
    memset(g_js_trig_prev, 0, sizeof(g_js_trig_prev));
}

int platform_js0_poll_fg(InputEvent *out, int max_ev) {
    if (g_js_fd < 0) platform_js0_open();
    if (g_js_fd < 0 || !out || max_ev <= 0) return 0;

    int cnt = 0;
    struct js_event ev;
    while (cnt < max_ev) {
        ssize_t n = read(g_js_fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            /* Recover gracefully if js0 ever errors */
            platform_js0_close();
            break;
        }
        if (n != (ssize_t)sizeof(ev)) break;
        if (ev.type & JS_EVENT_INIT) continue;

        uint8_t type = ev.type & ~JS_EVENT_INIT;
        if (type == JS_EVENT_BUTTON) {
            if (ev.number < 32) {
                uint32_t bit = 1u << ev.number;
                if (ev.value) g_js_btn_mask |= bit;
                else          g_js_btn_mask &= ~bit;
            }
            if (ev.value) {
                for (int i = BT_A; i < BT_COUNT; i++) {
                    if (BRICK_JMAP[i] == (int)ev.number) {
                        out[cnt].kind = INPUT_PRESS;
                        out[cnt].btn  = i;
                        cnt++;
                        break;
                    }
                }
            }
        } else if (type == JS_EVENT_AXIS) {
            int a = (int)ev.number;
            if (a == BRICK_AXIS_L2 || a == BRICK_AXIS_R2) {
                int idx = (a == BRICK_AXIS_R2) ? 1 : 0;
                int pressed = (ev.value > BRICK_DEADZONE);
                if (pressed && !g_js_trig_prev[idx]) {
                    g_js_trig_prev[idx] = 1;
                    out[cnt].kind = INPUT_PRESS;
                    out[cnt].btn  = (a == BRICK_AXIS_L2) ? BT_L2 : BT_R2;
                    cnt++;
                } else if (!pressed) {
                    g_js_trig_prev[idx] = 0;
                }
            } else if (a == 0 || a == 1 || a == 6 || a == 7) {
                int is_y = (a == 1 || a == 7);
                int s = (ev.value > BRICK_DEADZONE) ? 1
                      : (ev.value < -BRICK_DEADZONE) ? -1 : 0;
                if (s != g_js_ax_prev[a]) {
                    if (s == -1) {
                        out[cnt].kind = INPUT_DIR_PRESS;
                        out[cnt].btn  = is_y ? BT_UP : BT_LEFT;
                        cnt++;
                    } else if (s == 1) {
                        out[cnt].kind = INPUT_DIR_PRESS;
                        out[cnt].btn  = is_y ? BT_DOWN : BT_RIGHT;
                        cnt++;
                    }
                    g_js_ax_prev[a] = s;
                }
            }
        }
    }
    return cnt;
}

BgHotkey platform_js0_poll_bg_hotkey(void) {
    if (g_js_fd < 0) platform_js0_open();
    if (g_js_fd < 0) return BG_HK_NONE;

    uint32_t now = platform_now_ms();
    BgHotkey fired = BG_HK_NONE;
    struct js_event ev;
    for (;;) {
        ssize_t n = read(g_js_fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            platform_js0_close();
            break;
        }
        if (n != (ssize_t)sizeof(ev)) break;
        if ((ev.type & ~JS_EVENT_INIT) != JS_EVENT_BUTTON) continue;
        if (ev.number >= 32) continue;

        uint32_t bit = 1u << ev.number;
        if (ev.value) {
            g_js_btn_mask |= bit;
            /* 唯一后台热键：MENU(8) + START(7) 呼出主设置菜单（严禁占用 MENU+SELECT） */
            if (!(ev.type & JS_EVENT_INIT) && now >= g_bg_hk_cooldown_until) {
                int has_menu  = (g_js_btn_mask & (1u << 8)) != 0;
                int has_start = (g_js_btn_mask & (1u << 7)) != 0;
                if (has_menu && has_start && (ev.number == 7 || ev.number == 8)) {
                    fired = BG_HK_OPEN_MENU;
                }
            }
        } else {
            g_js_btn_mask &= ~bit;
        }
    }
    return fired;
}

int platform_overlay_grab_start(void) {
    if (g_ov_fd >= 0) return 0;
    for (int i = 0; i < 16; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[128] = "";
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 &&
            strstr(name, "TRIMUI Player1") != NULL) {
            if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                struct input_event ev;
                while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}
                g_ov_fd = fd;
                g_ov_menu_held = 0;
                g_ov_start_held = 0;
                g_ov_hat_prev[0] = g_ov_hat_prev[1] = 0;
                g_ov_stick_prev[0] = g_ov_stick_prev[1] = 0;
                g_ov_open_ms = platform_now_ms();
                return 0;
            }
        }
        close(fd);
    }
    g_ov_open_ms = platform_now_ms();
    return -1;
}

void platform_overlay_grab_stop(void) {
    if (g_ov_fd >= 0) {
        ioctl(g_ov_fd, EVIOCGRAB, 0);
        close(g_ov_fd);
        g_ov_fd = -1;
    }
    g_ov_menu_held = 0;
    g_ov_start_held = 0;
    platform_js0_drain();
    g_bg_hk_cooldown_until = platform_now_ms() + 400u;
}

int platform_overlay_poll(InputEvent *out, int max_ev, int *out_combo_close) {
    if (out_combo_close) *out_combo_close = 0;
    if (!out || max_ev <= 0) return 0;
    if (g_ov_fd < 0) {
        return platform_js0_poll_fg(out, max_ev);
    }

    uint32_t now = platform_now_ms();
    int cnt = 0;
    struct input_event ev;
    while (cnt < max_ev) {
        ssize_t n = read(g_ov_fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            platform_overlay_grab_stop();
            break;
        }
        if (n != (ssize_t)sizeof(ev)) break;

        if (ev.type == EV_KEY) {
            if (ev.code == 316) { /* BTN_MODE / MENU */
                g_ov_menu_held = (ev.value != 0);
                if (ev.value == 1 && g_ov_start_held && (now - g_ov_open_ms) >= 350u) {
                    if (out_combo_close) *out_combo_close = 1;
                    continue;
                }
            } else if (ev.code == 315) { /* BTN_START */
                g_ov_start_held = (ev.value != 0);
                if (ev.value == 1 && g_ov_menu_held && (now - g_ov_open_ms) >= 350u) {
                    if (out_combo_close) *out_combo_close = 1;
                    continue;
                }
            }
            if (ev.value == 1) {
                int btn = -1;
                switch (ev.code) {
                case 304: btn = BT_B; break;      /* BTN_SOUTH */
                case 305: btn = BT_A; break;      /* BTN_EAST */
                case 307: btn = BT_Y; break;      /* BTN_NORTH */
                case 308: btn = BT_X; break;      /* BTN_WEST */
                case 310: btn = BT_L1; break;     /* BTN_TL */
                case 311: btn = BT_R1; break;     /* BTN_TR */
                case 314: btn = BT_SELECT; break; /* BTN_SELECT */
                default: break;
                }
                if (btn >= 0) {
                    out[cnt].kind = INPUT_PRESS;
                    out[cnt].btn  = btn;
                    cnt++;
                }
            }
        } else if (ev.type == EV_ABS) {
            if (ev.code == ABS_HAT0X || ev.code == ABS_HAT0Y) {
                int idx = (ev.code == ABS_HAT0Y) ? 1 : 0;
                int s = (ev.value > 0) ? 1 : ((ev.value < 0) ? -1 : 0);
                if (s != g_ov_hat_prev[idx]) {
                    if (s == -1) {
                        out[cnt].kind = INPUT_DIR_PRESS;
                        out[cnt].btn  = idx ? BT_UP : BT_LEFT;
                        cnt++;
                    } else if (s == 1) {
                        out[cnt].kind = INPUT_DIR_PRESS;
                        out[cnt].btn  = idx ? BT_DOWN : BT_RIGHT;
                        cnt++;
                    }
                    g_ov_hat_prev[idx] = s;
                }
            } else if (ev.code == ABS_X || ev.code == ABS_Y) {
                int idx = (ev.code == ABS_Y) ? 1 : 0;
                int s = (ev.value > BRICK_DEADZONE) ? 1
                      : (ev.value < -BRICK_DEADZONE) ? -1 : 0;
                if (s != g_ov_stick_prev[idx]) {
                    if (s == -1) {
                        out[cnt].kind = INPUT_DIR_PRESS;
                        out[cnt].btn  = idx ? BT_UP : BT_LEFT;
                        cnt++;
                    } else if (s == 1) {
                        out[cnt].kind = INPUT_DIR_PRESS;
                        out[cnt].btn  = idx ? BT_DOWN : BT_RIGHT;
                        cnt++;
                    }
                    g_ov_stick_prev[idx] = s;
                }
            }
        }
    }
    return cnt;
}

void platform_translate_sdl_event(const SDL_Event *e, InputEvent *out) {
    out->kind = INPUT_NONE;
    out->btn  = -1;
    if (!e) return;
    if (e->type == SDL_QUIT) {
        out->kind = INPUT_QUIT;
        return;
    }
    if (e->type == SDL_KEYDOWN) {
        switch (e->key.keysym.sym) {
        case SDLK_UP:     out->kind = INPUT_DIR_PRESS; out->btn = BT_UP; break;
        case SDLK_DOWN:   out->kind = INPUT_DIR_PRESS; out->btn = BT_DOWN; break;
        case SDLK_LEFT:   out->kind = INPUT_DIR_PRESS; out->btn = BT_LEFT; break;
        case SDLK_RIGHT:  out->kind = INPUT_DIR_PRESS; out->btn = BT_RIGHT; break;
        case SDLK_RETURN: out->kind = INPUT_PRESS;     out->btn = BT_A; break;
        case SDLK_ESCAPE: out->kind = INPUT_PRESS;     out->btn = BT_B; break;
        case SDLK_q:      out->kind = INPUT_PRESS;     out->btn = BT_L1; break;
        case SDLK_e:      out->kind = INPUT_PRESS;     out->btn = BT_R1; break;
        default: break;
        }
    }
}

/* ---------------- Display ---------------- */

int platform_disp_get_brightness(void) {
    int fd = open("/dev/disp", O_RDWR);
    if (fd < 0) return -1;
    unsigned long args[4] = { 0, 0, 0, 0 };
    int v = ioctl(fd, DISP_LCD_GET_BRIGHTNESS, args);
    close(fd);
    return (v >= 0 && v <= 255) ? v : -1;
}

int platform_disp_set_brightness(int v) {
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    int fd = open("/dev/disp", O_RDWR);
    if (fd < 0) return -1;
    unsigned long args[4] = { 0, (unsigned long)v, 0, 0 };
    int rc = ioctl(fd, DISP_LCD_SET_BRIGHTNESS, args);
    close(fd);
    return rc;
}

void platform_screen_off(SDL_Renderer *ren) {
    if (g_screen_off) return;
    int cur = platform_disp_get_brightness();
    if (cur > 0) g_bl_target = cur;
    g_screen_off = 1;
    if (ren) {
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
        SDL_RenderClear(ren);
        SDL_RenderPresent(ren);
    }
    platform_disp_set_brightness(0);
}

void platform_screen_wake(void) {
    if (!g_screen_off) return;
    g_screen_off = 0;
    platform_disp_set_brightness(g_bl_target > 0 ? g_bl_target : 128);
}

int platform_is_screen_off(void) {
    return g_screen_off;
}

int platform_get_target_brightness(void) {
    return g_bl_target;
}

void platform_set_user_brightness(int v) {
    if (v < 2) v = 2;
    if (v > 255) v = 255;
    g_bl_target = v;
    if (!g_screen_off) {
        platform_disp_set_brightness(v);
    }
}

/* ---------------- Power Key & Stay Awake ---------------- */

static int open_powerkey_evdev(void) {
    for (int i = 0; i < 8; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[128] = "";
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0) {
            if (strstr(name, "pek") || strstr(name, "power") || strstr(name, "Power")) {
                if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                    struct input_event ev;
                    while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {}
                    return fd;
                }
            }
        }
        close(fd);
    }
    return -1;
}

static int touch_if_absent(const char *path) {
    if (access(path, F_OK) == 0) return 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        close(fd);
        return 1;
    }
    return 0;
}

static void apply_keep_awake_hw(int enabled) {
    int want = (enabled != 0);
    if (want == g_keep_awake_active) return;
    if (want) {
        g_stay_awake_owned = touch_if_absent(STAY_AWAKE_FILE);
        g_stay_alive_owned = touch_if_absent(STAY_ALIVE_FILE);
        if (g_stay_awake_owned || g_stay_alive_owned) {
            int mfd = open(KEEP_AWAKE_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (mfd >= 0) close(mfd);
        }
        if (g_pwr_fd < 0) g_pwr_fd = open_powerkey_evdev();
        g_pwr_down = g_pwr_long_fired = 0;
        g_keep_awake_active = 1;
    } else {
        if (g_pwr_fd >= 0) {
            ioctl(g_pwr_fd, EVIOCGRAB, 0);
            close(g_pwr_fd);
            g_pwr_fd = -1;
        }
        if (g_stay_awake_owned) { unlink(STAY_AWAKE_FILE); g_stay_awake_owned = 0; }
        if (g_stay_alive_owned) { unlink(STAY_ALIVE_FILE); g_stay_alive_owned = 0; }
        unlink(KEEP_AWAKE_MARKER);
        g_pwr_down = g_pwr_long_fired = 0;
        g_keep_awake_active = 0;
    }
}

void platform_fg_enter(void) {
    int cur = platform_disp_get_brightness();
    if (cur > 0) g_bl_target = cur;
    apply_keep_awake_hw(g_keep_awake_pref);
}

void platform_fg_leave(void) {
    if (g_screen_off) platform_screen_wake();
    /* Release power key grab & stay_awake so MainUI/games sleep normally */
    apply_keep_awake_hw(0);
}

void platform_keep_awake_set(int enabled) {
    g_keep_awake_pref = (enabled != 0);
    apply_keep_awake_hw(g_keep_awake_pref);
}

int platform_keep_awake_get(void) {
    return g_keep_awake_pref;
}

PowerKeyEvent platform_powerkey_poll(unsigned int now_ms) {
    if (g_pwr_fd < 0) return PWRKEY_NONE;
    PowerKeyEvent ret = PWRKEY_NONE;
    struct input_event ev;
    while (read(g_pwr_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == EV_KEY && ev.code == KEY_POWER) {
            if (ev.value == 1) {
                g_pwr_down = 1;
                g_pwr_down_ms = now_ms;
                g_pwr_long_fired = 0;
            } else if (ev.value == 0 && g_pwr_down) {
                g_pwr_down = 0;
                if (!g_pwr_long_fired) ret = PWRKEY_SHORT_PRESS;
            }
        }
    }
    if (ret == PWRKEY_NONE && g_pwr_down && !g_pwr_long_fired &&
        (now_ms - g_pwr_down_ms) >= 1500u) {
        g_pwr_long_fired = 1;
        ret = PWRKEY_LONG_PRESS;
    }
    return ret;
}

/* ---------------- CPU DVFS & Core Hotplug ---------------- */

static void cpu_write_str_all(const char *node, const char *val) {
    char p[96];
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpufreq/policy0/%s", node);
    sysfs_write(p, val);
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/%s", i, node);
        sysfs_write(p, val);
    }
}

static void cpu_write_int_all(const char *node, int val) {
    char v[32];
    snprintf(v, sizeof(v), "%d", val);
    cpu_write_str_all(node, v);
}

static void cpu_backup_state(void) {
    if (g_cpu_saved) return;
    char buf[512] = "";
    if (!sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
                    g_cpu_orig_gov, sizeof(g_cpu_orig_gov))) {
        snprintf(g_cpu_orig_gov, sizeof(g_cpu_orig_gov), "ondemand");
    }
    if (sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", buf, sizeof(buf))) {
        g_cpu_orig_min = atoi(buf);
    }
    if (sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", buf, sizeof(buf))) {
        g_cpu_orig_max = atoi(buf);
    }
    g_cpu_freq_cnt = 0;
    if (sysfs_read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_available_frequencies",
                   buf, sizeof(buf))) {
        char *p = buf;
        while (*p && g_cpu_freq_cnt < MAX_CPU_FREQS) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            int f = atoi(p);
            if (f > 100000) g_cpu_freqs[g_cpu_freq_cnt++] = f;
            while (*p && *p != ' ' && *p != '\t') p++;
        }
    }
    if (g_cpu_freq_cnt == 0) {
        static const int FALLBACK[] = {
            408000, 600000, 816000, 1008000, 1200000, 1416000, 1608000, 1800000, 2000000
        };
        g_cpu_freq_cnt = (int)(sizeof(FALLBACK) / sizeof(FALLBACK[0]));
        for (int i = 0; i < g_cpu_freq_cnt; i++) g_cpu_freqs[i] = FALLBACK[i];
    }
    for (int i = 0; i < g_cpu_freq_cnt; i++) {
        for (int j = i + 1; j < g_cpu_freq_cnt; j++) {
            if (g_cpu_freqs[j] < g_cpu_freqs[i]) {
                int tmp = g_cpu_freqs[i];
                g_cpu_freqs[i] = g_cpu_freqs[j];
                g_cpu_freqs[j] = tmp;
            }
        }
    }
    g_cpu_saved = 1;
}

static void cpu_set_freq_range(int min_khz, int max_khz) {
    int floor_khz = g_cpu_freqs[0];
    int ceil_khz  = g_cpu_freqs[g_cpu_freq_cnt - 1];
    if (min_khz < floor_khz) min_khz = floor_khz;
    if (max_khz > ceil_khz)  max_khz = ceil_khz;
    if (min_khz > max_khz)   min_khz = max_khz;

    cpu_write_int_all("scaling_min_freq", floor_khz);
    cpu_write_int_all("scaling_max_freq", max_khz);
    if (min_khz != floor_khz) {
        cpu_write_int_all("scaling_min_freq", min_khz);
    }
}

int platform_cpu_freq_step_count(void) {
    cpu_backup_state();
    return g_cpu_freq_cnt + 1;
}

int platform_cpu_freq_get_step(void) {
    return g_cpu_freq_step;
}

static int tcs4838_read_reg0(uint8_t *out) {
    if (!out) return -1;
    FILE *f = fopen(TCS4838_REGMAP, "r");
    if (!f) return -1;
    char line[64];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned int r = 0, v = 0;
        if (sscanf(line, "%x: %x", &r, &v) == 2 && r == 0u) {
            *out = (uint8_t)(v & 0xFFu);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found ? 0 : -1;
}

static int tcs4838_write_reg0(uint8_t val) {
    FILE *f = fopen(TCS4838_REGMAP, "w");
    if (!f) return -1;
    int rc = fprintf(f, "00 %02x\n", (unsigned int)val);
    if (fclose(f) != 0 || rc < 0) return -1;
    return 0;
}

static void sleep_ms_plat(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void thermal_backup_once(void) {
    if (g_trip_saved) return;
    char buf[32];
    if (sysfs_read(THERMAL_TRIP0_PATH, buf, sizeof(buf))) {
        int v = atoi(buf);
        if (v >= 45000 && v <= 85000) g_trip0_orig = v;
    }
    if (sysfs_read(THERMAL_TRIP1_PATH, buf, sizeof(buf))) {
        int v = atoi(buf);
        if (v >= 50000 && v <= 88000) g_trip1_orig = v;
    }
    g_trip_saved = 1;
}

static void apply_uv_internal(int steps) {
    if (steps < 0) steps = 0;
    if (steps > CPU_UV_MAX_STEPS) steps = CPU_UV_MAX_STEPS;
    if (!g_cpu_have_stock_reg0) {
        if (tcs4838_read_reg0(&g_cpu_stock_reg0) == 0) g_cpu_have_stock_reg0 = 1;
        else return;
    }
    int stock_vsel = (int)(g_cpu_stock_reg0 & 0x3Fu);
    int target_vsel = stock_vsel - steps;
    if (target_vsel < CPU_UV_MIN_VSEL) target_vsel = CPU_UV_MIN_VSEL;
    uint8_t val = (uint8_t)((g_cpu_stock_reg0 & 0xC0u) | (uint8_t)(target_vsel & 0x3Fu));
    if (tcs4838_write_reg0(val) == 0) {
        g_cpu_uv_steps = stock_vsel - target_vsel;
    }
}

static void cpu_freq_set_step_internal(int step_idx) {
    cpu_backup_state();
    int total = g_cpu_freq_cnt + 1;
    if (step_idx < 0) step_idx = 0;
    if (step_idx >= total) step_idx = total - 1;

    /* 安全护栏: 变更频率前先恢复原厂电压，严禁欠压状态直接升频 */
    if (g_cpu_uv_steps > 0 && g_cpu_have_stock_reg0) {
        tcs4838_write_reg0(g_cpu_stock_reg0);
        sleep_ms_plat(5);
    }

    int prev_uv = g_cpu_uv_steps;
    g_cpu_freq_step = step_idx;

    if (step_idx == 0) {
        g_cpu_uv_steps = 0;
        cpu_write_str_all("scaling_governor", g_cpu_orig_gov);
        cpu_set_freq_range(g_cpu_orig_min, g_cpu_orig_max);
        sleep_ms_plat(15);
        if (tcs4838_read_reg0(&g_cpu_stock_reg0) == 0) g_cpu_have_stock_reg0 = 1;
    } else {
        int khz = g_cpu_freqs[step_idx - 1];
        cpu_write_str_all("scaling_governor", "performance");
        cpu_set_freq_range(khz, khz);
        sleep_ms_plat(15);
        if (tcs4838_read_reg0(&g_cpu_stock_reg0) == 0) g_cpu_have_stock_reg0 = 1;
        if (prev_uv > 0) {
            apply_uv_internal(prev_uv);
        }
    }
}

void platform_cpu_freq_set_step(int step_idx) {
    cpu_freq_set_step_internal(step_idx);
    g_tune_preset = TUNE_PRESET_CUSTOM;
}

void platform_cpu_freq_step_label(int step_idx, char *out, size_t n) {
    cpu_backup_state();
    if (step_idx <= 0 || step_idx > g_cpu_freq_cnt) {
        snprintf(out, n, "自动");
    } else {
        int mhz = g_cpu_freqs[step_idx - 1] / 1000;
        snprintf(out, n, "%d MHz", mhz);
    }
}

int platform_cpu_cores_get(void) {
    return g_cpu_online_target;
}

static void cpu_cores_set_internal(int cores) {
    if (cores < 1) cores = 1;
    if (cores > 4) cores = 4;
    g_cpu_online_target = cores;
    for (int c = 1; c < 4; c++) {
        char p[64];
        snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/online", c);
        sysfs_write(p, (c < cores) ? "1" : "0");
    }
}

void platform_cpu_cores_set(int cores) {
    cpu_cores_set_internal(cores);
    g_tune_preset = TUNE_PRESET_CUSTOM;
}

int platform_cpu_uv_max_steps(void) {
    return CPU_UV_MAX_STEPS;
}

int platform_cpu_uv_get_steps(void) {
    return g_cpu_uv_steps;
}

int platform_cpu_uv_set_steps(int steps) {
    if (steps < 0) steps = 0;
    if (steps > CPU_UV_MAX_STEPS) steps = CPU_UV_MAX_STEPS;
    if (steps > 0 && g_cpu_freq_step == 0) {
        return -2; /* 自动变频模式会被 cpufreq 覆盖，需先锁频 */
    }
    if (steps == 0) {
        if (g_cpu_have_stock_reg0) tcs4838_write_reg0(g_cpu_stock_reg0);
        g_cpu_uv_steps = 0;
        g_tune_preset = TUNE_PRESET_CUSTOM;
        return 0;
    }
    apply_uv_internal(steps);
    g_tune_preset = TUNE_PRESET_CUSTOM;
    return 0;
}

void platform_cpu_uv_label(int steps, char *out, size_t n) {
    if (steps <= 0) {
        snprintf(out, n, "0 mV (原厂)");
    } else {
        float mv = (float)steps * 12.5f;
        if ((steps & 1) == 0) snprintf(out, n, "-%.0f mV", mv);
        else                  snprintf(out, n, "-%.1f mV", mv);
    }
}

ThermalWallMode platform_thermal_get_mode(void) {
    return g_thermal_mode;
}

static void thermal_set_mode_internal(ThermalWallMode mode) {
    thermal_backup_once();
    if (mode < 0 || mode >= THERMAL_MODE_COUNT) mode = THERMAL_STOCK;
    g_thermal_mode = mode;
    int t0 = g_trip0_orig;
    int t1 = g_trip1_orig;
    if (mode == THERMAL_RELAXED) {
        t0 = 68000;
        t1 = 75000;
    } else if (mode == THERMAL_AGGRESSIVE) {
        t0 = 75000;
        t1 = 82000;
    }
    char b0[16], b1[16];
    snprintf(b0, sizeof(b0), "%d", t0);
    snprintf(b1, sizeof(b1), "%d", t1);
    sysfs_write(THERMAL_TRIP0_PATH, b0);
    sysfs_write(THERMAL_TRIP1_PATH, b1);
}

void platform_thermal_set_mode(ThermalWallMode mode) {
    thermal_set_mode_internal(mode);
    g_tune_preset = TUNE_PRESET_CUSTOM;
}

const char *platform_thermal_mode_name(ThermalWallMode mode) {
    switch (mode) {
    case THERMAL_STOCK:      return "默认 (58/63C)";
    case THERMAL_RELAXED:    return "放宽 (68/75C)";
    case THERMAL_AGGRESSIVE: return "激进 (75/82C)";
    default:                 return "默认 (58/63C)";
    }
}

static int find_freq_step_khz(int target_khz) {
    cpu_backup_state();
    for (int i = 0; i < g_cpu_freq_cnt; i++) {
        if (g_cpu_freqs[i] == target_khz) return i + 1;
    }
    /* Nearest fallback */
    int best = 1, best_d = 9999999;
    for (int i = 0; i < g_cpu_freq_cnt; i++) {
        int d = abs(g_cpu_freqs[i] - target_khz);
        if (d < best_d) { best_d = d; best = i + 1; }
    }
    return best;
}

TunePreset platform_tune_get_preset(void) {
    return g_tune_preset;
}

void platform_tune_apply_preset(TunePreset preset) {
    if (preset < 0 || preset >= TUNE_PRESET_COUNT) preset = TUNE_PRESET_STOCK;
    /* 先恢复原厂电压再切频，保证 100% 安全过渡 */
    if (g_cpu_uv_steps > 0 && g_cpu_have_stock_reg0) {
        tcs4838_write_reg0(g_cpu_stock_reg0);
        g_cpu_uv_steps = 0;
        sleep_ms_plat(5);
    }

    switch (preset) {
    case TUNE_PRESET_STOCK:
        cpu_cores_set_internal(4);
        cpu_freq_set_step_internal(0);
        thermal_set_mode_internal(THERMAL_STOCK);
        break;
    case TUNE_PRESET_ULTRA_ECO:
        cpu_cores_set_internal(2);
        cpu_freq_set_step_internal(find_freq_step_khz(600000));
        apply_uv_internal(7); /* -87.5 mV -> 812.5 mV (实测 800mV 稳过) */
        thermal_set_mode_internal(THERMAL_STOCK);
        break;
    case TUNE_PRESET_RETRO:
        cpu_cores_set_internal(2);
        cpu_freq_set_step_internal(find_freq_step_khz(1200000));
        apply_uv_internal(5); /* -62.5 mV -> 875.0 mV (实测 862.5mV 稳过) */
        thermal_set_mode_internal(THERMAL_STOCK);
        break;
    case TUNE_PRESET_BALANCED:
        cpu_cores_set_internal(4);
        cpu_freq_set_step_internal(find_freq_step_khz(1608000));
        apply_uv_internal(5); /* -62.5 mV -> 1037.5 mV (实测 1025mV 稳过) */
        thermal_set_mode_internal(THERMAL_RELAXED);
        break;
    case TUNE_PRESET_FULL_PERF:
        cpu_cores_set_internal(4);
        cpu_freq_set_step_internal(find_freq_step_khz(2000000));
        apply_uv_internal(4); /* -50.0 mV -> 1200.0 mV (实测 1200mV 稳过) */
        thermal_set_mode_internal(THERMAL_RELAXED);
        break;
    default:
        break;
    }
    g_tune_preset = preset;
}

const char *platform_tune_preset_name(TunePreset preset) {
    switch (preset) {
    case TUNE_PRESET_STOCK:     return "原厂默认";
    case TUNE_PRESET_ULTRA_ECO: return "极致省电 (600M/2核)";
    case TUNE_PRESET_RETRO:     return "怀旧甜点 (1.2G/2核)";
    case TUNE_PRESET_BALANCED:  return "低热均衡 (1.6G/4核)";
    case TUNE_PRESET_FULL_PERF: return "满血释能 (2.0G/放宽)";
    default:                    return "自定义";
    }
}

static void *stress_worker(void *arg) {
    (void)arg;
    volatile uint64_t acc = 0x123456789ABCDEF0ULL;
    volatile double f = 1.0001;
    while (g_stress_run) {
        for (int i = 0; i < 4096; i++) {
            acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
            f = f * 1.0000001 + 0.0000003;
            if (f > 1e6) f = 1.0001;
        }
    }
    return NULL;
}

void platform_stress_set_threads(int n) {
    if (n < 0) n = 0;
    if (n > 4) n = 4;
    if (n == g_stress_count) return;

    if (g_stress_count > 0) {
        g_stress_run = 0;
        for (int i = 0; i < g_stress_count; i++) {
            pthread_join(g_stress_tids[i], NULL);
        }
        g_stress_count = 0;
    }

    if (n > 0) {
        g_stress_run = 1;
        for (int i = 0; i < n; i++) {
            if (pthread_create(&g_stress_tids[i], NULL, stress_worker, NULL) == 0) {
                g_stress_count++;
            }
        }
    }
}

int platform_stress_get_threads(void) {
    return g_stress_count;
}

/* ---------------- RGB Ambient LED: Marquee, Battery Color/Cutoff & Zero-Whitelist Yield ---------------- */

static int rgb_is_numeric_str(const char *s) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
    }
    return 1;
}

static int rgb_read_proc_cmdline(pid_t pid, char *out, size_t n) {
    char p[64];
    snprintf(p, sizeof(p), "/proc/%d/cmdline", (int)pid);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    size_t nr = fread(out, 1, n - 1, f);
    fclose(f);
    if (nr == 0) {
        out[0] = '\0';
        return 0;
    }
    for (size_t i = 0; i < nr; i++) {
        if (out[i] == '\0') out[i] = ' ';
    }
    out[nr] = '\0';
    return 1;
}

static void rgb_write_stopped_pids_file(void) {
    if (g_led_stopped_cnt <= 0) {
        unlink(LED_STOPPED_PIDS_FILE);
        return;
    }
    FILE *f = fopen(LED_STOPPED_PIDS_FILE, "w");
    if (!f) return;
    for (int i = 0; i < g_led_stopped_cnt; i++) {
        fprintf(f, "%d\n", (int)g_led_stopped_pids[i]);
    }
    fclose(f);
}

static void rgb_pause_led_daemon(void) {
    DIR *d = opendir("/proc");
    if (!d) return;
    pid_t self = getpid();
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!rgb_is_numeric_str(de->d_name)) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1 || pid == self) continue;
        char cmd[256];
        if (!rgb_read_proc_cmdline(pid, cmd, sizeof(cmd))) continue;
        if (strstr(cmd, "led_daemon.sh") == NULL) continue;
        if (kill(pid, SIGSTOP) == 0) {
            int exists = 0;
            for (int i = 0; i < g_led_stopped_cnt; i++) {
                if (g_led_stopped_pids[i] == pid) { exists = 1; break; }
            }
            if (!exists && g_led_stopped_cnt < MAX_LED_STOPPED_PIDS) {
                g_led_stopped_pids[g_led_stopped_cnt++] = pid;
            }
        }
    }
    closedir(d);
    rgb_write_stopped_pids_file();
}

static void rgb_resume_led_daemon(void) {
    for (int i = 0; i < g_led_stopped_cnt; i++) {
        if (g_led_stopped_pids[i] > 1) {
            kill(g_led_stopped_pids[i], SIGCONT);
        }
    }
    g_led_stopped_cnt = 0;
    unlink(LED_STOPPED_PIDS_FILE);
}

static void rgb_disable_stock_fx(int enable_hw) {
    sysfs_write("/sys/class/led_anim/anim_frames_enable", "0");
    sysfs_write("/sys/class/led_anim/effect_enable", "0");
    sysfs_write("/sys/class/led_anim/enable", enable_hw ? "1" : "0");
    for (int z = 0; z < 6; z++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_%s", LED_ALL_ZONES[z]);
        sysfs_write(p, "0");
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_cycles_%s", LED_ALL_ZONES[z]);
        sysfs_write(p, "0");
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_duration_%s", LED_ALL_ZONES[z]);
        sysfs_write(p, "0");
    }
    /* Harmless canary while effect_enable==0 & effect_l==0: any external app running
     * standard led_disable_stock_effects() resets effect_duration_l to 0 -> instant detection */
    sysfs_write(LED_CANARY_PATH, "1");
    g_rgb_canary_armed = 1;
}

static void rgb_backup_once(void) {
    if (g_rgb_inited) return;
    char buf[16] = "";
    for (int z = 0; z < 4; z++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_rgb_hex_%s", LED_ZONES[z]);
        if (!sysfs_read(p, g_rgb_saved_hex[z], sizeof(g_rgb_saved_hex[z]))) {
            snprintf(g_rgb_saved_hex[z], sizeof(g_rgb_saved_hex[z]), "FFFFFF");
        }
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_%s", LED_ZONES[z]);
        g_rgb_saved_fx[z] = sysfs_read(p, buf, sizeof(buf)) ? atoi(buf) : 4;
    }
    for (int i = 0; i < 3; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/led_anim/%s", LED_SCALES[i]);
        g_rgb_saved_scale[i] = sysfs_read(p, buf, sizeof(buf)) ? atoi(buf) : -1;
    }
    if (g_rgb_saved_scale[0] >= 0) {
        g_rgb_brightness = g_rgb_saved_scale[0];
    }
    g_rgb_saved_anim_en = sysfs_read("/sys/class/led_anim/anim_frames_enable", buf, sizeof(buf))
                          ? atoi(buf) : -1;
    g_rgb_saved_en      = sysfs_read("/sys/class/led_anim/enable", buf, sizeof(buf))
                          ? atoi(buf) : 1;
    g_rgb_saved_fx_en   = sysfs_read("/sys/class/led_anim/effect_enable", buf, sizeof(buf))
                          ? atoi(buf) : 1;
    g_rgb_inited = 1;
}

static void rgb_apply_scales(int scale) {
    if (scale < 0) scale = 0;
    if (scale > 255) scale = 255;
    char sv[16];
    snprintf(sv, sizeof(sv), "%d", scale);
    for (int i = 0; i < 3; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/led_anim/%s", LED_SCALES[i]);
        sysfs_write(p, sv);
    }
}

/* Parse first 14 six-hex-digit LED tokens into canonical uppercase 84-char string.
 * Returns 1 if at least 14 valid 6-hex-digit tokens were parsed. */
static int rgb_canonicalize_14(const char *src, char out[96]) {
    if (!src || !out) return 0;
    int pos = 0;
    int tok = 0;
    const char *p = src;
    while (*p && tok < BRICK_RGB_LED_COUNT) {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (!*p) break;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
        int ok = 1;
        for (int k = 0; k < 6; k++) {
            if (!isxdigit((unsigned char)p[k])) { ok = 0; break; }
        }
        if (!ok) return 0;
        for (int k = 0; k < 6; k++) {
            out[pos++] = (char)toupper((unsigned char)p[k]);
        }
        tok++;
        p += 6;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    }
    out[pos] = '\0';
    return (tok == BRICK_RGB_LED_COUNT);
}

static int rgb_readback_canon14(char out[96]) {
    char raw[320];
    if (!sysfs_read("/sys/class/led_anim/frame_hex", raw, sizeof(raw))) return 0;
    return rgb_canonicalize_14(raw, out);
}

void platform_rgb_format_frame_23(const uint8_t r[BRICK_RGB_LED_COUNT],
                                  const uint8_t g[BRICK_RGB_LED_COUNT],
                                  const uint8_t b[BRICK_RGB_LED_COUNT],
                                  char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    int pos = 0;
    int sr = 0, sg = 0, sb = 0;
    for (int i = 0; i < BRICK_RGB_LED_COUNT; i++) {
        sr += r[i];
        sg += g[i];
        sb += b[i];
        if (pos + 8 < (int)out_sz) {
            pos += snprintf(out + pos, out_sz - (size_t)pos, "%02X%02X%02X ",
                            (unsigned int)r[i], (unsigned int)g[i], (unsigned int)b[i]);
        }
    }
    uint8_t ar = (uint8_t)((sr + BRICK_RGB_LED_COUNT / 2) / BRICK_RGB_LED_COUNT);
    uint8_t ag = (uint8_t)((sg + BRICK_RGB_LED_COUNT / 2) / BRICK_RGB_LED_COUNT);
    uint8_t ab = (uint8_t)((sb + BRICK_RGB_LED_COUNT / 2) / BRICK_RGB_LED_COUNT);
    for (int i = BRICK_RGB_LED_COUNT; i < 23; i++) {
        if (pos + 8 < (int)out_sz) {
            pos += snprintf(out + pos, out_sz - (size_t)pos, "%02X%02X%02X ",
                            (unsigned int)ar, (unsigned int)ag, (unsigned int)ab);
        }
    }
    out[pos] = '\0';
}

static void rgb_write_frame_rgb(const uint8_t r[BRICK_RGB_LED_COUNT],
                                const uint8_t g[BRICK_RGB_LED_COUNT],
                                const uint8_t b[BRICK_RGB_LED_COUNT],
                                int force_write) {
    char frame[256];
    platform_rgb_format_frame_23(r, g, b, frame, sizeof(frame));
    if (!force_write && strcmp(frame, g_rgb_last_frame) == 0) {
        return;
    }
    sysfs_write("/sys/class/led_anim/frame_hex", frame);
    snprintf(g_rgb_last_frame, sizeof(g_rgb_last_frame), "%s", frame);
    rgb_canonicalize_14(frame, g_rgb_last_canon14);

    if (!g_rgb_readback_probed) {
        g_rgb_readback_probed = 1;
        char rb[96];
        if (rgb_readback_canon14(rb) && strcmp(rb, g_rgb_last_canon14) == 0) {
            g_rgb_can_readback = 1;
        }
    }
}

static void rgb_restore_stock(int restore_scales) {
    if (!g_rgb_inited) return;
    if (g_rgb_canary_armed) {
        sysfs_write(LED_CANARY_PATH, "0");
        g_rgb_canary_armed = 0;
    }
    if (restore_scales) {
        for (int i = 0; i < 3; i++) {
            if (g_rgb_saved_scale[i] >= 0) {
                char p[96], v[16];
                snprintf(p, sizeof(p), "/sys/class/led_anim/%s", LED_SCALES[i]);
                snprintf(v, sizeof(v), "%d", g_rgb_saved_scale[i]);
                sysfs_write(p, v);
            }
        }
    }
    if (g_rgb_saved_anim_en >= 0) {
        char v[16];
        snprintf(v, sizeof(v), "%d", g_rgb_saved_anim_en);
        sysfs_write("/sys/class/led_anim/anim_frames_enable", v);
    }
    sysfs_write("/sys/class/led_anim/enable", g_rgb_saved_en ? "1" : "0");
    sysfs_write("/sys/class/led_anim/effect_enable", g_rgb_saved_fx_en ? "1" : "0");
    for (int z = 0; z < 4; z++) {
        char p[96], v[16];
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_rgb_hex_%s", LED_ZONES[z]);
        sysfs_write(p, g_rgb_saved_hex[z]);
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_%s", LED_ZONES[z]);
        snprintf(v, sizeof(v), "%d", g_rgb_saved_fx[z]);
        sysfs_write(p, v);
    }
    g_rgb_last_frame[0] = '\0';
    g_rgb_last_canon14[0] = '\0';
    g_rgb_hw_owned = 0;
    g_rgb_hw_lit = 0;
}

/* ---- Pure Logic Helpers: Battery Gradient, Top-Bar Gauge, Cutoff Hysteresis ---- */

int platform_rgb_is_test_mode(RgbTestMode mode) {
    return (mode == RGB_MODE_MARQUEE || mode == RGB_MODE_CHASER);
}

static uint8_t lerp_u8(uint8_t a, uint8_t b, float t) {
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    int v = (int)((float)a + ((float)b - (float)a) * t + 0.5f);
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return (uint8_t)v;
}

void platform_rgb_battery_color(int cap_pct, uint8_t *r, uint8_t *g, uint8_t *b) {
    if (cap_pct < 0) cap_pct = 0;
    if (cap_pct > 100) cap_pct = 100;

    uint8_t cr = 0, cg = 255, cb = 80;
    if (cap_pct >= 80) {
        /* 80% (#30FF00) -> 100% (#00FF50) */
        float t = (float)(cap_pct - 80) / 20.0f;
        cr = lerp_u8(48, 0, t);
        cg = 255;
        cb = lerp_u8(0, 80, t);
    } else if (cap_pct >= 50) {
        /* 50% (#FFE000) -> 80% (#30FF00) */
        float t = (float)(cap_pct - 50) / 30.0f;
        cr = lerp_u8(255, 48, t);
        cg = lerp_u8(224, 255, t);
        cb = 0;
    } else if (cap_pct >= 20) {
        /* 20% (#FF4500) -> 50% (#FFE000) */
        float t = (float)(cap_pct - 20) / 30.0f;
        cr = 255;
        cg = lerp_u8(69, 224, t);
        cb = 0;
    } else {
        /* 0% (#FF0000) -> 20% (#FF4500) */
        float t = (float)cap_pct / 20.0f;
        cr = 255;
        cg = lerp_u8(0, 69, t);
        cb = 0;
    }

    if (r) *r = cr;
    if (g) *g = cg;
    if (b) *b = cb;
}

void platform_rgb_compute_bat_bar(int cap_pct, float scale,
                                  uint8_t out_r[BRICK_RGB_LED_COUNT],
                                  uint8_t out_g[BRICK_RGB_LED_COUNT],
                                  uint8_t out_b[BRICK_RGB_LED_COUNT]) {
    if (cap_pct < 0) cap_pct = 0;
    if (cap_pct > 100) cap_pct = 100;
    if (scale < 0.0f) scale = 0.0f;
    if (scale > 1.0f) scale = 1.0f;

    uint8_t br = 0, bg = 0, bb = 0;
    platform_rgb_battery_color(cap_pct, &br, &bg, &bb);

    float lit_f = ((float)cap_pct / 100.0f) * 8.0f;
    int full_n = (int)lit_f;
    float frac = lit_f - (float)full_n;

    for (int i = 0; i < 8; i++) {
        float k = 0.0f;
        if (i < full_n) {
            k = 1.0f;
        } else if (i == full_n && cap_pct > 0) {
            if (frac >= 0.05f) k = frac;
            else if (i == 0)   k = 0.25f;
        }
        float ks = k * scale;
        out_r[i] = (uint8_t)((float)br * ks + 0.5f);
        out_g[i] = (uint8_t)((float)bg * ks + 0.5f);
        out_b[i] = (uint8_t)((float)bb * ks + 0.5f);
    }

    /* Secondary LEDs (F2, F1, L1, L2, R1, R2): 40% ambient accent matching battery color */
    float sec_k = (cap_pct > 0 ? 0.40f : 0.15f) * scale;
    uint8_t sr = (uint8_t)((float)br * sec_k + 0.5f);
    uint8_t sg = (uint8_t)((float)bg * sec_k + 0.5f);
    uint8_t sb = (uint8_t)((float)bb * sec_k + 0.5f);
    for (int i = 8; i < BRICK_RGB_LED_COUNT; i++) {
        out_r[i] = sr;
        out_g[i] = sg;
        out_b[i] = sb;
    }
}

int platform_rgb_eval_cutoff(int cur_active, int cutoff_pct,
                             int bat_pct, int discharging, RgbTestMode mode) {
    if (platform_rgb_is_test_mode(mode)) return 0;
    if (cutoff_pct <= 0 || bat_pct < 0)  return 0;
    if (!discharging)                    return 0; /* Charger plugged in or full -> restore LEDs */
    if (!cur_active) {
        return (bat_pct <= cutoff_pct) ? 1 : 0;
    } else {
        /* 2% hysteresis prevents flicker right on the threshold boundary */
        return (bat_pct >= cutoff_pct + 2) ? 0 : 1;
    }
}

static void hsv_to_rgb(float h_deg, float s, float v, uint8_t *r, uint8_t *g, uint8_t *b) {
    while (h_deg < 0.0f) h_deg += 360.0f;
    while (h_deg >= 360.0f) h_deg -= 360.0f;
    float c = v * s;
    float x = c * (1.0f - fabsf(fmodf(h_deg / 60.0f, 2.0f) - 1.0f));
    float m = v - c;
    float rf = 0.0f, gf = 0.0f, bf = 0.0f;
    if (h_deg < 60.0f)       { rf = c; gf = x; bf = 0; }
    else if (h_deg < 120.0f) { rf = x; gf = c; bf = 0; }
    else if (h_deg < 180.0f) { rf = 0; gf = c; bf = x; }
    else if (h_deg < 240.0f) { rf = 0; gf = x; bf = c; }
    else if (h_deg < 300.0f) { rf = x; gf = 0; bf = c; }
    else                     { rf = c; gf = 0; bf = x; }
    *r = (uint8_t)((rf + m) * 255.0f + 0.5f);
    *g = (uint8_t)((gf + m) * 255.0f + 0.5f);
    *b = (uint8_t)((bf + m) * 255.0f + 0.5f);
}

const char *platform_rgb_led_name(int led_idx) {
    static const char *NAMES[16] = {
        "顶灯条 #1", "顶灯条 #2", "顶灯条 #3", "顶灯条 #4",
        "顶灯条 #5", "顶灯条 #6", "顶灯条 #7", "顶灯条 #8",
        "F2 键灯",  "F1 键灯",
        "L1 肩键",  "L2 肩键",
        "R1 肩键",  "R2 肩键",
        "电源键(绿)", "电源键(红)"
    };
    if (led_idx < 0 || led_idx >= 16) return "未知";
    return NAMES[led_idx];
}

/* ---- Zero-Whitelist Background External LED Override Detection & Reclaim ---- */

static pid_t rgb_find_mainui_pid(void) {
    static pid_t cached_pid = 0;
    static uint32_t cached_ms = 0;
    uint32_t now = platform_now_ms();
    if (cached_pid > 1 && (now - cached_ms) < 2000u && kill(cached_pid, 0) == 0) {
        return cached_pid;
    }
    cached_pid = 0;
    cached_ms = now;
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!rgb_is_numeric_str(de->d_name)) continue;
        int pid = atoi(de->d_name);
        if (pid <= 1) continue;
        char p[64], comm[32] = "";
        snprintf(p, sizeof(p), "/proc/%d/comm", pid);
        if (sysfs_read(p, comm, sizeof(comm)) && strcmp(comm, "MainUI") == 0) {
            cached_pid = (pid_t)pid;
            break;
        }
    }
    closedir(d);
    return cached_pid;
}

static pid_t rgb_find_mainui_fg_child(char *out_name, size_t name_sz) {
    if (out_name && name_sz > 0) out_name[0] = '\0';
    pid_t mui = rgb_find_mainui_pid();
    if (mui <= 1) return 0;
    pid_t self = getpid();
    DIR *d = opendir("/proc");
    if (!d) return 0;
    pid_t found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!rgb_is_numeric_str(de->d_name)) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1 || pid == self || pid == mui) continue;
        char p[64], statbuf[256] = "";
        snprintf(p, sizeof(p), "/proc/%d/stat", (int)pid);
        if (!sysfs_read(p, statbuf, sizeof(statbuf))) continue;
        char *rparen = strrchr(statbuf, ')');
        if (!rparen) continue;
        char state = 0;
        int ppid = 0;
        if (sscanf(rparen + 2, "%c %d", &state, &ppid) == 2 && (pid_t)ppid == mui) {
            if (state == 'Z') continue;
            found = pid;
            if (out_name && name_sz > 0) {
                char cp[64];
                snprintf(cp, sizeof(cp), "/proc/%d/comm", (int)pid);
                sysfs_read(cp, out_name, name_sz);
            }
            break;
        }
    }
    closedir(d);
    return found;
}

static int rgb_check_lockfile(char *out_name, size_t name_sz) {
    char buf[96] = "";
    if (!sysfs_read(LED_OWNER_LOCK_FILE, buf, sizeof(buf))) return 0;
    int pid = 0;
    char name[32] = "外部应用";
    if (sscanf(buf, "%d %31s", &pid, name) >= 1 && pid > 1 && (pid_t)pid != getpid()) {
        if (kill((pid_t)pid, 0) == 0) {
            if (out_name && name_sz > 0) snprintf(out_name, name_sz, "%s", name);
            return 1;
        }
    }
    return 0;
}

/* Scan /proc/[0-9]/fd for ANY non-system process holding an open fd to /sys/class/led_anim */
static pid_t rgb_scan_external_led_fd(char *out_name, size_t name_sz) {
    if (out_name && name_sz > 0) out_name[0] = '\0';
    DIR *d = opendir("/proc");
    if (!d) return 0;
    pid_t self = getpid();
    pid_t found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && found == 0) {
        if (!rgb_is_numeric_str(de->d_name)) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1 || pid == self) continue;

        char p[96], comm[32] = "";
        snprintf(p, sizeof(p), "/proc/%d/comm", (int)pid);
        if (!sysfs_read(p, comm, sizeof(comm))) continue;
        if (strcmp(comm, "MainUI") == 0) continue;

        char fddir[64];
        snprintf(fddir, sizeof(fddir), "/proc/%d/fd", (int)pid);
        DIR *fd_d = opendir(fddir);
        if (!fd_d) continue;
        struct dirent *fde;
        while ((fde = readdir(fd_d)) != NULL) {
            if (fde->d_name[0] == '.') continue;
            char lpath[128], target[192];
            snprintf(lpath, sizeof(lpath), "/proc/%d/fd/%.24s", (int)pid, fde->d_name);
            ssize_t ln = readlink(lpath, target, sizeof(target) - 1);
            if (ln > 0) {
                target[ln] = '\0';
                if (strstr(target, "led_anim") != NULL) {
                    /* Double-check this isn't led_daemon.sh */
                    char cmd[192] = "";
                    if (rgb_read_proc_cmdline(pid, cmd, sizeof(cmd)) &&
                        strstr(cmd, "led_daemon.sh") != NULL) {
                        break;
                    }
                    found = pid;
                    if (out_name && name_sz > 0) {
                        snprintf(out_name, name_sz, "%.31s", comm[0] ? comm : "外部应用");
                    }
                    break;
                }
            }
        }
        closedir(fd_d);
    }
    closedir(d);
    return found;
}

static void rgb_enter_yield(uint32_t now_ms, const char *app_name) {
    g_rgb_yielded = 1;
    pmic_chgled_set_override(0, CHGLED_AUTO);

    char child_name[32] = "";
    g_yield_fg_child = rgb_find_mainui_fg_child(child_name, sizeof(child_name));
    if (app_name && app_name[0]) {
        snprintf(g_rgb_yielded_app, sizeof(g_rgb_yielded_app), "%s", app_name);
    } else if (child_name[0]) {
        snprintf(g_rgb_yielded_app, sizeof(g_rgb_yielded_app), "%s", child_name);
    } else {
        snprintf(g_rgb_yielded_app, sizeof(g_rgb_yielded_app), "外部应用");
    }

    g_yield_obs_canon14[0] = '\0';
    if (g_rgb_can_readback) {
        rgb_readback_canon14(g_yield_obs_canon14);
    }
    g_yield_last_change_ms = now_ms;
    g_yield_last_check_ms = now_ms;
    g_rgb_visual_rev++;
}

static void rgb_exit_yield(void) {
    if (!g_rgb_yielded) return;
    g_rgb_yielded = 0;
    g_rgb_yielded_app[0] = '\0';
    g_yield_fg_child = 0;
    g_yield_obs_canon14[0] = '\0';
    g_rgb_last_frame[0] = '\0';
    g_rgb_last_canon14[0] = '\0';
    g_rgb_need_reassert = 1;
    g_rgb_visual_rev++;
}

/* Returns 1 if we just entered yield (caller must NOT write led_anim). */
static int rgb_probe_external_override(uint32_t now_ms) {
    if ((now_ms - g_rgb_last_probe_ms) < 250u) return 0;
    g_rgb_last_probe_ms = now_ms;

    char ext_name[32] = "";
    if (rgb_check_lockfile(ext_name, sizeof(ext_name))) {
        rgb_enter_yield(now_ms, ext_name);
        return 1;
    }

    if ((now_ms - g_rgb_last_fd_scan_ms) >= 1000u) {
        g_rgb_last_fd_scan_ms = now_ms;
        if (rgb_scan_external_led_fd(ext_name, sizeof(ext_name)) > 0) {
            rgb_enter_yield(now_ms, ext_name);
            return 1;
        }
    }

    char fx[8] = "", anim[8] = "", en[8] = "", dur[16] = "";
    int fx_on   = (sysfs_read("/sys/class/led_anim/effect_enable", fx, sizeof(fx)) && fx[0] != '0');
    int anim_on = (sysfs_read("/sys/class/led_anim/anim_frames_enable", anim, sizeof(anim)) && anim[0] != '0');
    int en_on   = (sysfs_read("/sys/class/led_anim/enable", en, sizeof(en)) && en[0] != '0');

    if (fx_on || anim_on) {
        /* MainUI / Stock effect engine tried to restore stock animation -> OVERWRITE it! */
        g_rgb_need_reassert = 1;
        return 0;
    }

    /* effect_enable == 0 && anim_frames_enable == 0: check external app takeover fingerprints */
    if (g_rgb_can_readback && g_rgb_last_canon14[0]) {
        char rb[96];
        if (rgb_readback_canon14(rb) && strcmp(rb, g_rgb_last_canon14) != 0) {
            rgb_enter_yield(now_ms, NULL);
            return 1;
        }
    }

    if (g_rgb_canary_armed && sysfs_read(LED_CANARY_PATH, dur, sizeof(dur)) && atoi(dur) == 0) {
        rgb_enter_yield(now_ms, NULL);
        return 1;
    }

    if (!g_rgb_hw_lit && en_on) {
        /* We turned LEDs off (enable=0) but an external app re-enabled raw frame mode */
        rgb_enter_yield(now_ms, NULL);
        return 1;
    }

    if (g_rgb_hw_lit && !en_on) {
        /* Re-assert if something quietly disabled enable while we expect lit */
        g_rgb_need_reassert = 1;
    }
    return 0;
}

static void rgb_poll_yield_release(uint32_t now_ms) {
    if ((now_ms - g_yield_last_check_ms) < 500u) return;
    g_yield_last_check_ms = now_ms;

    char ext_name[32] = "";
    if (rgb_check_lockfile(ext_name, sizeof(ext_name))) {
        g_yield_last_change_ms = now_ms;
        return;
    }
    if (rgb_scan_external_led_fd(ext_name, sizeof(ext_name)) > 0) {
        if (ext_name[0]) snprintf(g_rgb_yielded_app, sizeof(g_rgb_yielded_app), "%s", ext_name);
        g_yield_last_change_ms = now_ms;
        return;
    }

    char fx[8] = "", anim[8] = "";
    int fx_on   = (sysfs_read("/sys/class/led_anim/effect_enable", fx, sizeof(fx)) && fx[0] != '0');
    int anim_on = (sysfs_read("/sys/class/led_anim/anim_frames_enable", anim, sizeof(anim)) && anim[0] != '0');
    if (fx_on || anim_on) {
        /* External app cleanly released LED control back to Stock -> reclaim immediately! */
        rgb_exit_yield();
        return;
    }

    if (g_rgb_can_readback) {
        char rb[96];
        if (rgb_readback_canon14(rb)) {
            if (strcmp(rb, g_yield_obs_canon14) != 0) {
                snprintf(g_yield_obs_canon14, sizeof(g_yield_obs_canon14), "%s", rb);
                g_yield_last_change_ms = now_ms;
                return;
            }
        }
    }

    if (g_yield_fg_child > 1) {
        if (kill(g_yield_fg_child, 0) == 0) {
            return; /* Foreground app still running */
        }
        if ((now_ms - g_yield_last_change_ms) >= 2000u) {
            rgb_exit_yield();
        }
    } else {
        if ((now_ms - g_yield_last_change_ms) >= 5000u) {
            rgb_exit_yield();
        }
    }
}

/* ---- Main Non-Blocking Periodic RGB Driver ---- */

static void rgb_fill_live_solid(uint8_t r, uint8_t g, uint8_t b) {
    for (int i = 0; i < BRICK_RGB_LED_COUNT; i++) {
        g_rgb_live.r[i] = r;
        g_rgb_live.g[i] = g;
        g_rgb_live.b[i] = b;
    }
}

void platform_rgb_tick(uint32_t now_ms, int bat_pct, int charging,
                       int discharging, int has_5v_rail, int in_fg) {
    rgb_backup_once();

    g_rgb_have_ctx = 1;
    g_rgb_ctx_bat  = bat_pct;
    g_rgb_ctx_chg  = charging;
    g_rgb_ctx_dis  = discharging;
    g_rgb_ctx_5v   = has_5v_rail;
    g_rgb_ctx_fg   = in_fg;

    g_rgb_live.pwr_led_has_5v = has_5v_rail ? 1 : 0;

    /* Leaving background or disabling bg_yield immediately cancels yield */
    if ((in_fg || !g_rgb_bg_yield) && g_rgb_yielded) {
        rgb_exit_yield();
    }

    /* Evaluate low-battery auto-cutoff state machine (with 2% hysteresis) */
    int new_cutoff = platform_rgb_eval_cutoff(g_rgb_cutoff_active, g_rgb_bat_cutoff,
                                              bat_pct, discharging, g_rgb_mode);
    if (new_cutoff != g_rgb_cutoff_active) {
        g_rgb_cutoff_active = new_cutoff;
        g_rgb_need_reassert = 1;
        g_rgb_visual_rev++;
    }

    int want_hw_control = (g_rgb_mode != RGB_MODE_STOCK) || g_rgb_cutoff_active;

    /* If we're in STOCK mode and cutoff is inactive, release hardware to system */
    if (!want_hw_control) {
        pmic_chgled_set_override(0, CHGLED_AUTO);
        if (g_rgb_yielded) {
            g_rgb_yielded = 0;
            g_rgb_yielded_app[0] = '\0';
        }
        if (g_rgb_hw_owned || g_rgb_need_reassert) {
            rgb_restore_stock(0);
            rgb_apply_scales(g_rgb_brightness);
            rgb_resume_led_daemon();
            g_rgb_need_reassert = 0;
            g_rgb_visual_rev++;
        }
        rgb_fill_live_solid(88, 166, 255);
        g_rgb_live.hw_enabled = (g_rgb_brightness > 0);
        g_rgb_live.cutoff_active = 0;
        g_rgb_live.yielded_to_ext = 0;
        g_rgb_live.yielded_app[0] = '\0';
        g_rgb_live.chaser_step = -1;
        g_rgb_live.pwr_led_override = 0;
        snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                 "原厂默认灯效 (电量 %d%%)", bat_pct >= 0 ? bat_pct : 0);
        g_rgb_live.visual_rev = g_rgb_visual_rev;
        return;
    }

    /* Zero-whitelist background yield & auto-reclaim */
    if (!in_fg && g_rgb_bg_yield) {
        if (g_rgb_yielded) {
            rgb_poll_yield_release(now_ms);
            if (g_rgb_yielded) {
                g_rgb_live.yielded_to_ext = 1;
                snprintf(g_rgb_live.yielded_app, sizeof(g_rgb_live.yielded_app),
                         "%s", g_rgb_yielded_app);
                g_rgb_live.pwr_led_override = 0;
                snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                         "后台已礼让: %s", g_rgb_yielded_app);
                g_rgb_live.visual_rev = g_rgb_visual_rev;
                return;
            }
        } else if (g_rgb_hw_owned && !g_rgb_need_reassert) {
            if (rgb_probe_external_override(now_ms)) {
                g_rgb_live.yielded_to_ext = 1;
                snprintf(g_rgb_live.yielded_app, sizeof(g_rgb_live.yielded_app),
                         "%s", g_rgb_yielded_app);
                g_rgb_live.pwr_led_override = 0;
                snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                         "后台已礼让: %s", g_rgb_yielded_app);
                g_rgb_live.visual_rev = g_rgb_visual_rev;
                return;
            }
        }
    } else if (g_rgb_hw_owned && !g_rgb_need_reassert && (now_ms - g_rgb_last_probe_ms) >= 1500u) {
        /* Foreground or force-takeover periodic self-heal against external drift */
        g_rgb_last_probe_ms = now_ms;
        char fx[8] = "", anim[8] = "", en[8] = "";
        int fx_on   = (sysfs_read("/sys/class/led_anim/effect_enable", fx, sizeof(fx)) && fx[0] != '0');
        int anim_on = (sysfs_read("/sys/class/led_anim/anim_frames_enable", anim, sizeof(anim)) && anim[0] != '0');
        int en_on   = (sysfs_read("/sys/class/led_anim/enable", en, sizeof(en)) && en[0] != '0');
        if (fx_on || anim_on || (en_on != g_rgb_hw_lit)) {
            g_rgb_need_reassert = 1;
        }
    }

    g_rgb_live.yielded_to_ext = 0;
    g_rgb_live.yielded_app[0] = '\0';
    g_rgb_live.cutoff_active  = g_rgb_cutoff_active;

    /* Case 1: Low-battery auto-cutoff or explicit RGB_MODE_OFF (preserve max_scale!) */
    int want_off = g_rgb_cutoff_active || (g_rgb_mode == RGB_MODE_OFF) || (g_rgb_brightness <= 0);
    if (want_off) {
        pmic_chgled_set_override(0, CHGLED_AUTO);
        if (!g_rgb_hw_owned || g_rgb_hw_lit || g_rgb_need_reassert) {
            uint8_t zr[BRICK_RGB_LED_COUNT] = {0};
            uint8_t zg[BRICK_RGB_LED_COUNT] = {0};
            uint8_t zb[BRICK_RGB_LED_COUNT] = {0};
            rgb_pause_led_daemon();
            rgb_disable_stock_fx(1);
            rgb_write_frame_rgb(zr, zg, zb, 1);
            sysfs_write("/sys/class/led_anim/enable", "0");
            g_rgb_hw_owned = 1;
            g_rgb_hw_lit = 0;
            g_rgb_dirty = 1;
            g_rgb_need_reassert = 0;
            g_rgb_visual_rev++;
        }
        rgb_fill_live_solid(0, 0, 0);
        g_rgb_live.hw_enabled = 0;
        g_rgb_live.chaser_step = -1;
        g_rgb_live.pwr_led_override = 0;
        if (g_rgb_cutoff_active) {
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "低电自动熄灭 (电量 %d%% <= %d%%)", bat_pct, g_rgb_bat_cutoff);
        } else {
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text), "RGB 氛围灯已关闭");
        }
        g_rgb_live.visual_rev = g_rgb_visual_rev;
        return;
    }

    /* Case 2: Active lit RGB modes */
    int force_hw = (!g_rgb_hw_owned || !g_rgb_hw_lit || g_rgb_need_reassert);
    if (force_hw) {
        rgb_pause_led_daemon();
        rgb_apply_scales(g_rgb_brightness);
        rgb_disable_stock_fx(1);
        g_rgb_hw_owned = 1;
        g_rgb_hw_lit = 1;
        g_rgb_dirty = 1;
        g_rgb_need_reassert = 0;
    }

    uint8_t r[BRICK_RGB_LED_COUNT] = {0};
    uint8_t g[BRICK_RGB_LED_COUNT] = {0};
    uint8_t b[BRICK_RGB_LED_COUNT] = {0};
    int should_write = force_hw;
    int pwr_ov = 0;
    g_rgb_live.chaser_step = -1;

    switch (g_rgb_mode) {
    case RGB_MODE_WHITE:
    case RGB_MODE_RED:
    case RGB_MODE_GREEN:
    case RGB_MODE_BLUE: {
        pmic_chgled_set_override(0, CHGLED_AUTO);
        uint8_t cr = (g_rgb_mode == RGB_MODE_WHITE || g_rgb_mode == RGB_MODE_RED)   ? 255 : 0;
        uint8_t cg = (g_rgb_mode == RGB_MODE_WHITE || g_rgb_mode == RGB_MODE_GREEN) ? 255 : 0;
        uint8_t cb = (g_rgb_mode == RGB_MODE_WHITE || g_rgb_mode == RGB_MODE_BLUE)  ? 255 : 0;
        for (int i = 0; i < BRICK_RGB_LED_COUNT; i++) { r[i] = cr; g[i] = cg; b[i] = cb; }
        snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                 "常亮测试: %s (亮度 %d)", platform_rgb_mode_name(g_rgb_mode), g_rgb_brightness);
        break;
    }

    case RGB_MODE_MARQUEE: {
        static const uint32_t FG_IV[3] = { 120u, 75u, 45u };
        uint32_t iv = FG_IV[g_rgb_speed % RGB_SPEED_COUNT];
        if (!in_fg) iv = (iv * 3u) / 2u;

        if (force_hw || g_rgb_last_anim_ms == 0 || (now_ms - g_rgb_last_anim_ms) >= iv) {
            g_rgb_last_anim_ms = now_ms;
            g_marquee_phase += 16.0f;
            if (g_marquee_phase >= 360.0f) g_marquee_phase -= 360.0f;
            should_write = 1;
        }
        /* Physical chase order around body: Top 0..7 -> R1/R2 12..13 -> F2/F1 8..9 -> L2/L1 11..10 */
        static const int ORDER[BRICK_RGB_LED_COUNT] = {
            0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 8, 9, 11, 10
        };
        for (int k = 0; k < BRICK_RGB_LED_COUNT; k++) {
            int idx = ORDER[k];
            float hue = g_marquee_phase + (float)k * (360.0f / (float)BRICK_RGB_LED_COUNT);
            float wave = 0.5f + 0.5f * cosf((hue - g_marquee_phase * 2.0f) * 3.14159265f / 180.0f);
            float val = 0.30f + 0.70f * (wave * wave);
            hsv_to_rgb(hue, 1.0f, val, &r[idx], &g[idx], &b[idx]);
        }
        if (g_rgb_pwrled_sync && has_5v_rail) {
            ChgLedMode pm = (g_rgb_speed == RGB_SPEED_SLOW) ? CHGLED_BREATH
                          : ((g_rgb_speed == RGB_SPEED_FAST) ? CHGLED_BLINK_4HZ : CHGLED_BLINK_1HZ);
            pmic_chgled_set_override(1, pm);
            pwr_ov = 3;
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "彩虹跑马测试 (14 RGB + 电源灯联动)");
        } else {
            pmic_chgled_set_override(0, CHGLED_AUTO);
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     g_rgb_pwrled_sync
                     ? "彩虹跑马测试 (电源灯需 5V 供电)"
                     : "彩虹跑马测试 (仅 14 RGB)");
        }
        break;
    }

    case RGB_MODE_CHASER: {
        static const uint32_t STEP_IV[3] = { 460u, 260u, 140u };
        static const char *PASS_NAME[4]  = { "白", "红", "绿", "蓝" };
        static const uint8_t PASS_RGB[4][3] = {
            { 255, 255, 255 }, { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }
        };
        int total_steps = (g_rgb_pwrled_sync && has_5v_rail) ? 16 : BRICK_RGB_LED_COUNT;
        if (g_chaser_step >= total_steps) g_chaser_step = 0;

        uint32_t iv = STEP_IV[g_rgb_speed % RGB_SPEED_COUNT];
        if (!in_fg) iv = (iv * 3u) / 2u;

        if (force_hw || g_rgb_last_anim_ms == 0) {
            g_rgb_last_anim_ms = now_ms;
            should_write = 1;
        } else if ((now_ms - g_rgb_last_anim_ms) >= iv) {
            g_rgb_last_anim_ms = now_ms;
            g_chaser_step++;
            if (g_chaser_step >= total_steps) {
                g_chaser_step = 0;
                g_chaser_pass = (g_chaser_pass + 1) % 4;
            }
            should_write = 1;
        }

        if (g_chaser_step < BRICK_RGB_LED_COUNT) {
            r[g_chaser_step] = PASS_RGB[g_chaser_pass][0];
            g[g_chaser_step] = PASS_RGB[g_chaser_pass][1];
            b[g_chaser_step] = PASS_RGB[g_chaser_pass][2];
            pmic_chgled_set_override(0, CHGLED_AUTO);
            pwr_ov = 0;
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "巡检 #%02d %s [%s色通道]",
                     g_chaser_step + 1, platform_rgb_led_name(g_chaser_step),
                     PASS_NAME[g_chaser_pass]);
        } else if (g_chaser_step == 14) {
            pmic_chgled_set_override(1, CHGLED_GREEN);
            pwr_ov = 1;
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "巡检 #15 电源键双色灯 [绿灯 0x06]");
        } else {
            pmic_chgled_set_override(1, CHGLED_RED);
            pwr_ov = 2;
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "巡检 #16 电源键双色灯 [红灯 0x36]");
        }
        g_rgb_live.chaser_step = g_chaser_step;
        g_rgb_live.chaser_pass = g_chaser_pass;
        break;
    }

    case RGB_MODE_BAT_SOLID:
    case RGB_MODE_BAT_BAR: {
        pmic_chgled_set_override(0, CHGLED_AUTO);
        int cap = (bat_pct >= 0) ? bat_pct : 50;
        int is_breathing = (charging && cap < 100 && g_rgb_charge_breath);
        float breath_k = 1.0f;

        if (is_breathing) {
            uint32_t iv = in_fg ? 90u : 130u;
            if (force_hw || g_rgb_last_anim_ms == 0 || (now_ms - g_rgb_last_anim_ms) >= iv) {
                g_rgb_last_anim_ms = now_ms;
                should_write = 1;
            }
            /* Smooth ~2.8s cosine breath (0.22..1.00) */
            float ph = (float)(now_ms % 2800u) * (6.2831853f / 2800.0f);
            breath_k = 0.22f + 0.78f * (0.5f - 0.5f * cosf(ph));
        } else {
            if (force_hw || (now_ms - g_rgb_last_anim_ms) >= 500u) {
                g_rgb_last_anim_ms = now_ms;
                should_write = 1;
            }
        }

        if (g_rgb_mode == RGB_MODE_BAT_SOLID) {
            uint8_t br = 0, bg = 0, bb = 0;
            if (!discharging && cap >= 100) {
                br = 0; bg = 255; bb = 80;
            } else {
                platform_rgb_battery_color(cap, &br, &bg, &bb);
            }
            uint8_t sr = (uint8_t)((float)br * breath_k + 0.5f);
            uint8_t sg = (uint8_t)((float)bg * breath_k + 0.5f);
            uint8_t sb = (uint8_t)((float)bb * breath_k + 0.5f);
            for (int i = 0; i < BRICK_RGB_LED_COUNT; i++) { r[i] = sr; g[i] = sg; b[i] = sb; }
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "电量全灯 %d%% %s (#%02X%02X%02X)",
                     cap, is_breathing ? "充电呼吸" : (discharging ? "放电" : "已满"),
                     br, bg, bb);
        } else {
            platform_rgb_compute_bat_bar(cap, breath_k, r, g, b);
            int lit_cnt = (cap * 8 + 50) / 100;
            if (cap > 0 && lit_cnt == 0) lit_cnt = 1;
            snprintf(g_rgb_live.status_text, sizeof(g_rgb_live.status_text),
                     "电量顶条 %d%% (%d/8颗) %s",
                     cap, lit_cnt, is_breathing ? "充电呼吸" : (discharging ? "放电" : "已满"));
        }
        break;
    }

    default:
        break;
    }

    if (should_write) {
        int vis_changed = force_hw ||
                          memcmp(g_rgb_live.r, r, BRICK_RGB_LED_COUNT) != 0 ||
                          memcmp(g_rgb_live.g, g, BRICK_RGB_LED_COUNT) != 0 ||
                          memcmp(g_rgb_live.b, b, BRICK_RGB_LED_COUNT) != 0 ||
                          g_rgb_live.pwr_led_override != pwr_ov;
        rgb_write_frame_rgb(r, g, b, force_hw);
        memcpy(g_rgb_live.r, r, BRICK_RGB_LED_COUNT);
        memcpy(g_rgb_live.g, g, BRICK_RGB_LED_COUNT);
        memcpy(g_rgb_live.b, b, BRICK_RGB_LED_COUNT);
        g_rgb_live.hw_enabled = 1;
        g_rgb_live.pwr_led_override = pwr_ov;
        if (vis_changed) g_rgb_visual_rev++;
    }
    g_rgb_live.visual_rev = g_rgb_visual_rev;
}

void platform_rgb_get_live_state(RgbLiveState *out) {
    if (!out) return;
    *out = g_rgb_live;
}

static void rgb_apply_interactive(void) {
    g_rgb_need_reassert = 1;
    g_rgb_visual_rev++;
    if (g_rgb_have_ctx) {
        platform_rgb_tick(platform_now_ms(), g_rgb_ctx_bat, g_rgb_ctx_chg,
                          g_rgb_ctx_dis, g_rgb_ctx_5v, g_rgb_ctx_fg);
    }
}

void platform_rgb_set_mode(RgbTestMode mode) {
    if (mode < 0 || mode >= RGB_MODE_COUNT) mode = RGB_MODE_STOCK;
    g_rgb_mode = mode;
    if (!platform_rgb_is_test_mode(mode)) {
        g_rgb_persist_mode = mode;
    }
    if (g_rgb_mode != RGB_MODE_OFF && g_rgb_mode != RGB_MODE_STOCK && g_rgb_brightness == 0) {
        g_rgb_brightness = 64;
    }
    g_marquee_phase = 0.0f;
    g_chaser_step = 0;
    g_chaser_pass = 0;
    g_rgb_last_anim_ms = 0;
    if (g_rgb_yielded) rgb_exit_yield();
    rgb_apply_interactive();
}

RgbTestMode platform_rgb_get_mode(void) {
    return g_rgb_mode;
}

const char *platform_rgb_mode_name(RgbTestMode mode) {
    switch (mode) {
    case RGB_MODE_STOCK:     return "原厂默认";
    case RGB_MODE_OFF:       return "关闭";
    case RGB_MODE_WHITE:     return "纯白";
    case RGB_MODE_RED:       return "纯红";
    case RGB_MODE_GREEN:     return "纯绿";
    case RGB_MODE_BLUE:      return "纯蓝";
    case RGB_MODE_MARQUEE:   return "彩虹跑马(测)";
    case RGB_MODE_CHASER:    return "逐颗巡检(测)";
    case RGB_MODE_BAT_SOLID: return "电量变色(全)";
    case RGB_MODE_BAT_BAR:   return "电量进度(顶)";
    default:                 return "原厂默认";
    }
}

int platform_rgb_get_brightness(void) {
    rgb_backup_once();
    return g_rgb_brightness;
}

void platform_rgb_set_brightness(int scale) {
    rgb_backup_once();
    if (scale < 0) scale = 0;
    if (scale > 255) scale = 255;
    g_rgb_brightness = scale;
    if (scale == 0 && g_rgb_mode != RGB_MODE_STOCK && !platform_rgb_is_test_mode(g_rgb_mode)) {
        g_rgb_mode = RGB_MODE_OFF;
        g_rgb_persist_mode = RGB_MODE_OFF;
    } else if (scale > 0 && g_rgb_mode == RGB_MODE_OFF) {
        g_rgb_mode = RGB_MODE_WHITE;
        g_rgb_persist_mode = RGB_MODE_WHITE;
    }
    rgb_apply_interactive();
}

int platform_rgb_get_bat_cutoff(void) {
    return g_rgb_bat_cutoff;
}

void platform_rgb_set_bat_cutoff(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 80) pct = 80;
    g_rgb_bat_cutoff = pct;
    rgb_apply_interactive();
}

int platform_rgb_get_charge_breath(void) {
    return g_rgb_charge_breath;
}

void platform_rgb_set_charge_breath(int enabled) {
    g_rgb_charge_breath = (enabled != 0);
    g_rgb_last_anim_ms = 0;
    rgb_apply_interactive();
}

RgbAnimSpeed platform_rgb_get_speed(void) {
    return g_rgb_speed;
}

void platform_rgb_set_speed(RgbAnimSpeed spd) {
    if (spd < 0 || spd >= RGB_SPEED_COUNT) spd = RGB_SPEED_NORMAL;
    g_rgb_speed = spd;
    g_rgb_last_anim_ms = 0;
    rgb_apply_interactive();
}

const char *platform_rgb_speed_name(RgbAnimSpeed spd) {
    switch (spd) {
    case RGB_SPEED_SLOW:   return "慢";
    case RGB_SPEED_NORMAL: return "中";
    case RGB_SPEED_FAST:   return "快";
    default:               return "中";
    }
}

int platform_rgb_get_pwrled_sync(void) {
    return g_rgb_pwrled_sync;
}

void platform_rgb_set_pwrled_sync(int enabled) {
    g_rgb_pwrled_sync = (enabled != 0);
    if (!g_rgb_pwrled_sync) {
        pmic_chgled_set_override(0, CHGLED_AUTO);
    }
    rgb_apply_interactive();
}

int platform_rgb_get_bg_yield(void) {
    return g_rgb_bg_yield;
}

void platform_rgb_set_bg_yield(int enabled) {
    g_rgb_bg_yield = (enabled != 0);
    if (!g_rgb_bg_yield && g_rgb_yielded) {
        rgb_exit_yield();
    }
    rgb_apply_interactive();
}

/* ---- Local Config Persistence (./led_config.ini, atomic write on change only) ---- */

void platform_rgb_config_load(const char *path) {
    const char *p = (path && path[0]) ? path : LED_DEFAULT_CFG_PATH;
    FILE *f = fopen(p, "r");
    if (!f) return;

    char line[128];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == ';' || line[0] == '\n' || line[0] == '\r') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        key[strcspn(key, " \t\r\n")] = '\0';
        int v = atoi(val);

        if (strcmp(key, "rgb_mode") == 0) {
            if (v >= 0 && v < RGB_MODE_COUNT && !platform_rgb_is_test_mode((RgbTestMode)v)) {
                g_rgb_mode = (RgbTestMode)v;
                g_rgb_persist_mode = g_rgb_mode;
            }
        } else if (strcmp(key, "rgb_brightness") == 0) {
            if (v < 0) v = 0;
            if (v > 255) v = 255;
            g_rgb_brightness = v;
        } else if (strcmp(key, "bat_cutoff_pct") == 0) {
            if (v < 0) v = 0;
            if (v > 80) v = 80;
            g_rgb_bat_cutoff = v;
        } else if (strcmp(key, "bat_charge_breath") == 0) {
            g_rgb_charge_breath = (v != 0);
        } else if (strcmp(key, "marquee_speed") == 0) {
            if (v >= 0 && v < RGB_SPEED_COUNT) g_rgb_speed = (RgbAnimSpeed)v;
        } else if (strcmp(key, "marquee_pwrled_sync") == 0) {
            g_rgb_pwrled_sync = (v != 0);
        } else if (strcmp(key, "bg_yield") == 0) {
            g_rgb_bg_yield = (v != 0);
        }
    }
    fclose(f);
    g_rgb_need_reassert = 1;
    g_rgb_visual_rev++;
}

int platform_rgb_config_save(const char *path) {
    const char *p = (path && path[0]) ? path : LED_DEFAULT_CFG_PATH;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;

    RgbTestMode save_mode = platform_rgb_is_test_mode(g_rgb_mode)
                          ? g_rgb_persist_mode : g_rgb_mode;
    int rc = fprintf(f,
                     "# PowerTunerBrick LED Configuration\n"
                     "rgb_mode=%d\n"
                     "rgb_brightness=%d\n"
                     "bat_cutoff_pct=%d\n"
                     "bat_charge_breath=%d\n"
                     "marquee_speed=%d\n"
                     "marquee_pwrled_sync=%d\n"
                     "bg_yield=%d\n",
                     (int)save_mode,
                     g_rgb_brightness,
                     g_rgb_bat_cutoff,
                     g_rgb_charge_breath,
                     (int)g_rgb_speed,
                     g_rgb_pwrled_sync,
                     g_rgb_bg_yield);
    if (fflush(f) != 0 || fclose(f) != 0 || rc < 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, p) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* ---------------- Init & Shutdown ---------------- */

void platform_init(void) {
    int cur = platform_disp_get_brightness();
    if (cur > 0) {
        g_bl_orig = cur;
        g_bl_target = cur;
    }
    memset(&g_rgb_live, 0, sizeof(g_rgb_live));
    g_rgb_live.chaser_step = -1;
    cpu_backup_state();
    thermal_backup_once();
    rgb_backup_once();
    platform_js0_open();
}

void platform_shutdown(void) {
    platform_stress_set_threads(0);
    /* 先恢复原厂电压，再恢复 CPU 频率与全部 4 核心 */
    if (g_cpu_uv_steps > 0 && g_cpu_have_stock_reg0) {
        tcs4838_write_reg0(g_cpu_stock_reg0);
        g_cpu_uv_steps = 0;
        sleep_ms_plat(5);
    }
    if (g_cpu_online_target != 4) {
        cpu_cores_set_internal(4);
    }
    if (g_cpu_freq_step != 0) {
        cpu_freq_set_step_internal(0);
    }
    if (g_thermal_mode != THERMAL_STOCK) {
        thermal_set_mode_internal(THERMAL_STOCK);
    }
    g_tune_preset = TUNE_PRESET_STOCK;
    pmic_chgled_set_override(0, CHGLED_AUTO);
    if (g_rgb_dirty || g_rgb_hw_owned) {
        rgb_restore_stock(1);
        g_rgb_dirty = 0;
    }
    rgb_resume_led_daemon();
    g_screen_off = 0;
    platform_disp_set_brightness(g_bl_orig > 0 ? g_bl_orig : 128);
    apply_keep_awake_hw(0);
    platform_overlay_grab_stop();
    platform_js0_close();
}
