#!/bin/sh
# Trimui Brick (TG3040) PowerTuner 后台常驻 + 全局快捷键悬浮 OSD + 随时唤回前台启动脚本

APP_BIN="./powertuner"
APP_TAG="powertuner"
APPDIR="$(dirname "$0")"
cd "$APPDIR" || exit 1

export LD_LIBRARY_PATH="/usr/trimui/lib:$APPDIR/lib:$LD_LIBRARY_PATH"
export SDL_NOMOUSE=1
chmod +x "$APP_BIN" 2>/dev/null || true

CTL="/tmp/${APP_TAG}.ctl"
PIDF="/tmp/${APP_TAG}.pid"
UIF="/tmp/${APP_TAG}.ui"

# 日志体积轮转（512KB 上限）
if [ -f app.log ]; then
    LOG_SZ=$(wc -c < app.log 2>/dev/null || echo 0)
    if [ "$LOG_SZ" -gt 524288 ] 2>/dev/null; then
        mv -f app.log app.log.old 2>/dev/null || : > app.log
    fi
fi

if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; then
    # 已在后台运行：通知主进程重建前台 1024x768 窗口
    touch "$UIF"
    echo show > "$CTL"
else
    rm -f "$PIDF" "$CTL" /tmp/powertuner_keep_otg
    touch "$UIF"
    echo "=== launch $(date) ===" >> app.log
    # 兼容官方 Stock OS 精简 BusyBox 缺失 setsid 命令
    if command -v setsid >/dev/null 2>&1; then
        ( setsid "$APP_BIN" >> app.log 2>&1 < /dev/null & )
    else
        ( trap '' HUP; "$APP_BIN" >> app.log 2>&1 < /dev/null & )
    fi
fi

# 只要 UIF 存在且主进程存活，就保持 launch.sh 阻塞以隐藏 MainUI
i=0
while [ -f "$UIF" ]; do
    if [ -f "$PIDF" ]; then
        kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null || break
    else
        i=$((i + 1))
        [ "$i" -gt 100 ] && break
    fi
    sleep 0.3 2>/dev/null || sleep 1
done

rm -f "$UIF"

# 若主进程已经完全退出（非切后台），做一次彻底的兜底硬件复原
if [ ! -f "$PIDF" ] || ! kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; then
    for c in 1 2 3; do
        echo 1 > "/sys/devices/system/cpu/cpu$c/online" 2>/dev/null || true
    done
    # 兜底恢复原厂调频策略、温控墙与供电电压
    echo ondemand > /sys/devices/system/cpu/cpufreq/policy0/scaling_governor 2>/dev/null || true
    echo 408000 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null || true
    echo 2000000 > /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq 2>/dev/null || true
    echo 58000 > /sys/class/thermal/thermal_zone0/trip_point_0_temp 2>/dev/null || true
    echo 63000 > /sys/class/thermal/thermal_zone0/trip_point_1_temp 2>/dev/null || true
    if [ -f "/tmp/${APP_TAG}_keep_awake" ]; then
        rm -f /tmp/stay_awake /tmp/stay_alive "/tmp/${APP_TAG}_keep_awake"
    fi
    if [ "$(/usr/trimui/bin/systemval usbmode 2>/dev/null)" != "host" ]; then
        echo 0 > /sys/devices/platform/soc/usbc0/axp_5v 2>/dev/null || true
        cat /sys/devices/platform/soc/usbc0/usb_device >/dev/null 2>&1 || true
    fi
    REGMAP="/sys/kernel/debug/regmap/6-0034/registers"
    if [ -w "$REGMAP" ]; then
        echo "c0 33" > "$REGMAP" 2>/dev/null || true
        echo "1e 94" > "$REGMAP" 2>/dev/null || true
        echo "70 00" > "$REGMAP" 2>/dev/null || true
    fi
    # 兜底恢复被暂停的 led_daemon.sh 与 RGB 哨兵/使能节点
    if [ -f "/tmp/powertuner_led_stopped_pids" ]; then
        while read -r lpid; do
            [ -n "$lpid" ] && kill -CONT "$lpid" 2>/dev/null || true
        done < "/tmp/powertuner_led_stopped_pids"
        rm -f "/tmp/powertuner_led_stopped_pids"
    fi
    echo 0 > /sys/class/led_anim/effect_duration_l 2>/dev/null || true
    echo 1 > /sys/class/led_anim/enable 2>/dev/null || true
    echo 1 > /sys/class/led_anim/effect_enable 2>/dev/null || true
    killall -CONT led_daemon.sh 2>/dev/null || true
    rm -f /tmp/powertuner_keep_otg "$PIDF" "$CTL" /tmp/pt_osd_*.png
fi

exit 0
