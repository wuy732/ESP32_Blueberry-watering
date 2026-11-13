# 蓝莓自动浇灌控制器（ESP32 + ESP-IDF v6.1）

用 ESP32（WROOM-32）控制一台带霍尔传感器的直流水泵，为单盆蓝莓定时、定量浇水；手机连同一 WiFi 后用浏览器查看状态、手动控制、修改计划并完成流量校准。

> 本工程已在 ESP-IDF v6.1 下编译通过：`blueberry_water.bin` 约 809 KB，1.5 MB app 分区剩余 47%。**开发环境未连接实际硬件，PWM、霍尔计数、WiFi 与网页交互需按文末清单上板验证。**

---

## 1. 功能

- **定时浇水**：最多 8 条计划，支持星期、时刻、目标水量、目标流量；配置存 NVS，断电不丢。
- **定量浇水**：按霍尔脉冲累计水量，达到目标即停，停泵精度不依赖采样窗口。
- **闭环流量控制**：LEDC 20 kHz PWM 调速，按实测流量每 2 秒调节占空比。
- **安全保护**：单次最长运行、每日累计上限、干转（无脉冲）保护、上电默认关泵、故障锁存。
- **手机 Web 控制台**：状态、流量曲线、手动启停、计划编辑、校准向导、WiFi 配网；无外部 CDN，局域网离线可用。
- **WiFi 配网**：Kconfig 预置账号密码；连接失败 15 秒后自动开启 `BlueberryPot-XXXX` 热点，配网页把凭据写入 NVS。
- **时间同步**：SNTP（默认 `ntp.aliyun.com`）+ POSIX 时区（默认 `CST-8`，北京时间）。

---

## 2. 硬件与接线

### 2.1 引脚

| 功能 | 默认 GPIO | 说明 |
|---|---|---|
| 水泵 PWM | GPIO25 | 接逻辑电平 N-MOSFET 驱动输入；LEDC 20 kHz / 10 bit |
| 霍尔输入 | GPIO27 | 内部上拉；泵轴每转一圈 1 个脉冲 |
| 状态 LED | GPIO2 | 板载 LED；GPIO2 是 strapping 脚，仅作指示 |

三个引脚可在 `idf.py menuconfig` → **Blueberry Watering** 中修改；状态 LED 设为 `-1` 可禁用。

### 2.2 MOSFET 低边驱动

```text
ESP32 GPIO25 ──[100Ω]──┬── Gate (逻辑电平 N-MOSFET)
                       │
                      [10kΩ]           ← 栅极下拉，保证复位/启动时泵关闭
                       │
GND ───────────────────┴── Source ──────── GND（与 ESP32 共地）

泵电源 +V ──────────────────────────────── Pump(+)
                                            │
                                         [续流二极管]   ← 阴极接 +V，阳极接 Pump(-)
                                            │
MOSFET Drain ────────────────────────────── Pump(-)

泵电源 +V ──[保险丝]──[470–1000µF]── GND
```

- 必须使用**逻辑电平** MOSFET（AO3400、IRLZ44N 等，Vgs=2.5–4.5 V 下 Rds(on) 足够低）。常见的 IRF520 模块在 3.3 V 栅压下可能无法完全导通，不建议直接使用。
- 若驱动模块是**低电平有效**（输入拉低才导通），在 `menuconfig` → **Blueberry Watering** 中打开 **Invert PWM output**；反相后占空比 0% 仍然对应泵关闭。
- 栅极 10 kΩ 下拉是**必需**的：ESP32 复位、下载、看门狗复位期间 GPIO 可能悬空，没有下拉泵可能意外启动。
- 泵两端必须反并联续流二极管（1N5819/1N4007），否则关断瞬间的反电动势可能击穿 MOSFET。
- 泵使用**独立电源**，只与 ESP32 共地；禁止用 ESP32 的 3.3 V/5 V 引脚给泵供电。
- 泵电流按 2 倍余量选 MOSFET 和电源；泵回路加保险丝。

### 2.3 霍尔传感器

```text
传感器 VCC ── 3.3V（若型号要求 5V，见下）
传感器 GND ── GND
传感器 OUT ──┬── GPIO27
             │
          [10kΩ 上拉到 3.3V]   ← 开漏输出时必需；模块自带则可不加
```

- **ESP32 GPIO 不耐 5 V**。若霍尔输出是 5 V 推挽，必须分压（如 10 kΩ 上 / 20 kΩ 下 → 3.33 V）或用电平转换；开漏输出可只上拉到 3.3 V。
- 信号线远离泵动力线，建议双绞并加 10 nF 到地滤波（不要过大，避免滤掉高速脉冲）。
- 固件按**上升沿**计数；传感器极性不影响“每转一个脉冲”的计数。
- 如果传感器是 NPN 开漏、低电平有效，也能正常工作（每个周期仍只有一个上升沿）。

