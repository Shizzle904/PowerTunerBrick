#define _POSIX_C_SOURCE 200809L

#include "pmic.h"

#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BAT_DIR "/sys/class/power_supply/axp2202-battery"
#define USB_DIR "/sys/class/power_supply/axp2202-usb"

static uint8_t    g_orig_reg1e = 0x94;
static uint8_t    g_orig_reg70 = 0x00;
static uint8_t    g_orig_regc0 = 0x33;
static int        g_have_orig_1e = 0;
static int        g_have_orig_70 = 0;
static int        g_have_orig_c0 = 0;
static int        g_pmic_writable = 0;
static int        g_usbc0_orig_host = 0;
static int        g_usbc0_modified = 0;
static ChgLedMode g_chgled_mode = CHGLED_AUTO;
static int        g_chgled_override_active = 0;
static ChgLedMode g_chgled_override_mode = CHGLED_AUTO;

/* EMA & slope calibration state (owned by sampler thread) */
static int      g_ema_init = 0;
static float    g_ema_curr = 0.0f;
static float    g_ema_pwr  = 0.0f;
static float    g_ema_tte  = 0.0f;

static int      g_slope_started = 0;
static int      g_slope_start_cap = 0;
static time_t   g_slope_start_ts = 0;
static float    g_slope_vbat_sum = 0.0f;
static int      g_slope_vbat_n   = 0;

/* Background sampler thread state */
static pthread_mutex_t       g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t             g_tid;
static int                   g_thread_started = 0;
static volatile sig_atomic_t g_thread_run = 0;
static PowerTelemetry        g_tel;
static float                 g_hist_pwr[HIST_CAP];
static float                 g_hist_vbat[HIST_CAP];
static float                 g_hist_cpu[HIST_CAP];
static int                   g_hist_head = 0;
static int                   g_hist_count = 0;
static int                   g_ctx_bl = 128;
static int                   g_ctx_screen_off = 0;
static int                   g_ctx_stress = 0;
static int                   g_ctx_fast = 1;
static int                   g_reset_req = 0;

/* CSV logging state */
static pthread_mutex_t g_csv_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE           *g_csv_fp = NULL;
static char            g_csv_path[256] = "";
static time_t          g_csv_start_ts = 0;
static int             g_csv_tick = 0;

static int sysfs_read_str_nb(const char *path, char *out, size_t n) {
    if (!out || n == 0) return -1;
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t nr = read(fd, out, n - 1);
    close(fd);
    if (nr <= 0) {
        out[0] = '\0';
        return -1;
    }
    out[nr] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    return 0;
}

static int sysfs_read_int_nb(const char *path, int *out) {
    char buf[64];
    if (sysfs_read_str_nb(path, buf, sizeof(buf)) != 0) return -1;
    *out = atoi(buf);
    return 0;
}

static int sysfs_write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t len = strlen(val);
    ssize_t wr = write(fd, val, len);
    close(fd);
    return (wr == (ssize_t)len) ? 0 : -1;
}

