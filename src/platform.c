#define _POSIX_C_SOURCE 200809L

#include "platform.h"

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

/* RGB LED backup & test */
static const char *LED_ZONES[4]     = { "m", "f1", "f2", "lr" };
static const char *LED_ALL_ZONES[6] = { "m", "f1", "f2", "lr", "l", "r" };
static const char *LED_SCALES[3]    = { "max_scale", "max_scale_f1f2", "max_scale_lr" };
static RgbTestMode g_rgb_mode = RGB_MODE_STOCK;
static int         g_rgb_inited = 0;
static int         g_rgb_dirty = 0;
static int         g_rgb_brightness = 64;
static char        g_rgb_saved_hex[4][16];
static int         g_rgb_saved_fx[4];
static int         g_rgb_saved_scale[3] = { -1, -1, -1 };
static int         g_rgb_saved_anim_en = -1;
static int         g_rgb_saved_en = 1;
static int         g_rgb_saved_fx_en = 1;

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

/* ---------------- RGB Ambient LED Switch & Brightness ---------------- */

static void rgb_disable_stock_fx(void) {
    sysfs_write("/sys/class/led_anim/anim_frames_enable", "0");
    sysfs_write("/sys/class/led_anim/effect_enable", "0");
    sysfs_write("/sys/class/led_anim/enable", "1");
    for (int z = 0; z < 6; z++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_%s", LED_ALL_ZONES[z]);
        sysfs_write(p, "0");
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_cycles_%s", LED_ALL_ZONES[z]);
        sysfs_write(p, "0");
        snprintf(p, sizeof(p), "/sys/class/led_anim/effect_duration_%s", LED_ALL_ZONES[z]);
        sysfs_write(p, "0");
    }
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

static void rgb_write_solid_hex(const char *rrggbb) {
    char frame[256];
    int pos = 0;
    for (int i = 0; i < 23 && pos + 8 < (int)sizeof(frame); i++) {
        pos += snprintf(frame + pos, sizeof(frame) - (size_t)pos, "%s ", rrggbb);
    }
    sysfs_write("/sys/class/led_anim/frame_hex", frame);
}

static void rgb_restore_stock(int restore_scales) {
    if (!g_rgb_inited) return;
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
}

static void rgb_apply_current(void) {
    rgb_backup_once();
    g_rgb_dirty = 1;
    switch (g_rgb_mode) {
    case RGB_MODE_STOCK:
        rgb_restore_stock(0);
        rgb_apply_scales(g_rgb_brightness);
        break;
    case RGB_MODE_OFF:
        rgb_disable_stock_fx();
        rgb_write_solid_hex("000000");
        sysfs_write("/sys/class/led_anim/enable", "0");
        break;
    case RGB_MODE_WHITE:
    case RGB_MODE_RED:
    case RGB_MODE_GREEN:
    case RGB_MODE_BLUE: {
        int sc = (g_rgb_brightness > 0) ? g_rgb_brightness : 64;
        g_rgb_brightness = sc;
        rgb_apply_scales(sc);
        rgb_disable_stock_fx();
        const char *hex = "FFFFFF";
        if (g_rgb_mode == RGB_MODE_RED)   hex = "FF0000";
        if (g_rgb_mode == RGB_MODE_GREEN) hex = "00FF00";
        if (g_rgb_mode == RGB_MODE_BLUE)  hex = "0000FF";
        rgb_write_solid_hex(hex);
        break;
    }
    default:
        break;
    }
}

void platform_rgb_set_mode(RgbTestMode mode) {
    if (mode < 0 || mode >= RGB_MODE_COUNT) mode = RGB_MODE_STOCK;
    g_rgb_mode = mode;
    rgb_apply_current();
}

RgbTestMode platform_rgb_get_mode(void) {
    return g_rgb_mode;
}

const char *platform_rgb_mode_name(RgbTestMode mode) {
    switch (mode) {
    case RGB_MODE_STOCK: return "默认";
    case RGB_MODE_OFF:   return "关闭";
    case RGB_MODE_WHITE: return "纯白";
    case RGB_MODE_RED:   return "纯红";
    case RGB_MODE_GREEN: return "纯绿";
    case RGB_MODE_BLUE:  return "纯蓝";
    default:             return "默认";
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
    if (scale == 0 && g_rgb_mode != RGB_MODE_STOCK) {
        g_rgb_mode = RGB_MODE_OFF;
    } else if (scale > 0 && g_rgb_mode == RGB_MODE_OFF) {
        g_rgb_mode = RGB_MODE_WHITE;
    }
    rgb_apply_current();
}

/* ---------------- Init & Shutdown ---------------- */

void platform_init(void) {
    int cur = platform_disp_get_brightness();
    if (cur > 0) {
        g_bl_orig = cur;
        g_bl_target = cur;
    }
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
    if (g_rgb_dirty) {
        rgb_restore_stock(1);
        g_rgb_dirty = 0;
    }
    g_screen_off = 0;
    platform_disp_set_brightness(g_bl_orig > 0 ? g_bl_orig : 128);
    apply_keep_awake_hw(0);
    platform_overlay_grab_stop();
    platform_js0_close();
}