---

## 3. 编译与烧录

### 3.1 激活环境（Windows PowerShell）

本机 ESP-IDF 的约束文件位置与默认不一致，必须先设置环境变量（已实测可用）：

```powershell
$env:IDF_PATH='D:\esp\v6.1\esp-idf'
$env:IDF_TOOLS_PATH='D:\Espressif'
$env:IDF_PYTHON_ENV_PATH='D:\Espressif\tools\python\v6.1\venv'
$env:ESP_IDF_VERSION='6.1'
$env:IDF_PYTHON_CHECK_CONSTRAINTS='0'   # 约束文件在 D:\Espressif\tools\ 下
. 'D:\esp\v6.1\esp-idf\export.ps1'      # 必须点号加载
```

如果 PowerShell 拦截脚本：`Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass`。

### 3.2 配置 WiFi（可选）

```powershell
cd D:\esp32
idf.py menuconfig
# Blueberry Watering → WiFi SSID / WiFi password
```

SSID 留空则设备每次启动都直接进入配网热点模式。即使 Kconfig 填了 WiFi，也可以在配网页改到别的路由器（NVS 中的凭据优先）。

### 3.3 编译

```powershell
cd D:\esp32
idf.py build
idf.py size
```

预期输出：`Project build complete`，固件约 809 KB，app 分区（1.5 MB）剩余约 47%。

### 3.4 烧录

```powershell
idf.py -p COM3 flash monitor
```

把 `COM3` 换成设备管理器中 ESP32 的串口。退出监视器：`Ctrl+]`。

VS Code 中已配置 `idf.currentSetup = D:\esp\v6.1\esp-idf`，也可直接用 ESP-IDF 扩展的 Build / Flash / Monitor 按钮。

---

## 4. 首次使用与 WiFi 配网

1. 上电。若 Kconfig 没有 WiFi 或连接失败，约 15 秒后会出现热点 **`BlueberryPot-XXXX`**（后缀为 MAC 后四位）。
2. 手机连接该热点，密码默认 **`water12345`**（`menuconfig` 可改）。
3. 手机浏览器打开 **`http://192.168.4.1`**。
4. 点“扫描附近 WiFi”，选择路由器并输入密码，保存。
5. 设备连接路由器后，状态卡会显示新的 IP；**配网热点会在约 2 分钟后自动关闭**，之后用 `http://<新IP>` 访问。
6. 路由器里可以直接看设备的主机名/IP，建议在路由器上给它绑定固定 IP。

注意：
- ESP32 只支持 **2.4 GHz** WiFi，5 GHz 热点连不上。
- 没有 mDNS，**不支持 `blueberry.local`**，请用 IP 访问。
- 配网页没有登录密码，仅限局域网使用；请修改默认热点密码，不要做端口映射。

---

## 5. 流量校准（必须做）

霍尔传感器只提供“每转一个脉冲”，泵每转排出的水量取决于泵型号。必须用实测法把“脉冲”换算成“mL”。

1. 把泵进水端放入水桶，出水端对准量杯；排尽管路空气。
2. 打开网页 → **流量校准**：
   - 校准占空比：`100%`
   - 运行时长：`30`–`60` 秒（越长越准）
3. 点“开始校准”，等待自动停止；页面会显示本次计得的脉冲数。
4. 用量杯读取实际水量（mL），填入“量杯实测水量”。
5. 点“计算并保存校准”。固件计算：
   - `每脉冲水量 = 实测 mL ÷ 脉冲数`
   - `最大流量 ≈ 每脉冲水量 × 脉冲数 × 60 ÷ 运行秒数`（若校准占空比不是 100%，按比例外推）
   - 默认目标流量自动设为最大流量的 60%
6. 校准结果写入 NVS，断电不丢。建议重复 2–3 次取平均；脉冲数少于 20 个会被拒绝。

> 若已知泵的排量（mL/转）且确认每转一个脉冲，也可以在“设置 → 每脉冲水量”里直接填入，跳过实测。

---

## 6. 网页控制台说明

- **状态卡**：运行状态、瞬时流量、泵转速、今日累计/每日上限、PWM 占空比、本次已出水量/目标、运行时长；故障时显示原因和“复位”按钮。
- **浇水控制**：
  - 快捷按钮直接浇 200/500/1000 mL。
  - 自定义水量 + 目标流量后点“开始浇水”。
  - 水量填 `0` 或点“持续运行”会一直运行到手动停止或达到单次最长运行时间。
  - 目标流量为 `0` 时使用最大占空比；否则闭环调节。
