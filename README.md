# PowerTunerBrick（Trimui Brick 频压功耗调校与 PC 风格悬浮 OSD）

专为 **Trimui Brick (`TG3040` / Allwinner A133P / `1024×768` / Stock OS)** 打造的原生 C99 + SDL2 硬件功耗监测、CPU 降频降压/温控墙调校、RGB/电源灯与 USB OTG 控制及游戏内高透明悬浮 OSD 工具。

---

## 核心功能

### 1. 整机功耗与续航预测（AXP2202 E-Gauge 3.0）
- 基于主 PMIC `AXP2202` 内置 **E-Gauge 3.0** 电量计实时估算包含 SoC、屏幕、Wi-Fi、RGB 氛围灯及 USB DAC 在内的**整机等效功耗与等效电流**，并提供 30–60 秒 EMA 平滑与长时放电斜率双校准。
- **差分基准对比（按 `X`）**：一键锁定当前功耗为基准点，插拔 USB DAC、开关 RGB、降频关核或息屏后直读 `ΔmW / ΔmA / 续航影响`。
- **双曲线图表与 CSV 录制（按 `Y`）**：前台总览页提供 180 秒整机功耗 + 电池电压双曲线，可录制 CSV 日志至 `logs/power_*.csv`。

### 2. 独立「频压」调校页：CPU 降频降压、稳压预设与温控墙
- **5 套实机满载压测验证的稳压预设模板**（留有安全裕量，前台与后台 `MENU + START` 菜单均可一键切换）：
  1. `原厂默认`：CPU 自动 / 4 核 / `0 mV` / 温控 `58/63°C`
  2. `极致省电`（听歌 / GBA / FC）：`600 MHz` / 2 核 / `-87.5 mV`（`812.5 mV`）/ 温控默认
  3. `怀旧甜点`（SFC / PS1 / NDS）：`1200 MHz` / 2 核 / `-62.5 mV`（`875.0 mV`）/ 温控默认
  4. `低热均衡`（N64 / DC）：`1608 MHz` / 4 核 / `-62.5 mV`（`1037.5 mV`）/ 温控放宽 `68/75°C`
  5. `满血释能`（PSP / DC 持续满频）：`2000 MHz` / 4 核 / `-50.0 mV`（`1200.0 mV`）/ 温控放宽 `68/75°C`
- **保留全部单项控制**：
  - **9 档精确锁频**（`408–2000 MHz`）与 **1–4 核开关**、`0–4` 线程压测。
  - **CPU 独立降压**（直控独立供电 `tcs4838` `6-0041 REG 0x00`，按 `-12.5 mV` 步进支持 `0 ~ -112.5 mV`）：内置三重护栏（自动变频下禁止悬空降压、硬性底线 `>= 775 mV`、升频前自动先恢复原厂电压再切频）。
  - **温控墙放宽**（仅作超频释能用途）：`默认 58/63°C` / `放宽 68/75°C` / `激进 75/82°C`（绝不修改 `90°C` 硬件过热关机熔断）。
  - **GPU 实时监控（只读）**：实时显示 `PowerVR GE8300` 频率（`702 MHz`）、负载百分比与温度（规避 Stock OS `pvrsrvkm.ko` 调频空指针 Bug）。
- **机身 RGB 氛围灯 & 安全息屏**（位于独立「OSD与灯」页）：RGB 开关/色彩/亮度与 `/dev/disp` 安全息屏。

