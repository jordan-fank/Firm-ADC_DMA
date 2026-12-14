# STM32F407 圆壁测量仪固件

> 源泰 YB2511-1 圆壁测量仪的下位机固件：**编码器触发 ADC + USB CDC 上传 + USART1 调试**。
>
> 当前状态（2026-12-07）：
> - **Z 轴已换回禾川 X3E 伺服**（PC 侧 USB-RS485 Modbus）；**TL60-P 步进已停用，MCU 不再控制步进**。
> - **噪声问题已按项目方结论在传感器端做屏蔽解决**，本 README 不再把“噪声未根治”作为当前状态，也不建议再开陷波/FIR 专项。
> - **M100MG-C1 阶段 0 已完成，阶段 1 已上板验证（部分）**：TCP/YB4G/YBAK/LBS 已实测；USART6/link/dtu、上位机 4G 页、腾讯云网页定位回传已实测；**旧 ADC/成像/USART1/禾川伺服回归和长跑仍待做**。GNSS 硬件（GPS LED 常灭）待查，阶段 1 使用 LBS 回退；接线/协议/OTA 方案见 `M100MG-C1接入方案设计.md`。

---

## 0. 一句话读懂

探针边旋转边下降：**编码器每转 4000 个脉冲，每个 B 相上升沿触发一次 ADC**，8-bit ADC 数据经 USB CDC 裸字节流上传；上位机按 4000 点/转重排成展开图。

- Z 轴：**禾川 X3E 伺服**，由 PC 通过 USB-RS485 控制；MCU 不参与 Modbus。
- 探针旋转：台达 MS300 变频器，由 PC 通过 USB-RS485 控制。
- 激光：PB11 控制 3V 电源轨。
- 4G/定位（阶段 1 已上板验证 4G 页/云回传）：M100MG-C1 接 MCU 的 **USART6（RJ4）**，PC 不新增 COM 口。

- 固件工程：Keil `USER/ADC_USB.uvprojx`（EIDE 工程 `USER/.eide/eide.yml`）
- 上位机权威目录：`E:\Desktop\上位机\QTapp_revision\QTapp_revision`（`MCU_revision1\HOST` 下是副本，不要改副本）
- 板卡：自研 STM32F4 主控板（原理图 `开发板原理图.pdf`）

---

## 1. 系统拓扑

```
PC / 上位机（现场始终有 PC）
├─ USB1 (STM32 CDC 0483:5740) ──────────────► MCU：ADC 采样数据（裸字节流）
├─ USB2 (CH340E → USART1) ──────────────────► MCU：D/RPM 调试遥测
├─ USB-RS485 ───────────────────────────────► 台达 MS300（探针变频器）
└─ USB-RS485 ───────────────────────────────► 禾川 X3E（X/Y/Z 伺服）

MCU：STM32F407ZGT6 主控板
├─ RJ2 感光芯片：pin7 +3.3V、pin8 PA2、pin1 AGND
├─ RJ3 编码器：+5V/GND、A±/B±/Z± → PA4/PA5/PB12
├─ RJ4 电机接口 1：PC6/PC7 = USART6（方案：接 M100MG-C1）
├─ RJ1 电机接口 2：PD9–PD12（原步进接口，已停用，预留）
├─ RJ5 电机接口 3：PE11–PE14（预留）
└─ PB11 → 3V 激光使能（上电默认高）

M100MG-C1（阶段 1 代码已实现，待上板）
├─ USART6 115200 ←→ MCU PC6(TX)/PC7(RX)
├─ 4G IPEX ──► 4G 天线
├─ GPS IPEX ─► GNSS 天线
└─ VIN ←── 外部 3.8V/2A DCDC（不从板 3.3V 取电）
```

> **关键分工**：MCU 只负责 **ADC 采集、编码器测速、激光 3V 使能**；X/Y/Z 伺服和探针变频器的 Modbus 通信由 **PC 直接走 USB-RS485**，不经过 MCU。M100MG-C1 的 4G/定位/图片回传是新增方案，见 `M100MG-C1接入方案设计.md`。

---

## 2. 接线总览（重点）

### 2.0 板卡接口一览