int pmic_read_reg(uint8_t reg, uint8_t *out) {
    if (!out) return -1;
    FILE *f = fopen(AXP2202_REGMAP_PATH, "r");
    if (!f) return -1;
    char line[64];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned int r = 0, v = 0;
        if (sscanf(line, "%x: %x", &r, &v) == 2 && r == (unsigned int)reg) {
            *out = (uint8_t)(v & 0xFFu);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found ? 0 : -1;
}

int pmic_write_reg(uint8_t reg, uint8_t val) {
    FILE *f = fopen(AXP2202_REGMAP_PATH, "w");
    if (!f) return -1;
    int rc = fprintf(f, "%02x %02x\n", (unsigned int)reg, (unsigned int)val);
    if (fclose(f) != 0 || rc < 0) return -1;
    return 0;
}

static void read_regmap_snapshot(uint8_t regs[256], uint8_t valid[256]) {
    memset(valid, 0, 256);
    FILE *f = fopen(AXP2202_REGMAP_PATH, "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        unsigned int r = 0, v = 0;
        if (sscanf(line, "%x: %x", &r, &v) == 2 && r < 256u) {
            regs[r] = (uint8_t)(v & 0xFFu);
            valid[r] = 1;
        }
    }
    fclose(f);
}

void pmic_init(void) {
    if (pmic_read_reg(AXP2202_REG_BOOST_CTRL, &g_orig_reg1e) == 0) g_have_orig_1e = 1;
    if (pmic_read_reg(AXP2202_REG_CHGLED, &g_orig_reg70) == 0)     g_have_orig_70 = 1;
    if (pmic_read_reg(AXP2202_REG_ADC_EN, &g_orig_regc0) == 0)     g_have_orig_c0 = 1;

    if (g_have_orig_c0 && pmic_write_reg(AXP2202_REG_ADC_EN, (uint8_t)(g_orig_regc0 | 0x0Cu)) == 0) {
        g_pmic_writable = 1;
    }
    char role[24] = "";
    if (sysfs_read_str_nb("/sys/devices/platform/soc/usbc0/otg_role", role, sizeof(role)) == 0 &&
        strcmp(role, "usb_host") == 0) {
        g_usbc0_orig_host = 1;
    }
}

static void sleep_ms_pmic(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void trigger_sysfs_read(const char *path) {
    char tmp[64];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t r = read(fd, tmp, sizeof(tmp));
        (void)r;
        close(fd);
    }
}

static uint8_t chgled_mode_to_reg(ChgLedMode mode) {
    switch (mode) {
    case CHGLED_AUTO:      return g_orig_reg70; /* 0x00: 自动 */
    case CHGLED_GREEN:     return 0x06;         /* Hi-Z -> 互补绿灯常亮 */
    case CHGLED_RED:       return 0x36;         /* Low  -> 红灯常亮 */
    case CHGLED_BLINK_1HZ: return 0x16;         /* 1Hz  -> 红绿慢闪 */
    case CHGLED_BLINK_4HZ: return 0x26;         /* 4Hz  -> 红绿快闪 */
    case CHGLED_BREATH:    return 0x43;         /* PWM  -> 红绿呼吸 */
    default:               return g_orig_reg70;
    }
}

int pmic_set_chgled(ChgLedMode mode) {
    if (!g_pmic_writable) return -1;
    if (mode < 0 || mode >= CHGLED_COUNT) mode = CHGLED_AUTO;
    uint8_t val = chgled_mode_to_reg(mode);
    int rc = pmic_write_reg(AXP2202_REG_CHGLED, val);
    if (rc == 0) {
        g_chgled_mode = mode;
        g_chgled_override_active = 0;
        pthread_mutex_lock(&g_mu);
        g_tel.reg_70 = val;
        pthread_mutex_unlock(&g_mu);
    }
    return rc;
}

int pmic_chgled_set_override(int active, ChgLedMode temp_mode) {
    if (!g_pmic_writable) return -1;
    if (active) {
        if (temp_mode < 0 || temp_mode >= CHGLED_COUNT) temp_mode = CHGLED_AUTO;
        if (g_chgled_override_active && g_chgled_override_mode == temp_mode) {
            return 0;
        }
        uint8_t val = chgled_mode_to_reg(temp_mode);
        int rc = pmic_write_reg(AXP2202_REG_CHGLED, val);
        if (rc == 0) {
            g_chgled_override_active = 1;
            g_chgled_override_mode = temp_mode;
            pthread_mutex_lock(&g_mu);
            g_tel.reg_70 = val;
            pthread_mutex_unlock(&g_mu);
        }
        return rc;
    } else {
        if (!g_chgled_override_active) return 0;
        uint8_t val = chgled_mode_to_reg(g_chgled_mode);
        int rc = pmic_write_reg(AXP2202_REG_CHGLED, val);
        g_chgled_override_active = 0;
        if (rc == 0) {
            pthread_mutex_lock(&g_mu);
            g_tel.reg_70 = val;
            pthread_mutex_unlock(&g_mu);
        }
        return rc;
    }
}

ChgLedMode pmic_get_chgled_mode(void) {
    return g_chgled_mode;
}

const char *pmic_chgled_mode_name(ChgLedMode mode) {
    switch (mode) {
    case CHGLED_AUTO:      return "自动 (0x00)";
    case CHGLED_GREEN:     return "绿灯常亮 (0x06)";
    case CHGLED_RED:       return "红灯常亮 (0x36)";
    case CHGLED_BLINK_1HZ: return "红绿慢闪 (0x16)";
    case CHGLED_BLINK_4HZ: return "红绿快闪 (0x26)";
    case CHGLED_BREATH:    return "红绿呼吸 (0x43)";
    default:               return "自动 (0x00)";
    }
}

int pmic_set_usbc0_host_5v(int enable) {
    if (enable) {
        int usb_on = 0;
        if (sysfs_read_int_nb(USB_DIR "/online", &usb_on) == 0 && usb_on != 0) {
            return -2; /* External charger plugged into bottom port — refuse! */
        }
        trigger_sysfs_read("/sys/devices/platform/soc/usbc0/usb_host");
        sleep_ms_pmic(250);
        if (sysfs_write_str("/sys/devices/platform/soc/usbc0/axp_5v", "1") != 0) {
            return -1;
        }
        g_usbc0_modified = 1;
        return 0;
    } else {
        sysfs_write_str("/sys/devices/platform/soc/usbc0/axp_5v", "0");
        sleep_ms_pmic(150);
        trigger_sysfs_read("/sys/devices/platform/soc/usbc0/usb_device");
        g_usbc0_modified = 1;
        return 0;
    }
}

void pmic_shutdown(void) {
    pmic_sampler_stop();
    pmic_csv_stop();
    /* 退出时无条件复原全部机器默认设定 */
    if (g_usbc0_modified && !g_usbc0_orig_host) {
        pmic_set_usbc0_host_5v(0);
    }
    if (!g_pmic_writable) return;

    if (g_have_orig_70) {
        pmic_write_reg(AXP2202_REG_CHGLED, g_orig_reg70);
    }
    if (g_have_orig_1e) {
        pmic_write_reg(AXP2202_REG_BOOST_CTRL, g_orig_reg1e);
    }
    if (g_have_orig_c0) {
        pmic_write_reg(AXP2202_REG_ADC_EN, g_orig_regc0);
    }
    unlink("/tmp/powertuner_keep_otg");
}

int pmic_set_otg_limit(OtgLimitLevel lvl) {
    if (!g_pmic_writable) return -1;
    if (lvl != OTG_LIM_500MA && lvl != OTG_LIM_900MA && lvl != OTG_LIM_1500MA) {
        return -1;
    }
    uint8_t cur = 0;
    if (pmic_read_reg(AXP2202_REG_BOOST_CTRL, &cur) != 0) return -1;
    uint8_t next = (uint8_t)((cur & ~0x03u) | ((uint8_t)lvl & 0x03u));
    int rc = pmic_write_reg(AXP2202_REG_BOOST_CTRL, next);
    if (rc == 0) {
        pthread_mutex_lock(&g_mu);
        g_tel.reg_1e = next;
        pthread_mutex_unlock(&g_mu);
    }
    return rc;
}

int pmic_otg_limit_ma(uint8_t reg1e) {
    switch (reg1e & 0x03u) {
    case 0: return 500;
    case 1: return 900;
    case 2: return 1500;
    default: return 0;
    }
}

static int has_usb_audio_card(void) {
    DIR *d = opendir("/proc/asound");
    if (!d) return 0;
    struct dirent *de;
    int found = 0;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "card", 4) != 0) continue;
        char p[128];
        snprintf(p, sizeof(p), "/proc/asound/%.64s/usbid", de->d_name);
        if (access(p, F_OK) == 0) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