### 3. 后台驻留 + 唯一热键 `MENU + START` 悬浮设置菜单 + 6 种 PC 风格 OSD
- 按 **`START`** 最小化到后台（释放屏幕与 Mali GPU，纯 CPU 离屏生成带每像素透明度的 RGBA PNG，交由系统 `trimui_osdd` DE2 硬件层 `ch[3] z[12]` 叠加渲染，零闪屏、不与游戏抢 EGL）。
- 后台仅保留唯一全局热键 **`MENU + START`**（避开系统 `MENU + SELECT`），在桌面或任意游戏中随时呼出居中悬浮设置菜单（通过 `EVIOCGRAB` 独占手柄输入，防止按键穿透到底层游戏）：
  - **6 种 PC 风格 OSD 预设**：
    1. `1.极简竖排`（`154×74`）：垂直三行，仅显示功耗 / CPU 频率 / 剩余时间
    2. `2.横向小字条`（`640×30`）：超细紧凑单行条，贴顶或贴底居中
    3. `3.RTSS 竖排`（`220×138`）：类似 MSI Afterburner / RivaTuner 的 6 行多色键值表
    4. `4.MangoHud`（`424×54`）：双行信息条 + 彩色电量进度条
    5. `5.详细双曲线`（`328×232`）：完整遥测 + 60 秒实时功耗曲线 + CPU 频率曲线
    6. `6.微窗双曲线`（`230×126`）：角落紧凑双曲线小窗
  - **5 档透明度**：`0% 无底框`（纯文字带深色阴影）/ `30% 极透` / `45% 高透` / `60% 半透` / `78% 偏实`。
  - **4 角落停靠**：左上/顶、右上/顶、左下/底、右下/底。

### 4. 双 USB-C 供电控制与电源键红绿双色 LED
- **底部 USB-C (`usbc0`) HOST 5V 开关与限流**：
  - 支持一键在 `Device (默认充电)` 与 `HOST 5V 升压输出` 之间切换（内置充电线安全互锁，插充电器时拒绝开启 5V 升压）。
  - 实时硬件回读 `AXP2202 REG 0x19 bit4 (Boost)`、`REG 0x13 bit0 (DRIVEVBUS)` 与 `REG 0x1E` 限流档位（`500 mA / 900 mA / 1500 mA`，已禁用危险无限流档）。
- **电源键红绿双色 LED (`AXP2202 REG 0x70`)**：
  - 实机电路为**单线互补双色灯**（阳极由底部 5V VBUS/PMID 轨供电，阴极接 `CHGLED` 开漏脚）：
    - 未插电且关闭底部 HOST 5V（无 5V 供电）：**完全熄灭**
    - 开启底部 HOST 5V 或充电时（有 5V 供电），由 `REG 0x70` 精确控制红/绿状态：
      - `0x00`：自动（充电红 / 充满绿）
      - `0x06`：绿灯常亮（`CHGLED` 高阻态，互补管导通绿灯）
      - `0x36`：红灯常亮（`CHGLED` 拉低，直接导通红灯）
      - `0x16`：红绿交替慢闪 1 Hz
      - `0x26`：红绿交替快闪 4 Hz
      - `0x43`：红绿硬件呼吸灯
- **全量安全热插拔**：彻底移除 `SDL_INIT_JOYSTICK`，直读非阻塞 `/dev/input/js0` 并将全部 sysfs/PMIC 采集移至后台独立线程，拔出带 HID 接口的 USB DAC 绝不卡死。
- **退出无条件复原**：无论是前台按 `B`/`MENU`、后台悬浮菜单选择「退出后台」，还是进程异常退出（由 `launch.sh` 兜底），均会无条件复原底部 USB-C 为 `Device` 充电模式、恢复 `REG 0x70/0x1E/0xC0`、恢复 CPU 4 核与原调频策略、恢复机身 RGB 与背光亮度。

---

## 按键操作说明

### 前台主界面（`1024×768`）

| 按键 | 功能 |
| :--- | :--- |
| `L1` / `R1` | 切换标签页：**总览 / 频压 / OSD与灯 / USB与灯** |
| 十字键 `上` / `下` | 选择控制项 |
| 十字键 `左` / `右` 或 `A` | 调节档位 / 开关 |
| `START` | 最小化到后台运行（保持悬浮 OSD 与热键监听） |
| `X` | 锁定 / 更新差分功耗基准点 |
| `Y` | 开始 / 停止 CSV 功耗日志录制 |
| `SELECT` / 短按电源键 | 安全息屏 / 唤醒（测试息屏功耗） |
| `L2` | 清空历史曲线、差分基准与斜率累计 |
| `B` / `MENU` | 彻底退出并复原全部机器默认设定 |

### 后台驻留模式（桌面 / 任意游戏内）