| 接口 | 板上标识 | 连接器 | 主要信号 | 连接对象 |
|---|---|---|---|---|
| USB1 | USB 供电与信息传输 | USB-C | PA11/PA12（OTG_FS） | PC：STM32 CDC 数据口 |
| USB2 | 调试串口 | USB（CH340E） | CH340E → PA9/PA10（USART1） | PC：D/RPM 调试口 |
| RJ2 | 感光芯片接口 | RJ45 | +3.3V、AGND、PA2 | 光电探测器 |
| RJ3 | 编码器接口 | RJ45 | +5V、GND、A±/B±/Z± | 探针编码器 |
| RJ4 | 电机接口 1 | RJ45 | PC9/PC8/PC7/PC6 | **方案：USART6 接 M100MG-C1** |
| RJ1 | 电机接口 2 | RJ45 | PD9/PD10/PD11/PD12 | 预留（原步进，已停用） |
| RJ5 | 电机接口 3 | RJ45 | PE11/PE12/PE13/PE14 | 预留 |
| H1 | SWD 下载调试 | 2.54 mm 排针 | 3.3V、SWDIO、SWCLK、GND | J-Link |
| — | 激光 3V | PB11 控制 | 3V 电源轨 | 激光/传感器 3V |

### 2.1 供电与地

| 项 | 说明 |
|---|---|
| 输入 | USB1 的 5V → 总电源开关 SW1（USB2 为 CH340E 调试口） |
| 5V 轨 | 供编码器接口（RJ3 pin1）等 |
| 3.3V 轨 | AMS1117-3.3 降压，供 MCU、感光芯片接口（RJ2 pin7） |
| 模拟电源 | VDDA/VREF+ 经磁珠 L3（BLM21PG121SN1D）+ C21 10 µF + C22 100 nF 滤波 |
| 输入滤波 | 5V 入口有 L2 SACM4730-102T 共模电感 + C26/C28/C27/C25 |
| 地 | 数字 PGND、模拟 AGND/AGND1；**单点汇合**，不要多点乱接 |
| 逻辑电平 | MCU GPIO、感光接口、电机接口均为 **3.3V 逻辑**；编码器接口提供 +5V 电源，信号为差分 RS485，经板上接收器转 3.3V |

> **M100MG-C1 不能从板 3.3V 取电**。4G 发射瞬态电流大，必须用独立 3.8V/2A DCDC；详见方案文档第 5 章。

### 2.2 USB1：数据口（STM32 CDC）

| 板端 | 方向 | 说明 |
|---|---|---|
| USB1 Type-C | PC ↔ MCU | STM32 OTG_FS，VID:PID = `0483:5740`，CDC 虚拟串口 |
| PA11 / PA12 | USB D− / D+ | 全速 USB |

- 数据流是**裸 8-bit 字节流**：1 字节 = 1 次 ADC 采样，无帧头、无分隔、无转速帧。
- 必须用**数据线**（不是只充电线）；上位机数据口选 `0483:5740` 的 COM。
- 3000 rpm 时约 200 kB/s；3.75 s/50 mm 约 750 kB。
- 新上位机发送 HELLO 后，MCU 才切到 AA55 分帧；旧模式仍保持裸字节流，见方案文档第 7 章。

### 2.3 USB2：调试口（CH340E → USART1）

| 板端 | 方向 | 说明 |
|---|---|---|
| USB2（CH340E） | PC ↔ MCU | 板载 CH340E，枚举为普通 COM |
| PA9 / PA10 | USART1_TX / RX | 115200-8-N-1 |

- 固件周期性输出 `D ...`（采集中 1 Hz）和 `RPM ...`（空闲 500 ms）遥测。
- **不再接收步进 `SP` 指令**（步进已停用）；**不要**把这个口当数据口。
- 上位机要单独打开这个 COM（“MCU 调试串口（USART1）”组）。
- M100MG 的 4G 数据**不走 USART1**，走 USART6/RJ4；PC 不新增 COM。

### 2.4 RJ2：感光芯片接口（光电探测器）

| RJ2 引脚 | 信号 | 说明 |
|---|---|---|
| 1 | AGND | 模拟地 |
| 2–6 | NC | 板上未连接 |
| 7 | +3.3V | 传感器供电（经板上 3.3V） |
| 8 | **PA2 / ADC1_IN2** | 传感器模拟信号，经 R19 10 Ω，D5 3.3V 钳位 |
| 外壳 | 屏蔽地 | 经 R18/R21 10 Ω 接屏蔽地 |

