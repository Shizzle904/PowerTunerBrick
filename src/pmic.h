#ifndef POWERTUNER_PMIC_H
#define POWERTUNER_PMIC_H

#include <stdint.h>
#include <stddef.h>

#define AXP2202_REGMAP_PATH     "/sys/kernel/debug/regmap/6-0034/registers"
#define AXP2202_REG_STATUS1     0x00
#define AXP2202_REG_STATUS2     0x01
#define AXP2202_REG_COMMON_CFG  0x10
#define AXP2202_REG_DRIVEVBUS   0x13
#define AXP2202_REG_BOOST_EN    0x19
#define AXP2202_REG_BOOST_CTRL  0x1E
#define AXP2202_REG_CHGLED      0x70
#define AXP2202_REG_ADC_EN      0xC0
#define AXP2202_REG_VBAT_H      0xC4
#define AXP2202_REG_VBUS_H      0xC6
#define AXP2202_REG_VSYS_H      0xC8
#define AXP2202_REG_ICHG_H      0xCA

#define HIST_CAP 180

typedef enum {
    CHGLED_AUTO = 0,     /* 0x00: 系统默认 (充电自动红/绿，断5V熄灭) */
    CHGLED_GREEN,        /* 0x06: 常亮绿灯 (CHGLED Hi-Z，互补管导通绿灯) */
    CHGLED_RED,          /* 0x36: 常亮红灯 (CHGLED 拉低，直接导通红灯) */
    CHGLED_BLINK_1HZ,    /* 0x16: 红绿交替慢闪 1 Hz */
    CHGLED_BLINK_4HZ,    /* 0x26: 红绿交替快闪 4 Hz */
    CHGLED_BREATH,       /* 0x43: 红绿硬件呼吸灯 */
    CHGLED_COUNT
} ChgLedMode;

typedef enum {
    OTG_LIM_500MA  = 0,
    OTG_LIM_900MA  = 1,
    OTG_LIM_1500MA = 2
} OtgLimitLevel;

typedef struct {
    int  present;
    char port_label[16];
    char dev_id[16];
    char vid_pid[16];
    char product[64];
    char speed[16];
    int  max_power_ma;
    int  is_audio;
} UsbDevInfo;

typedef struct {
    int      capacity;
    int      charge_full_mah;
    int      vbat_mv;
    int      vbus_mv;
    int      vsys_mv;
    int      bat_temp_dc;
    int      cpu_temp_dc;
    int      tte_sec;
    int      ttf_sec;
    int      ichg_ma;
    int      usb_online;
    int      discharging;
    int      charging;
    char     status[24];

    float    eq_current_ma;
    float    eq_power_mw;
    float    ema_current_ma;
    float    ema_power_mw;
    float    ema_tte_sec;

    int      slope_valid;
    float    slope_power_mw;
    float    slope_tte_sec;
    int      slope_elapsed_s;
    int      slope_drop_pct;

    uint8_t  reg_00;
    uint8_t  reg_01;
    uint8_t  reg_10;
    uint8_t  reg_13;
    uint8_t  reg_19;
    uint8_t  reg_1e;
    uint8_t  reg_70;
    uint8_t  reg_c0;
    int      pmic_writable;

    int      cpu_cur_khz;
    int      cpu_online_cnt;
    int      cpu_uv;
    char     cpu_gov[24];
    int      gpu_mhz;
    int      gpu_util_pct;
    int      gpu_temp_dc;
    int      trip0_c;
    int      trip1_c;
    int      backlight;
    int      wifi_up;

    int      usb1_vbus_en;
    int      usbc0_axp5v;
    int      usbc0_vmid_en;
    int      usbc0_drivevbus_en;
    char     usbc0_role[24];
    int      usb_dev_count;
    UsbDevInfo usb_devs[4];

    uint32_t seq;
} PowerTelemetry;

void pmic_init(void);
void pmic_shutdown(void);

int  pmic_read_reg(uint8_t reg, uint8_t *out);
int  pmic_write_reg(uint8_t reg, uint8_t val);

int         pmic_set_chgled(ChgLedMode mode);
ChgLedMode  pmic_get_chgled_mode(void);
const char *pmic_chgled_mode_name(ChgLedMode mode);
int         pmic_chgled_set_override(int active, ChgLedMode temp_mode);

int  pmic_set_otg_limit(OtgLimitLevel lvl);
int  pmic_otg_limit_ma(uint8_t reg1e);

/* Bottom USB-C (usbc0) role switch: 1 = HOST + 5V Boost output, 0 = Device/Charging.
 * Returns 0 on success, -2 if external charger is plugged in (refused for safety), -1 on IO error. */
int  pmic_set_usbc0_host_5v(int enable);

void pmic_sampler_start(void);
void pmic_sampler_stop(void);
void pmic_sampler_set_context(int cur_backlight, int screen_off, int stress_threads, int fast_1hz);
void pmic_sampler_get_snapshot(PowerTelemetry *out_tel,
                               float *out_hist_pwr, float *out_hist_vbat, float *out_hist_cpu_mhz,
                               int *out_head, int *out_count);
void pmic_sampler_reset_history(void);

int  pmic_csv_start(char *out_path, size_t out_sz);
void pmic_csv_stop(void);
int  pmic_csv_is_active(void);

#endif /* POWERTUNER_PMIC_H */