- **流量曲线**：最近 2 分钟、每秒一个采样点。
- **定时计划**：新增/编辑/删除；每条计划可设时间、水量、目标流量、星期、启用。计划依赖 SNTP 时间，时间未同步时不会触发。
- **设置**：
  - 每脉冲水量（mL）、默认目标流量（mL/min）
  - 最小/最大/启动占空比（%）
  - 单次最长运行（秒）、干转保护（秒）
  - 每日上限（mL，`0` = 不限）
  - 时区（POSIX 字符串，`CST-8` = 北京时间）
  - “重置今日水量”：长期无法同步网络时间时，每日累计不会自动清零，可手动清零。
- **WiFi 与时间**：当前路由器、RSSI、IP、SNTP 状态；扫描/切换 WiFi；重启设备。

### 控制逻辑细节

- 启动时先给“启动占空比”（默认 70%），避免小泵低占空比堵转；之后每 2 秒根据 5 秒平均流量按比例调节 PWM。
- 水量按**每个脉冲**累计（`脉冲数 × 每脉冲水量`），到达目标立即停泵。
- 干转保护：占空比 ≥ 最小占空比且连续 `干转保护` 秒没有脉冲 → 故障停泵。
- 每日上限：今日累计 + 本次目标 > 上限时拒绝启动；计划也会跳过。
- 故障锁存后需要按“停止/复位”清除；上电默认关泵。

---

## 7. HTTP API（可选，便于 Home Assistant / 脚本）

所有写操作都用 URL 查询参数（无 JSON 请求体），响应为 JSON；无鉴权，仅限局域网。

| 方法 | 路径 | 参数 | 说明 |
|---|---|---|---|
| GET | `/` | – | 控制台页面 |
| GET | `/api/status` | – | 状态、流量、RPM、今日水量、WiFi/IP/时间、校准脉冲 |
| GET | `/api/history` | – | 最近 120 个 1 秒采样 |
| POST | `/api/pump` | `action=start\|stop`, `ml`, `flow` | `ml=0` 表示持续运行 |
| GET | `/api/config` | – | 读取配置 |
| POST | `/api/config` | 配置字段 | 修改配置 |
| GET | `/api/schedule` | – | 计划列表 |
| POST | `/api/schedule` | `idx,hour,minute,ml,flow,dow,enabled,remove` | `idx=-1` 新增；`remove=1` 删除 |
| POST | `/api/cal/start` | `duty,sec` | 开始校准运行 |
| POST | `/api/cal/finish` | `ml` | 用实测水量计算并保存 |
| POST | `/api/cal/abort` | – | 中止校准 |
| POST | `/api/reset_today` | – | 清零今日累计水量 |
| GET | `/api/scan` | `start=1` | 触发/读取 WiFi 扫描缓存 |
| POST | `/api/wifi` | `ssid,pass` | 保存并连接新 WiFi |
| POST | `/api/reboot` | – | 重启 |

示例：

```bash
curl "http://192.168.1.50/api/pump?action=start&ml=500&flow=400" -X POST
curl "http://192.168.1.50/api/pump?action=stop" -X POST
```

`dow` 位定义：bit0=周日、bit1=周一 … bit6=周六（与 `tm_wday` 一致）。

---

## 8. 工程结构

```text
D:\esp32
├─ CMakeLists.txt
├─ sdkconfig.defaults          # 4MB Flash、1.5MB app、-Os、关 WPA3、URI 长度 1024
├─ README.md
└─ main
   ├─ CMakeLists.txt           # 源文件 + EMBED_TXTFILES index.html
   ├─ Kconfig.projbuild        # WiFi/GPIO/热点/时区
   ├─ main.c                   # 初始化顺序 + 状态 LED
   ├─ app_config.c/.h          # NVS 配置、计划、每日水量
   ├─ pump.c/.h                # LEDC + PCNT + 状态机 + 保护 + 校准
   ├─ scheduler.c/.h           # 1 Hz 定时计划
   ├─ wifi.c/.h                # STA/SoftAP、配网、扫描、SNTP
   ├─ web_server.c/.h          # HTTP 路由 + JSON
   └─ index.html               # 内嵌手机端控制台（无 CDN）
```

关键设计（ESP-IDF v6.1 实测约束）：

- v6.1 **没有 cJSON、没有 mDNS**：输入用查询参数，响应用 `snprintf` 拼 JSON，网页用 IP 访问。
- `esp_http_server` 只有**一个任务**，所有 handler 串行执行：handler 只做参数解析和投递，不做阻塞操作。
- PCNT 计数上限 32767：开启 `accum_count` 并添加高/低限观察点，50 ms 轮询清零。
- PCNT 不配置内部上拉：代码单独调用 `gpio_pullup_en()`。
- SNTP 使用 `esp_netif_sntp`（v6.1 已删除 `sntp.h`）。
- 20 kHz / 10 bit PWM 在 ESP32 的 80 MHz APB 上可精确分频；不开启 `CONFIG_PM_ENABLE`。