- 信号范围 0–3.3V，8-bit ADC，12.89 mV/LSB。
- 传感器线约 1 m；**远离电机动力线**，屏蔽层按现场 EMC 要求接地。
- 模拟地与数字地单点汇合；项目方已确认传感器端屏蔽后噪声问题解决，本 README 不再展开噪声专项。

### 2.5 RJ3：编码器接口

| RJ3 引脚 | 信号 | 说明 |
|---|---|---|
| 1 | +5V | 编码器供电（C17 100 nF 去耦） |
| 2 | GND | 编码器地 |
| 3 | A+ | 经 R23 10 Ω 到差分接收器 |
| 4 | B+ | 经 R44 10 Ω 到差分接收器 |
| 5 | A− | 经 R24 10 Ω |
| 6 | B− | 经 R45 10 Ω |
| 7 | Z+ | 经 R46 10 Ω |
| 8 | Z− | 经 R47 10 Ω |
| 外壳 | 屏蔽地 | 经 R22/R25 10 Ω |

板上 3 片 SP3485EEN 作差分接收：

| 编码器信号 | MCU 引脚 | 固件用途 |
|---|---|---|
| A+/A− | PA4 | A 相电平输入 |
| B+/B− | PA5 | **TIM2_CH1 输入捕获；B 相上升沿触发 ADC** |
| Z+/Z− | PB12 | EXTI12；每转一个脉冲，TIM5 打时间戳测速 |

- 编码器 **4000 脉冲/转**；`f_s = 4000 × rpm / 60`。
- 不要拔编码器线做排查（会让伺服失能）。

### 2.6 RJ4 / RJ1 / RJ5：三个电机接口

三个接口电路相同：每路 **10 Ω 串联 + KDZVTR3.3B（3.3V 稳压管）钳位**，**3.3V 逻辑**；
引脚 5–8 板上悬空，外壳经电阻到 PGND。**不能输出 5V，也不要往里灌 5V。**

| 接口 | 连接器 | pin1 | pin2 | pin3 | pin4 | pin5–8 |
|---|---|---|---|---|---|---|
| 电机接口 1 | RJ4 | PC9 | PC8 | PC7 | PC6 | NC |
| 电机接口 2 | RJ1 | PD9 | PD10 | PD11 | PD12 | NC |
| 电机接口 3 | RJ5 | PE11 | PE12 | PE13 | PE14 | NC |

串口/定时器能力：

| 接口 | 可用复用 | 当前用途 |
|---|---|---|
| 电机接口 1 | PC6=USART6_TX、PC7=USART6_RX、PC8=USART6_CK；也可是 TIM3/TIM8 | **M100MG-C1 USART6（阶段 1 已接入）** |
| 电机接口 2 | 仅 PD12 = TIM4_CH1；PD9–PD11 普通 GPIO；PD9 可作 USART3_RX，但无 TX | 预留；原步进已停用 |
| 电机接口 3 | PE11/PE13/PE14 = TIM1_CH2/3/4；PE12 普通 GPIO | 预留 |

> 电机接口 2 的 4 根线里没有 USART3_TX（PD8），不能做完整串口；电机接口 3 没有 UART。**只有 RJ4/PC6/PC7 能做完整串口。**

### 2.7 M100MG-C1 4G/单北斗（阶段 1 已实现，待上板）

| RJ4 引脚 | M100MG-C1 | 说明 |
|---|---|---|
| pin4 → **PC6** | **RXD** | USART6_TX（AF8） |
| pin3 → **PC7** | **TXD** | USART6_RX（AF8） |
| pin2 → PC8 | RST | **首版不接**（项目方确认；有效电平未明确） |
| pin1 → PC9 | RDY（可选） | 3.3V 输出；可用 `ssta` 替代 |
| 板 GND | GND | **必须单独引一根地线**；RJ45 本身没有 GND |
| 外部 3.8V/2A | VIN | **不要从板 3.3V 取电** |
| — | 4G IPEX | 必须接 4G 天线 |
| — | GPS IPEX | 接 GNSS 天线（3.3V 有源/无源） |