| 组合键 / 按键 | 功能 |
| :--- | :--- |
| **`MENU + START`** | **唯一全局热键**：呼出 / 关闭悬浮主设置菜单 |
| 菜单内 `上` / `下` | 选择菜单项（输入已独占锁定，不穿透至底层游戏） |
| 菜单内 `左` / `右` / `A` | 调节 OSD / CPU / RGB / 电源灯 / OTG（实时预览生效） |
| 菜单内 `B` | 关闭菜单，返回游戏/桌面 |

---

## 硬件使用注意事项

1. **为什么 USB DAC 列表中显示 `100mA`？**
   - 该数值来自设备固件描述符 `bMaxPower`（静态声明值），**不会**随 PMIC 限流档位变化。要测 DAC 实际功耗，请到 **总览** 页插拔前后使用 `X` 锁基准查看差分功耗。
2. **为什么切换 `500 / 900 / 1500 mA` 限流没有看到功耗上升？**
   - `REG 0x1E` 是过流保护**上限**而非强制负载；小尾巴只按当前音量与耳机阻抗按需取电。调高限流仅用于防止高推力平衡小尾巴在大动态瞬间触发过流保护断连。
3. **充电安全提醒**
   - 底部 USB-C 开启 `HOST 5V` 输出时**请勿插入充电器**；充电前请先切回 `Device 充电` 模式或直接退出 PowerTuner（退出会自动切回）。
   - 日常普通小尾巴推荐直接插**顶部原生 `HOST` 口**（独立 5V 供电，无需切换角色）。

---

## 目录结构

```text
PowerTunerBrick/
├── Makefile                  # aarch64 交叉编译规则 (GLIBC <= 2.27)
├── README.md                 # 本说明文档
├── CHANGELOG.md              # 版本更新日志
├── src/
│   ├── main.c                # 前台 4 标签页 UI + 后台守护 + MENU+START 悬浮菜单
│   ├── pmic.h / pmic.c       # AXP2202 寄存器读写、E-Gauge 采样线程、OTG/电源灯控制与 CSV 日志
│   ├── platform.h / .c       # 非阻塞 js0 / EVIOCGRAB 独占输入、CPU 降频降压/温控墙、RGB 灯控、安全息屏
│   ├── osd_render.h / .c     # 纯 CPU 离屏 RGBA PNG 渲染器 + 6 种 PC 风格 OSD + 悬浮菜单绘制
│   └── ui_gfx.h / .c         # SDL2 前台控件、CJK 字体回退链与双曲线图表
├── pkg/
│   ├── config.json           # Trimui Brick 应用清单
│   ├── launch.sh             # 前后台切换 + 异常退出兜底复原脚本 (Unix LF)
│   └── icon.png              # 应用图标
├── scripts/
│   ├── dockge_build.py       # 同步至远程 Dockge 交叉编译与打包 dist/PowerTuner.zip
│   └── deploy_ssh.py         # 原子流式 SSH 推送至掌机并校验动态链接库
└── dist/
    ├── PowerTuner/           # 可直接拷贝至 /mnt/SDCARD/Apps/PowerTuner/ 的成品目录
    └── PowerTunerBrick_v1.0.0.zip # 打包发布压缩包
```

---

## 安装与编译部署

### 直接安装（推荐）
下载 Release 压缩包 `PowerTunerBrick_v1.0.0.zip`，解压得到 `PowerTuner` 文件夹，拷贝至 TF 卡 `/mnt/SDCARD/Apps/PowerTuner/`，在掌机 **Apps → 频压功耗调校 (PowerTuner)** 启动使用。

### 从源码交叉编译
本项目采用社区工具链镜像 `ghcr.io/loveretro/tg5040-toolchain:latest` 交叉编译（确保符号版本 `<= GLIBC_2.27`，仅链接系统自带 `libSDL2_ttf`、`libSDL2`、`libm`、`libpthread`）：

```bash
# 本地 Docker 一键编译
docker run --rm -v "$PWD:/work" ghcr.io/loveretro/tg5040-toolchain:latest bash /work/docker-build.sh
```

```powershell
# 无线原子增量推送至 Trimui Brick（需提前设置环境变量）
$env:BRICK_HOST="<BRICK_IP>"
$env:BRICK_USER="root"
$env:BRICK_PASS="<PASSWORD>"
$env:BRICK_ALLOW_NEW_HOST_KEY="1"
python scripts\deploy_ssh.py
```