---

## 9. 上板测试清单

1. **串口启动日志**：`idf.py -p COMx monitor`，应看到 `Blueberry watering controller starting`、WiFi/AP 日志、`web server started on port 80`。
2. **配网**：手机连接 `BlueberryPot-XXXX`，打开 `http://192.168.4.1`，保存 WiFi；重启后状态卡显示 STA IP。
3. **网页**：同一局域网打开 IP，状态每秒刷新，曲线每 2 秒刷新。
4. **PWM 输出**：不接泵，用示波器/万用表（或 LED + 电阻）测 GPIO25；手动持续运行时应看到占空比变化，停止时为 0。
5. **霍尔计数**：不接泵，手动快速短接 GPIO27 到 GND 或用手转动泵轴，页面“转速/流量”应有变化。
6. **校准**：按第 5 节完成，确认保存后“设置”里的每脉冲水量和最大流量更新。
7. **定量浇水**：设定 200 mL，接量杯，确认到量停泵，误差应在可接受范围（受泵脉动、管路残水影响）。
8. **定时计划**：设一条 1 分钟后的计划（星期选今天），确认自动启动、到量停泵、今日累计增加；同一分钟不会重复触发。
9. **干转保护**：启动后拔掉泵电源（或断开霍尔信号），约 10 秒后应进入“故障”并停泵；按“停止”复位后可再次启动。
10. **断电恢复**：重启后确认计划、校准值、每日累计仍在（NVS）。
11. **配网回退**：把路由器关掉/改密码后重启，约 15 秒后应重新出现 `BlueberryPot-XXXX` 热点。

---

## 10. 常见问题

| 现象 | 排查 |
|---|---|
| 搜不到配网热点 | 设备是否上电；串口日志是否有 AP 启动；手机是否连 5 GHz（不支持）；热点密码是否为 `water12345` |
| 连不上路由器 | 密码错误、SSID 是 5 GHz、路由器开了 MAC 过滤；15 秒后会自动开热点，可重新配网 |
| 网页打不开 | IP 变了（看路由器客户端列表或串口日志）；AP 模式用 `192.168.4.1`；没有 `.local` 域名 |
| 时间一直未同步 | 路由器无法访问外网或被防火墙拦截 NTP；计划不会触发；可把 `wifi.c` 中的 `ntp.aliyun.com` 换成可用的 NTP 服务器 |
| 流量/转速一直为 0 | 霍尔 VCC/GND/OUT 接线；5 V 输出是否分压；是否需要上拉；是否共地；GPIO 是否与 `menuconfig` 一致 |
| 泵不转或转速很低 | MOSFET 是否为逻辑电平；栅极是否有下拉；泵电源是否独立且共地；最小/启动占空比是否过低 |
| 低速泵运行约 10 秒就报干转 | 泵转速很低（脉冲间隔 > 10 秒）时会误判；把“设置 → 干转保护”调大到大于一个脉冲周期，或提高占空比 |
| 泵在低占空比停转/嗡嗡响 | 提高“最小占空比”和“启动占空比”；小泵通常需要 40% 以上才能稳定启动 |
| 启动就报“尚未校准” | 先完成第 5 节校准，或在“设置”里手动填每脉冲水量 |
| 校准被拒绝 | 校准运行未结束、脉冲数 < 20、实测水量为 0；延长运行时间或提高占空比 |
| 停止后仍有水流 | 管路余压/虹吸；在出水端加防虹吸或提高出水口 |
| 编译报约束文件缺失 | 确认 `IDF_PYTHON_CHECK_CONSTRAINTS=0`，或把 `D:\Espressif\tools\espidf.constraints.v6.1.txt` 复制到 `D:\Espressif\` |
| 固件超过 1 MB | 确认 `CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE=y`、`CONFIG_COMPILER_OPTIMIZATION_SIZE=y`、WPA3 已关闭 |

---

## 11. 安全警告

- 本设计只针对**直流泵**；不要把 220 V 市电接入本电路。若必须用交流泵，请使用合格的隔离继电器/接触器并由具备资质的人员操作。
- 水泵电源与 ESP32 必须**共地**，但泵必须使用独立电源，禁止从开发板取电。
- 续流二极管、栅极下拉、保险丝不是可选项；缺少它们可能烧毁 MOSFET 或造成泵意外启动。
- 水与电子设备分仓放置，使用防水盒、滴水弯和漏电保护；泵不得干转。
- 干转保护、每日上限、单次最长运行只是软件保护，不能替代可靠的硬件和储水管理。
- 网页无鉴权，**仅限可信局域网**；不要做端口映射/公网暴露，务必修改默认配网热点密码。
- 长期无人值守前，先空跑观察至少一个完整浇水周期，确认无漏水、无虹吸、无异常发热。