- 模块为**贴片 SIM，含流量套餐**；当前 DTU 固件 `YED_DTU4_2.0.3`。
- UART 默认 115200 8N1；DTU 串口标称兼容 3.3V/5V，本项目按 3.3V 接。
- RJ4 的 10 Ω + 3.3V 钳位对 115200 没有影响；**不能接 5V/RS232/RS485 A/B**。
- 阶段 1 已加入 USART6/DMA、`link_service`、`dtu_service/dtu_stream` 和 YB4G 定位上传；旧固件行为保持 LEGACY。
- `APP/app_main.c` 的 `APP_ENABLE_4G` 开关：1=启用 4G；0=完全关闭 4G 初始化/轮询，恢复旧 ADC 裸流和旧命令；改后需重新编译烧录。
- 完整接线、电源、定位、图片回传、OTA 见 `M100MG-C1接入方案设计.md`。

### 2.8 RS485 伺服 / 探针变频器（PC 侧，不接 MCU）

| 对象 | 连接 | 参数 | 备注 |
|---|---|---|---|
| 禾川 X3E X/Y/Z | PC → USB-RS485 → 伺服 | 9600-8-N-2，slave 1/2/3 | **Z 轴当前使用禾川** |
| 台达 MS300 探针 | PC → USB-RS485 → 变频器 | 9600-8-N-1，slave 1 | Pr.00-17 载波默认 4k |

- **MCU 不参与 Modbus**；板上的 RJ1/RJ4/RJ5 只用于 MCU 的 3.3V 信号。
- 不要把伺服 RS485 A/B 接到电机接口（电平/协议都不匹配）。
- 步进 TL60-P 已停用；`TL60步进电机控制指南.md`（若存在）仅作历史参考。
- 上位机 `_check_port_conflict()` 会检查数据口、调试口、电机口、探针口是否冲突。

### 2.9 SWD 下载与调试

| H1 引脚 | 信号 | 说明 |
|---|---|---|
| 1 | NC | 空 |
| 2 | 3.3V | 目标板参考 |
| 3 | SWDIO | PA13，R9 10 kΩ 上拉 |
| 4 | SWCLK | PA14，R16 10 kΩ 下拉 |
| 5 | GND | 地 |

- 用 J-Link 接 H1；BOOT0 默认低（Flash 启动）；板上有复位按键。
- 外部晶振 **8 MHz**；系统时钟 **144 MHz**（APB1 36 MHz，APB1 定时器 72 MHz，APB2 72 MHz，ADC 36 MHz）。

### 2.10 激光 3V（PB11）

| 信号 | 说明 |
|---|---|
| PB11 | 3V 电源轨使能；**上电默认高电平（3V 使能）** |
| USB 命令 `E\0` | PB11 高 → 3V 开（激光开） |
| USB 命令 `D\0` | PB11 低 → 3V 关（激光关） |

- 上位机“激光开/激光关”按钮即发送 `E\0`/`D\0`。
- RJ2 pin7 的 +3.3V 是传感器常开供电，与 PB11 的 3V 使能是两路，接线时不要混淆。

---

## 3. MCU 引脚分配

| 引脚 | 功能 | 方向/外设 | 说明 |
|---|---|---|---|
| PA2 | ADC1_IN2 | ADC | 感光芯片模拟输入（RJ2 pin8） |
| PA4 | 编码器 A 相 | GPIO 输入 | 差分接收器输出 |
| PA5 | 编码器 B 相 | TIM2_CH1 输入捕获 | 上升沿触发 ADC（RJ3） |
| PA9 | USART1_TX | AF | CH340E 调试口 |
| PA10 | USART1_RX | AF | CH340E 调试口 |
| PA11/PA12 | USB OTG_FS | USB | 数据 CDC（0483:5740） |
| PA13/PA14 | SWDIO/SWCLK | 调试 | H1 |
| PB11 | 3V 使能 | GPIO 输出 | 激光 3V；默认高 |
| PB12 | 编码器 Z 相 | EXTI12 | 每转脉冲，TIM5 测速 |
| PC6 | USART6_TX | AF8 | **M100MG-C1 RXD（RJ4 pin4）** |
| PC7 | USART6_RX | AF8 | **M100MG-C1 TXD（RJ4 pin3）** |
| PC8 | GPIO | — | 方案：RST 预留（首版不接） |
| PC9 | GPIO | — | 方案：RDY 预留 |
| PD9/PD10 | 电机接口 2 | GPIO | 预留 |
| PD11/PD12 | 电机接口 2 | GPIO | 原步进 DIR/PUL；**已停用** |
| PE11–PE14 | 电机接口 3 | GPIO/TIM1 | 预留 |