/* Dynamic regulator state paths */
static int  g_reg_paths_inited = 0;
static char g_reg_usb1_vbus[96]  = "/sys/class/regulator/regulator.1/state";
static char g_reg_vmid[96]       = "/sys/class/regulator/regulator.22/state";
static char g_reg_drivevbus[96]  = "/sys/class/regulator/regulator.23/state";
static char g_reg_cpu_uv[96]     = "/sys/class/regulator/regulator.2/microvolts";

static void discover_regulators_once(void) {
    if (g_reg_paths_inited) return;
    g_reg_paths_inited = 1;
    DIR *d = opendir("/sys/class/regulator");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "regulator.", 10) != 0) continue;
        char p_name[128], rname[64];
        snprintf(p_name, sizeof(p_name), "/sys/class/regulator/%.48s/name", de->d_name);
        if (sysfs_read_str_nb(p_name, rname, sizeof(rname)) != 0) continue;
        if (strcmp(rname, "usb1-vbus") == 0) {
            snprintf(g_reg_usb1_vbus, sizeof(g_reg_usb1_vbus),
                     "/sys/class/regulator/%.48s/state", de->d_name);
        } else if (strcmp(rname, "axp2202-vmid") == 0) {
            snprintf(g_reg_vmid, sizeof(g_reg_vmid),
                     "/sys/class/regulator/%.48s/state", de->d_name);
        } else if (strcmp(rname, "axp2202-drivevbus") == 0) {
            snprintf(g_reg_drivevbus, sizeof(g_reg_drivevbus),
                     "/sys/class/regulator/%.48s/state", de->d_name);
        } else if (strcmp(rname, "tcs4838-dcdc0") == 0) {
            snprintf(g_reg_cpu_uv, sizeof(g_reg_cpu_uv),
                     "/sys/class/regulator/%.48s/microvolts", de->d_name);
        }
    }
    closedir(d);
}