定时器：

- **TIM2**：编码器 B 相输入捕获 → ADC 外部触发
- **TIM5**：72 MHz / 72 = 1 MHz 自由运行计数器，Z 相时间戳
- **TIM4**：原步进 PUL（PD12）；**已停用，不再初始化**

---

## 4. 数据通路与软件架构

### 4.1 数据通路

```
编码器 B 相 ──▶ TIM2 触发 ──▶ ADC1 ──DMA──▶ 驱动层双缓冲
                                               │ 半满/满中断
                                               ▼
                         服务层 ADC 环形队列（16 KB）
                                               │ poll 批量取 512 字节
                                               ▼
                                   USB CDC 发送端点 ──▶ 上位机

Z 相 ──▶ TIM5 时间戳 ──▶ 周期换算 ──▶ rpm（USART1 D/RPM 行）

（阶段 1 已实现，待上板）
PC ──USB CDC 分帧──▶ STM32 ──USART6──▶ M100MG-C1 ──4G──▶ 服务器
M100MG-C1 ──USART6──▶ STM32 ──USB CDC 状态帧──▶ PC（定位/DTU 状态）
```

- 采样中断只做入队，不做耗时操作。
- 旧模式 USB 数据流只包含 ADC 采样字节；**不要再插帧**。
- ADC 采样时间以代码为准：`VENDOR/vendor_stm32_encoder_adc.c` 当前 **144 周期**
  （152 周期 @36 MHz ≈ 4.22 µs，约 237 kSa/s，理论上限约 3550 rpm；
  3000 rpm 的 200 kSa/s 安全）。**文件头注释仍写 56，是旧注释。**

### 4.2 分层

```
USER/main.c → APP → SERVICE → PLATFORM ← IMPLEMENT → VENDOR
```

| 层 | 目录 | 职责 |
|---|---|---|
| APP | `APP/` | 启动、主循环、D/RPM 遥测 |
| SERVICE | `SERVICE/` | ADC 状态机/队列/命令；`stepper_service` 保留但**未初始化** |
| PLATFORM | `PLATFORM/` | ADC/USB/调试串口/DTU 串口/板级纯接口；`platform_dtu_uart` 已实现 |
| IMPLEMENT | `IMPLEMENT/` | STM32 适配、板级对象组装、中断转发 |
| VENDOR | `VENDOR/` | TIM/ADC/DMA/USB 寄存器级驱动；步进驱动保留但未初始化 |
| SYSTEM | `SYSTEM/` | SysTick 延时、位带宏 |
| CORE/USER | `CORE/`、`USER/` | 启动、向量表、时钟、Keil/EIDE 工程 |
| FWLIB/USB | `FWLIB/`、`USB/` | ST 标准库、USB OTG + CDC |

M100MG 的 `link_service`/`dtu_service`/`dtu_stream`/`platform_dtu_uart` 已实现阶段 1；图片回传/OTA 仍见 `M100MG-C1接入方案设计.md`。

---

## 5. 通信协议

### 5.1 USB CDC（数据口）

命令为 2 字节：`字符 + 0x00`。

| 命令 | 字节 | 作用 |
|---|---|---|
| 启动采集 | `4F 00`（`O`） | 启动 TIM2→ADC→DMA |
| 停止采集 | `43 00`（`C`） | 停止触发，冲刷 DMA 残余 |
| 激光开/3V 使能 | `45 00`（`E`） | PB11 高 |
| 激光关/3V 失能 | `44 00`（`D`） | PB11 低 |
| 打开 FIR | `46 00`（`F`） | 仅 `ADC_FIR_ENABLE=1` 时有效 |
| 关闭 FIR | `52 00`（`R`） | 仅 `ADC_FIR_ENABLE=1` 时有效 |

> 当前 `SERVICE/adc_fir.h` 的 `ADC_FIR_ENABLE` 默认 **0**，`F`/`R` 不生效，
> 数据链路是 RAW。项目方已确认噪声由传感器端屏蔽解决，不要为噪声打开 FIR。

### 5.2 USART1（调试口，115200-8-N-1）

| 行 | 方向 | 说明 |
|---|---|---|
| `BOOT ...` | MCU→PC | 启动横幅 |
| `EV START` / `EV STOP` | MCU→PC | 采集开始/停止 |
| `D t=... st=... rpm=... ...` | MCU→PC | 采集中 1 Hz 遥测 |
| `RPM rpm=... st=... z=... zp=...` | MCU→PC | 空闲 500 ms 短行 |

- 步进 `SP ...` 指令已停用；USART1 只作调试/遥测。
- M100MG 的 DTU 状态/定位/上传帧走 USB CDC 的新分帧协议，不走 USART1；PC 不新增 COM。

### 5.3 数据字节流

采集启动后持续输出原始 ADC 字节，无帧头、无分隔：

```
[采样0][采样1][采样2]...
```

每个字节对应一次编码器触发的 ADC 采样值；上位机按 4000 点/转重排。

> M100MG 新上位机握手后，ADC 数据会包在 AA55 `ADC_DATA` 帧里；旧上位机/旧模式仍保持上面的裸字节流。详见方案文档第 7 章。

---

## 6. 构建与烧录

1. 用 **Keil MDK** 打开 `USER/ADC_USB.uvprojx`；
   或使用 EIDE 打开 `USER/.eide/eide.yml`。
2. 编译（F7），输出到 `OBJ/`：`ADC_USB.axf` / `ADC_USB.hex`。
3. 用 J-Link 通过 H1 SWD 烧录并复位运行。
4. 清理产物：`keilkilll.bat`。

当前工程包含但**未使用**的步进文件：

```
PLATFORM/platform_stepper.h
VENDOR/vendor_stm32_stepper.c/.h
IMPLEMENT/impl_stm32_stepper.c/.h
SERVICE/stepper_service.c/.h
```

`app_main.c` 中 `stepper_service_init()`/`stepper_service_poll()` 已注释；不要因为清理文档而删除这些文件，是否移除另行确认。

本机可用 GCC 做语法检查（不替代 Keil 完整编译）：

```bash
arm-none-eabi-gcc -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard \
  -std=c99 -fsyntax-only \
  -DSTM32F40_41xxx -DUSE_STDPERIPH_DRIVER -DUSE_STM324xG_EVAL \
  -DUSE_USB_OTG_FS -DARM_MATH_LOOPUNROLL \
  -ICORE -IUSER -IFWLIB/inc -IHARDWARE -ISYSTEM/delay -ISYSTEM/sys \
  -IUSB/USB_BOARD -IUSB/USB_CDC/inc -IUSB/USB_DRIVE/inc \
  -IUSB/USB_UB/inc -IUSB/USB_USER/inc \
  -IAPP -ISERVICE -IPLATFORM -IIMPLEMENT -IVENDOR \
  -ICMSIS_DSP/Include -ICMSIS_DSP/Core -IUSER/.cmsis/include \
  APP/*.c SERVICE/*.c IMPLEMENT/*.c VENDOR/*.c
```

> 阶段 1 已登记 `platform_dtu_uart.h`、`platform_time.h`、`vendor_stm32_dtu_uart.c/.h`、`impl_stm32_dtu_uart.c/.h`、`impl_stm32_time.c/.h`、`link_service.c/.h`、`dtu_service.c/.h`、`dtu_stream.c/.h` 到 Keil/EIDE 工程。

---

## 7. 调试输出

USART1 每秒一行 `D ...`（采集中）或每 500 ms 一行 `RPM ...`（空闲）：

```
D t=1234567 st=2 rpm=1500 h=42 f=21 n=86016 sn=86016 nd=0 ... q=0 pk=3 ... z=8 zp=40000 hw=63
RPM rpm=0 st=1 z=8 zp=40000
```

关键字段：

| 字段 | 含义 |
|---|---|
| `st` | 服务状态（0 未初始化 / 1 停止 / 2 采集中 / 3 暂停 / 4 错误） |
| `rpm` | 当前转速（Z 相周期换算） |
| `h`/`f` | DMA 半满/满中断计数 |
| `n`/`sn` | ADC 产出字节数 / 成功写入 USB 环的字节数 |
| `q`/`pk` | 当前/峰值队列水位 |
| `dr` | 丢弃采样字节数 |
| `ov` | ADC 溢出次数 |
| `z`/`zp` | Z 相中断次数 / 最近周期（µs） |
| `hw` | 硬件状态位掩码 |

步进 `SP ST ...` 状态行已停用；M100MG 的 DTU/定位状态将通过 USB 分帧发送给上位机（方案）。