static void scan_usb_devices(PowerTelemetry *t) {
    t->usb_dev_count = 0;
    int audio_present = has_usb_audio_card();
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && t->usb_dev_count < 4) {
        const char *name = de->d_name;
        if (name[0] == '.' || strncmp(name, "usb", 3) == 0 || strchr(name, ':') != NULL) {
            continue;
        }
        char base[160], vid[16] = "", pid[16] = "";
        snprintf(base, sizeof(base), "/sys/bus/usb/devices/%.64s", name);
        char p_vid[192], p_pid[192];
        snprintf(p_vid, sizeof(p_vid), "%s/idVendor", base);
        snprintf(p_pid, sizeof(p_pid), "%s/idProduct", base);
        if (sysfs_read_str_nb(p_vid, vid, sizeof(vid)) != 0 ||
            sysfs_read_str_nb(p_pid, pid, sizeof(pid)) != 0) {
            continue;
        }

        UsbDevInfo *u = &t->usb_devs[t->usb_dev_count++];
        memset(u, 0, sizeof(*u));
        u->present = 1;
        snprintf(u->dev_id, sizeof(u->dev_id), "%.15s", name);
        snprintf(u->vid_pid, sizeof(u->vid_pid), "%.6s:%.6s", vid, pid);

        char linkbuf[256] = "";
        ssize_t ln = readlink(base, linkbuf, sizeof(linkbuf) - 1);
        if (ln > 0) {
            linkbuf[ln] = '\0';
            if (strstr(linkbuf, "5101") || strstr(linkbuf, "ehci0") || strstr(linkbuf, "ohci0")) {
                snprintf(u->port_label, sizeof(u->port_label), "底部OTG");
            } else {
                snprintf(u->port_label, sizeof(u->port_label), "顶部HOST");
            }
        } else {
            int bus = atoi(name);
            snprintf(u->port_label, sizeof(u->port_label), "%s",
                     (bus >= 3) ? "底部OTG" : "顶部HOST");
        }

        char tmp[192], val[128];
        snprintf(tmp, sizeof(tmp), "%s/product", base);
        if (sysfs_read_str_nb(tmp, val, sizeof(val)) == 0 && val[0]) {
            snprintf(u->product, sizeof(u->product), "%.63s", val);
        } else {
            snprintf(u->product, sizeof(u->product), "USB Device %s", u->vid_pid);
        }

        snprintf(tmp, sizeof(tmp), "%s/speed", base);
        if (sysfs_read_str_nb(tmp, val, sizeof(val)) == 0) {
            snprintf(u->speed, sizeof(u->speed), "%.15s", val);
        }

        snprintf(tmp, sizeof(tmp), "%s/bMaxPower", base);
        if (sysfs_read_str_nb(tmp, val, sizeof(val)) == 0) {
            u->max_power_ma = atoi(val);
        }
        u->is_audio = audio_present;
    }
    closedir(d);
}

static int count_online_cpus(void) {
    int cnt = 1;
    for (int i = 1; i < 4; i++) {
        char p[64];
        int v = 0;
        snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/online", i);
        if (sysfs_read_int_nb(p, &v) == 0 && v > 0) cnt++;
    }
    return cnt;
}