---

## 8. 上位机

权威目录：

```
E:\Desktop\上位机\QTapp_revision\QTapp_revision
```

- 源码运行：`python main.py`
- 打包：`python -m PyInstaller --noconfirm --clean --distpath dist_slim --workpath build_slim jsyt_slim.spec`
- 当前可执行包：`dist_slim\YuantaiUpper_slim\YuantaiUpper_slim.exe`

上位机需要打开的 COM：

| 用途 | 端口 | 说明 |
|---|---|---|
| 数据 | STM32 CDC `0483:5740` | 1 字节/采样 |
| 调试 | CH340E（USART1） | D/RPM 遥测 |
| Z 伺服 | USB-RS485 | 禾川 X3E |
| 探针 | USB-RS485 | 台达 MS300 |
| X/Y 伺服 | USB-RS485 | 禾川 |

Z 轴电机下拉框：

| 选项 | 数据 | 当前状态 |
|---|---|---|
| 禾川 X3E | `hanchuan` | **当前使用**，PC RS485 Modbus |
| 新力川 DS2-PR | `xinlichuan` | 保留，未使用 |
| 步进 TL60-P | `stepper` | **已停用**；不再占 USART1，不再控制步进 |

- 配置 `motion.z_motor_brand` 保持 `hanchuan`。
- M100MG 要求上位机**不新增 COM 口**，通过 USB1 数据口的 AA55 分帧与 MCU 通信；阶段 1 已有独立“4G 模块”页签显示 DTU 状态/LBS/上传 ACK；图片回传见方案第 11 章。
- 现有 `core/http_server.py` 是局域网文件访问服务，不是公司云服务器。

---

## 9. 当前状态、限制与下一步

1. **M100MG-C1 阶段 1 已上板验证（部分）**：阶段 0（DTU 冒烟、TCP/YB4G/YBAK、LBS）已实测；USART6/link/dtu/YB4G 定位上传和上位机 4G 页已实测；腾讯云网页已收到 LBS 定位。旧 ADC/成像/USART1/禾川伺服回归和 30–60 分钟长跑仍待做；GNSS 硬件待查，阶段 1 用 LBS 回退。
2. **噪声专项已关闭**：按项目方结论，传感器端屏蔽已解决；不要再把 4k/8k 陷波作为当前待办。
3. **步进已停用**：不初始化 TIM4，不产生 PUL/DIR；Z 轴使用禾川伺服。
4. **P0-1 未做**：固件尚未保证每转严格 4000 点（Z 对齐、每转计数、整圈丢弃、OVR/DMA 恢复）。
5. **ADC 采样时间 144 周期**：上限约 3550 rpm；提高探针转速前先评估 112/56/28 周期与 USB 带宽。
6. **M100MG 实施顺序**：GPS 定位回传 → 仪器状态/图片回传 → OTA；先用阿里云/腾讯云测试服务器。
7. **OTA 未做**：需要 Bootloader、Flash 分区和应用链接地址调整；没有 Bootloader 前不要直接覆盖应用区。
8. **固件尚未用 Keil/EIDE 完整编译烧录**：本机只做 GCC 语法检查；阶段 1 的 USART6/4G 真机功能待验证。

---

## 10. 文档索引

| 文档 | 内容 |
|---|---|
| `4G模块开发文档.md` | **阶段 1 已实现内容、AA55/YB4G 协议、云服务器、踩坑和下一窗口提示词（首选）** |
| `M100MG-C1接入方案设计.md` | **M100MG-C1 4G/单北斗/状态/图片/OTA 的当前方案（以此为准）** |
| `交接文档.md` | 项目全景、历史噪声专项、P0-1 方案；噪声章节为历史记录 |
| `伺服8kHz干扰-排查与解决说明.md` | 历史噪声排查；当前噪声已由传感器端屏蔽解决 |
| `噪声问题解决报告.md` | 历史噪声记录；不作为当前待办 |
| `圆壁测量仪产品技术报告.md` | 产品背景、物理模型、数据契约 |
| `开发板原理图.pdf` | 本板原理图（RJ1–RJ5、SWD、电源） |
| 上位机 `README.md` / `交接文档.md` | 上位机架构、Z 轴驱动、打包/测试 |
| `TL60步进电机控制指南.md` | 若存在，仅作历史参考；步进已停用 |