static int check_wifi_up(void) {
    glob_t g;
    int up = 0;
    if (glob("/sys/class/net/wl*/operstate", 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            char buf[32];
            if (sysfs_read_str_nb(g.gl_pathv[i], buf, sizeof(buf)) == 0 &&
                strcmp(buf, "up") == 0) {
                up = 1;
                break;
            }
        }
        globfree(&g);
    }
    return up;
}

static void collect_one_sample(PowerTelemetry *t, int cur_backlight, int screen_off) {
    memset(t, 0, sizeof(*t));
    t->charge_full_mah = 3000;
    t->pmic_writable = g_pmic_writable;
    t->backlight = screen_off ? 0 : cur_backlight;

    sysfs_read_int_nb(BAT_DIR "/capacity", &t->capacity);
    sysfs_read_int_nb(BAT_DIR "/charge_full", &t->charge_full_mah);
    if (t->charge_full_mah <= 0) t->charge_full_mah = 3000;

    int v_uv = 0;
    if (sysfs_read_int_nb(BAT_DIR "/voltage_now", &v_uv) == 0) {
        t->vbat_mv = v_uv / 1000;
    }
    sysfs_read_int_nb(BAT_DIR "/temp", &t->bat_temp_dc);
    sysfs_read_int_nb(BAT_DIR "/time_to_empty_now", &t->tte_sec);
    sysfs_read_int_nb(BAT_DIR "/time_to_full_now", &t->ttf_sec);
    sysfs_read_int_nb(BAT_DIR "/constant_charge_current", &t->ichg_ma);
    if (sysfs_read_str_nb(BAT_DIR "/status", t->status, sizeof(t->status)) != 0) {
        snprintf(t->status, sizeof(t->status), "Unknown");
    }
    sysfs_read_int_nb(USB_DIR "/online", &t->usb_online);

    t->discharging = (strcmp(t->status, "Discharging") == 0) ? 1 : 0;
    t->charging    = (strcmp(t->status, "Charging") == 0) ? 1 : 0;

    uint8_t regs[256], valid[256];
    read_regmap_snapshot(regs, valid);
    if (valid[AXP2202_REG_STATUS1])    t->reg_00 = regs[AXP2202_REG_STATUS1];
    if (valid[AXP2202_REG_STATUS2])    t->reg_01 = regs[AXP2202_REG_STATUS2];
    if (valid[AXP2202_REG_COMMON_CFG]) t->reg_10 = regs[AXP2202_REG_COMMON_CFG];
    if (valid[AXP2202_REG_DRIVEVBUS])  t->reg_13 = regs[AXP2202_REG_DRIVEVBUS];
    if (valid[AXP2202_REG_BOOST_EN])   t->reg_19 = regs[AXP2202_REG_BOOST_EN];
    if (valid[AXP2202_REG_BOOST_CTRL]) t->reg_1e = regs[AXP2202_REG_BOOST_CTRL];
    if (valid[AXP2202_REG_CHGLED])     t->reg_70 = regs[AXP2202_REG_CHGLED];
    if (valid[AXP2202_REG_ADC_EN])     t->reg_c0 = regs[AXP2202_REG_ADC_EN];

    if (valid[AXP2202_REG_VBUS_H] && valid[AXP2202_REG_VBUS_H + 1]) {
        t->vbus_mv = (((int)regs[AXP2202_REG_VBUS_H] << 8) | regs[AXP2202_REG_VBUS_H + 1]) & 0x3FFF;
    }
    if (valid[AXP2202_REG_VSYS_H] && valid[AXP2202_REG_VSYS_H + 1]) {
        t->vsys_mv = (((int)regs[AXP2202_REG_VSYS_H] << 8) | regs[AXP2202_REG_VSYS_H + 1]) & 0x3FFF;
    }
    if (g_pmic_writable && valid[AXP2202_REG_ADC_EN] && (t->reg_c0 & 0x0Cu) != 0x0Cu) {
        pmic_write_reg(AXP2202_REG_ADC_EN, (uint8_t)(t->reg_c0 | 0x0Cu));
    }

    if (t->tte_sec > 60 && t->capacity > 0 && t->vbat_mv > 2500) {
        float rem_mah = (float)t->charge_full_mah * ((float)t->capacity / 100.0f);
        float tte_h   = (float)t->tte_sec / 3600.0f;
        t->eq_current_ma = rem_mah / tte_h;
        t->eq_power_mw   = ((float)t->vbat_mv / 1000.0f) * t->eq_current_ma;

        if (!g_ema_init) {
            g_ema_curr = t->eq_current_ma;
            g_ema_pwr  = t->eq_power_mw;
            g_ema_tte  = (float)t->tte_sec;
            g_ema_init = 1;
        } else {
            const float alpha = 0.22f;
            g_ema_curr = g_ema_curr * (1.0f - alpha) + t->eq_current_ma * alpha;
            g_ema_pwr  = g_ema_pwr  * (1.0f - alpha) + t->eq_power_mw   * alpha;
            g_ema_tte  = g_ema_tte  * (1.0f - alpha) + (float)t->tte_sec * alpha;
        }
        t->ema_current_ma = g_ema_curr;
        t->ema_power_mw   = g_ema_pwr;
        t->ema_tte_sec    = g_ema_tte;
    }

    time_t now = time(NULL);
    if (t->discharging && t->capacity > 0 && t->vbat_mv > 2500) {
        if (!g_slope_started) {
            g_slope_started = 1;
            g_slope_start_cap = t->capacity;
            g_slope_start_ts = now;
            g_slope_vbat_sum = (float)t->vbat_mv / 1000.0f;
            g_slope_vbat_n = 1;
        } else {
            g_slope_vbat_sum += (float)t->vbat_mv / 1000.0f;
            g_slope_vbat_n++;
            int elapsed = (int)(now - g_slope_start_ts);
            int drop = g_slope_start_cap - t->capacity;
            t->slope_elapsed_s = elapsed;
            t->slope_drop_pct  = drop;
            if (elapsed >= 180 && drop >= 1) {
                float hrs = (float)elapsed / 3600.0f;
                float used_mah = (float)t->charge_full_mah * ((float)drop / 100.0f);
                float avg_ma = used_mah / hrs;
                float avg_v  = g_slope_vbat_sum / (float)g_slope_vbat_n;
                t->slope_power_mw = avg_ma * avg_v;
                float pct_per_sec = (float)drop / (float)elapsed;
                t->slope_tte_sec = (pct_per_sec > 1e-6f) ? ((float)t->capacity / pct_per_sec) : 0.0f;
                t->slope_valid = 1;
            }
        }
    } else {
        g_slope_started = 0;
    }

    sysfs_read_int_nb("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &t->cpu_cur_khz);
    if (sysfs_read_str_nb("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
                          t->cpu_gov, sizeof(t->cpu_gov)) != 0) {
        snprintf(t->cpu_gov, sizeof(t->cpu_gov), "unknown");
    }
    t->cpu_online_cnt = count_online_cpus();

    int ctemp = 0;
    if (sysfs_read_int_nb("/sys/class/thermal/thermal_zone0/temp", &ctemp) == 0) {
        t->cpu_temp_dc = ctemp / 100;
    }
    int gtemp = 0;
    if (sysfs_read_int_nb("/sys/class/thermal/thermal_zone1/temp", &gtemp) == 0) {
        t->gpu_temp_dc = gtemp / 100;
    }
    int t0 = 58000, t1 = 63000;
    if (sysfs_read_int_nb("/sys/class/thermal/thermal_zone0/trip_point_0_temp", &t0) == 0) {
        t->trip0_c = t0 / 1000;
    }
    if (sysfs_read_int_nb("/sys/class/thermal/thermal_zone0/trip_point_1_temp", &t1) == 0) {
        t->trip1_c = t1 / 1000;
    }

    int gpu_hz = 0;
    if (sysfs_read_int_nb("/sys/kernel/debug/clk/pll_gpu/clk_rate", &gpu_hz) == 0) {
        t->gpu_mhz = gpu_hz / 1000000;
    }
    /* Read-only GPU Utilisation from /sys/kernel/debug/pvr/status (NEVER write sunxi_gpu frequency!) */
    {
        char pbuf[512];
        if (sysfs_read_str_nb("/sys/kernel/debug/pvr/status", pbuf, sizeof(pbuf)) == 0) {
            const char *p = strstr(pbuf, "GPU Utilisation:");
            if (p) t->gpu_util_pct = atoi(p + 16);
        }
    }
    t->wifi_up = check_wifi_up();

    discover_regulators_once();
    sysfs_read_int_nb(g_reg_cpu_uv, &t->cpu_uv);
    char st[32] = "";
    if (sysfs_read_str_nb(g_reg_usb1_vbus, st, sizeof(st)) == 0) {
        t->usb1_vbus_en = (strcmp(st, "enabled") == 0) ? 1 : 0;
    }
    if (sysfs_read_str_nb(g_reg_vmid, st, sizeof(st)) == 0) {
        t->usbc0_vmid_en = (strcmp(st, "enabled") == 0) ? 1 : 0;
    }
    if (sysfs_read_str_nb(g_reg_drivevbus, st, sizeof(st)) == 0) {
        t->usbc0_drivevbus_en = (strcmp(st, "enabled") == 0) ? 1 : 0;
    }
    sysfs_read_int_nb("/sys/devices/platform/soc/usbc0/axp_5v", &t->usbc0_axp5v);
    if (sysfs_read_str_nb("/sys/devices/platform/soc/usbc0/otg_role",
                          t->usbc0_role, sizeof(t->usbc0_role)) != 0) {
        snprintf(t->usbc0_role, sizeof(t->usbc0_role), "unknown");
    }
    scan_usb_devices(t);
}

static void csv_append_internal(const PowerTelemetry *t, int screen_off, int stress_threads) {
    pthread_mutex_lock(&g_csv_mu);
    if (g_csv_fp) {
        long elapsed = (long)(time(NULL) - g_csv_start_ts);
        fprintf(g_csv_fp,
                "%ld,%s,%d,%d,%d,%d,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%d,%d,%d,%d,%d,%d\n",
                elapsed, t->status, t->capacity, t->vbat_mv, t->vsys_mv, t->vbus_mv,
                t->tte_sec, t->eq_current_ma, t->eq_power_mw, t->ema_power_mw,
                t->bat_temp_dc / 10.0f, t->cpu_temp_dc / 10.0f,
                t->cpu_cur_khz, t->cpu_online_cnt, t->backlight, screen_off,
                stress_threads, t->usb_dev_count);
        fflush(g_csv_fp);
    }
    pthread_mutex_unlock(&g_csv_mu);
}

static void *sampler_thread(void *arg) {
    (void)arg;
    uint32_t seq = 0;
    struct timespec ts = { 0, 100000000L };
    while (g_thread_run) {
        pthread_mutex_lock(&g_mu);
        int bl = g_ctx_bl;
        int soff = g_ctx_screen_off;
        int stress = g_ctx_stress;
        int fast = g_ctx_fast;
        int do_reset = g_reset_req;
        g_reset_req = 0;
        pthread_mutex_unlock(&g_mu);

        if (do_reset) {
            g_ema_init = 0;
            g_slope_started = 0;
            pthread_mutex_lock(&g_mu);
            g_hist_head = 0;
            g_hist_count = 0;
            pthread_mutex_unlock(&g_mu);
        }

        PowerTelemetry tmp;
        collect_one_sample(&tmp, bl, soff);
        tmp.seq = ++seq;

        pthread_mutex_lock(&g_mu);
        g_tel = tmp;
        g_hist_pwr[g_hist_head]  = tmp.ema_power_mw;
        g_hist_vbat[g_hist_head] = (float)tmp.vbat_mv;
        g_hist_cpu[g_hist_head]  = (float)tmp.cpu_cur_khz / 1000.0f;
        g_hist_head = (g_hist_head + 1) % HIST_CAP;
        if (g_hist_count < HIST_CAP) g_hist_count++;
        pthread_mutex_unlock(&g_mu);

        g_csv_tick++;
        if ((g_csv_tick % 2) == 0 && pmic_csv_is_active()) {
            csv_append_internal(&tmp, soff, stress);
        }

        int steps = fast ? 10 : 30;
        for (int i = 0; i < steps && g_thread_run; i++) {
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

void pmic_sampler_start(void) {
    if (g_thread_started) return;
    PowerTelemetry init_t;
    collect_one_sample(&init_t, g_ctx_bl, g_ctx_screen_off);
    init_t.seq = 1;
    pthread_mutex_lock(&g_mu);
    g_tel = init_t;
    g_hist_pwr[0]  = init_t.ema_power_mw;
    g_hist_vbat[0] = (float)init_t.vbat_mv;
    g_hist_cpu[0]  = (float)init_t.cpu_cur_khz / 1000.0f;
    g_hist_head = 1;
    g_hist_count = 1;
    pthread_mutex_unlock(&g_mu);

    g_thread_run = 1;
    if (pthread_create(&g_tid, NULL, sampler_thread, NULL) == 0) {
        g_thread_started = 1;
    }
}

void pmic_sampler_stop(void) {
    if (!g_thread_started) return;
    g_thread_run = 0;
    pthread_join(g_tid, NULL);
    g_thread_started = 0;
}

void pmic_sampler_set_context(int cur_backlight, int screen_off, int stress_threads, int fast_1hz) {
    pthread_mutex_lock(&g_mu);
    g_ctx_bl = cur_backlight;
    g_ctx_screen_off = screen_off;
    g_ctx_stress = stress_threads;
    g_ctx_fast = fast_1hz;
    pthread_mutex_unlock(&g_mu);
}

void pmic_sampler_get_snapshot(PowerTelemetry *out_tel,
                               float *out_hist_pwr, float *out_hist_vbat, float *out_hist_cpu_mhz,
                               int *out_head, int *out_count) {
    pthread_mutex_lock(&g_mu);
    if (out_tel)          *out_tel = g_tel;
    if (out_hist_pwr)     memcpy(out_hist_pwr, g_hist_pwr, sizeof(g_hist_pwr));
    if (out_hist_vbat)    memcpy(out_hist_vbat, g_hist_vbat, sizeof(g_hist_vbat));
    if (out_hist_cpu_mhz) memcpy(out_hist_cpu_mhz, g_hist_cpu, sizeof(g_hist_cpu));
    if (out_head)         *out_head = g_hist_head;
    if (out_count)        *out_count = g_hist_count;
    pthread_mutex_unlock(&g_mu);
}

void pmic_sampler_reset_history(void) {
    pthread_mutex_lock(&g_mu);
    g_reset_req = 1;
    g_hist_head = 0;
    g_hist_count = 0;
    pthread_mutex_unlock(&g_mu);
}

/* ---------------- CSV Logger ---------------- */

int pmic_csv_start(char *out_path, size_t out_sz) {
    pthread_mutex_lock(&g_csv_mu);
    if (g_csv_fp) {
        if (out_path && out_sz > 0) snprintf(out_path, out_sz, "%s", g_csv_path);
        pthread_mutex_unlock(&g_csv_mu);
        return 0;
    }
    mkdir("logs", 0755);
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    snprintf(g_csv_path, sizeof(g_csv_path),
             "logs/power_%04d%02d%02d_%02d%02d%02d.csv",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    g_csv_fp = fopen(g_csv_path, "w");
    if (!g_csv_fp) {
        pthread_mutex_unlock(&g_csv_mu);
        return -1;
    }
    g_csv_start_ts = now;
    fprintf(g_csv_fp,
            "elapsed_s,status,capacity_pct,vbat_mv,vsys_mv,vbus_mv,tte_s,eq_ma,eq_mw,ema_mw,"
            "bat_temp_c,cpu_temp_c,cpu_khz,cpu_cores,backlight,screen_off,stress_threads,usb_devs\n");
    fflush(g_csv_fp);
    if (out_path && out_sz > 0) snprintf(out_path, out_sz, "%s", g_csv_path);
    pthread_mutex_unlock(&g_csv_mu);
    return 0;
}

void pmic_csv_stop(void) {
    pthread_mutex_lock(&g_csv_mu);
    if (g_csv_fp) {
        fclose(g_csv_fp);
        g_csv_fp = NULL;
    }
    pthread_mutex_unlock(&g_csv_mu);
}

int pmic_csv_is_active(void) {
    pthread_mutex_lock(&g_csv_mu);
    int act = (g_csv_fp != NULL);
    pthread_mutex_unlock(&g_csv_mu);
    return act;
}
