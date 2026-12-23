# 源泰 YB2511-1 圆壁测量仪（STM32F407 固件 / 上位机 / 云服务）

> 这里介绍硬件、固件与外围模块。新对话从 [AI交接文档](AI交接文档.md) 开始，最近工作见 [开发进度](开发进度.md)。
>
> 2026-12-23 RX4 · [联合架构](项目架构.md) · [配套版本](版本记录.md) · [测试记录](测试记录.md) · [问题清单](问题清单.md)

---

## 0. 一句话与当前状态

**一句话**：探针边旋转边下降，编码器每转 **4000 个脉冲**，B 相按 DIV1 或 DIV2 触发 8-bit ADC；数据经 USB CDC 裸字节流上传，上位机按 4000 或 2000 点/转重排成 2D 展开图 / 3D 点云。Z 轴禾川 X3E 伺服、探针台达 MS300 变频器由 PC 走 USB-RS485 Modbus，MCU 不参与。

**RX4 工作区状态（2026-12-23）**

| 模块 | 状态 |
|---|---|
| ADC 采集 / USB CDC | RX4 由 TIM3 计分频后的硬件触发，独立核对 DMA。保留双档和 USB 裸流，rx=2 fw=4，用户反馈实机正常 |
| USART1 调试串口 | 115200-8-N-1；**混合流**：SID/PPR 和 ADC START/END + 遥测文本（`BOOT`/`EV`/`D`/`RPM`/`LUX`）+ 旧命令 `O\0/C\0/E\0/D\0` + AA55 4G/控制帧，同时作为上下行通道 |
| 光照 / 蜂鸣器 | BH1750（I2C1 PB6/PB7，0x23）每 500 ms 采样、1 s 报 `LUX` 行；阈值默认 500 lx（`LUX TH=` 可改，0=关闭）；PB0 低电平蜂鸣器；上电有节奏型启动音乐 |
| 4G / 定位 | M100MG-C1 接 **USART6**（PC6=TX/PC7=RX），DTU 固件 `YED_DTU4_2.0.3`；HELLO/FRAMED、状态查询、LBS/GNSS 定位、定位/仪器状态/光照 JSON 上传与 YBAK 已实现 |
| 云服务器 | 腾讯云轻量 `101.34.243.192`：TCP 9000 收 YB4G、HTTP 8080 多设备总管理网页（Origtech 风格）；单账号登录、**网页直接重命名设备**（写入 `yb4g_device_names.json`）、光照记录已实现，部署包 `TOOLS/yb4g_deploy.zip` |
| 上位机 | 权威目录 `E:\Desktop\上位机\QTapp_revision\QTapp_revision`；数据口只读 ADC，控制/4G/LUX 全部走调试串口；4G 页含 DTU/定位/仪器状态/光照阈值；2D 处理含归一化、3×3 中值、**8K 滤波、4K 滤波**（全部默认关闭） |
| 噪声 | 硬件噪声问题**仍未根治**（见 `圆壁测量仪噪声问题研究报告.md`，已转给 EMC 工程师）；上位机 8K/4K 陷波只是临时出图缓解，不是治本 |
| 4G 下一步 | 多设备管理已可用（新增设备只需接 DTU/配置 + 别名文件）；**2D JPEG 图片上传（阶段 2b）和 STM32 OTA（阶段 3）未做**，规划见 `4G模块开发指南.md` |
| 遗留项 | 逐圈重对齐尚未实现，GNSS 可回退 LBS，云端部署状态待核对 |

> RX2 中 `APP_ENABLE_4G=1`，link、light 和 dtu 启用。ADC 采样以 `VENDOR/vendor_stm32_encoder_adc.c` 的 28 周期宏为准。
>
> **4G 并行排查项**：新加的第二台 M100MG-C1（IMEI `868926080036251`，DTU 固件 `YED_DTU4_2.0.6`）已在网页正常上报定位/光照，但上位机仍报 `服务器 ACK 超时`；旧 DTU（`YED_DTU4_2.0.3`，IMEI `863434081335009`）正常。详见 `4G模块开发指南.md` §9.1 与 `交接文档.md` §7。
>
> **云端改名功能**：网页自助改名已实现并打包进 `TOOLS/yb4g_deploy.zip`（2026-12-21 16:13）；若云端尚未更新，需重新上传解压并重启服务。

---

## 1. 系统拓扑与链路分工

```text
PC / 上位机（现场始终有 PC）
├─ USB1（STM32 CDC 0483:5740）──► MCU：只传 ADC 8-bit 裸字节流
├─ USB2（CH340E → USART1）─────► MCU：遥测 + 控制命令 + 4G AA55 帧 + LUX 文本
├─ USB-RS485 ──────────────────► 禾川 X3E 伺服（X/Y/Z）
└─ USB-RS485 ──────────────────► 台达 MS300 变频器（探针旋转）

MCU（STM32F407ZGT6，144 MHz）
├─ PA2  ◄── RJ2 光电探测器（8-bit ADC1_IN2）
├─ PA4/PA5/PB12 ◄── RJ3 编码器 A/B/Z（4000 脉冲/转；B 相触发 ADC）
├─ PB6/PB7 ──► BH1750 I2C1（PB6=SCL，PB7=SDA，地址 0x23）
├─ PB0  ──► 有源蜂鸣器（低电平响）
├─ PB11 ──► 3.0V 激光使能（上电默认高）
├─ PC6/PC7（USART6）◄──► RJ4 M100MG-C1（3.3V TTL，115200 8N1）
├─ PC8 ──► RJ4 pin2 DTU RST（新板预留，固件当前未驱动）
├─ PC9  ── RJ4 pin1 释放（RDY 不接）
└─ PA11/PA12 USB OTG FS、PA13/PA14 SWD
```

| 链路 | 物理口 | 方向/内容 |
|---|---|---|
| ADC 数据链 | USB1 CDC `0483:5740` | 仅 MCU→PC，1 字节=1 采样，无帧头；**禁止插帧/插文本** |
| 调试/控制链 | USART1（USB2 的 CH340E） | 文本遥测（`BOOT`/`EV`/`D`/`RPM`/`LUX`）+ `O/C/E/D` 二进制命令 + AA55 帧（4G/状态/定位/光照阈值） |
| 4G 链路 | MCU USART6 ↔ M100MG-C1 ↔ 4G ↔ 服务器 TCP 9000 | YB4G 容器上行、YBAK 回执；PC 不新增 COM |
| 运动链 | PC USB-RS485 Modbus | 禾川 X3E（Z）与台达 MS300（探针）；MCU 不参与 |
| 云网页 | HTTP 8080 | 多设备总管理网页，登录后只读查看；`/api/*` JSON |

---

## 2. 代码位置与最常用命令

| 对象 | 路径 |
|---|---|
| 固件工程 | `E:\Desktop\MCU_revision1`（Keil `USER/ADC_USB.uvprojx`，EIDE `USER/.eide/eide.yml`） |
| 固件产物 | [RX4 专用 HEX](output/RX4_20261223/ADC_USB_RX4_20261223.hex)，本次核对根 OBJ 与 RX4 一致 |
| 上位机正本 | `E:\Desktop\上位机\QTapp_revision\QTapp_revision`（**不要改 `HOST/` 下的副本**） |
| 上位机配套包 | RX4 只换固件，保留工控机 RX2 程序和同机配置。[版本与回退](版本记录.md) |
| 云服务脚本 | `TOOLS/yb4g_web_server.py` + `TOOLS/yb4g_web/`；部署包 `TOOLS/yb4g_deploy.zip` |
| 云服务器 | `101.34.243.192`：TCP 9000（DTU）、HTTP 8080（网页，登录保护） |
| 设备别名 | 云端脚本同目录 `yb4g_device_names.json`（示例 `TOOLS/yb4g_device_names.example.json`） |

[固件与 PC 复测步骤](测试记录.md) · [上位机隔离打包](../上位机/QTapp_revision/QTapp_revision/交接文档.md) · [现场配置和回退](版本记录.md)。禁止用新构建覆盖原包。

---

## 3. 固件分层与关键模块

```
USER/main.c → APP → SERVICE → PLATFORM ← IMPLEMENT → VENDOR
```

| 层/模块 | 职责 |
|---|---|
| `APP/app_main.c` | 初始化顺序、主循环、USART1 `BOOT`/`EV`/`D`/`RPM` 遥测 |
| `SERVICE/adc_stream_service.c` | ADC 状态机、16 KB 队列、USB 裸流发送、`O/C/E/D/F/R` 解析、背压 |
| `SERVICE/link_service.c` | **USART1 混合流解析**：AA55 帧、旧 `O/C/E/D` 转发、ASCII 行转给 `light_service`；HELLO/BYE 只控制 4G 事件发送 |
| `SERVICE/dtu_service.c` / `dtu_stream.c` | DTU 状态查询、GNSS→LBS 定位、YB4G 上传（定位/仪器状态/光照共用通道）、YBAK 解析 |
| `SERVICE/light_service.c` | BH1750 采样、阈值报警、启动音乐、`LUX` 1 Hz 输出、60 s 自动光照上报 |
| `VENDOR/vendor_stm32_encoder_adc.c` | PA5/TIM2/ADC/DMA、TIM3 计触发、Z 相 TIM5 测速、Z 相每转样本数/缺口统计、背压 Z 对齐恢复、PB11 使能 |
| `VENDOR/vendor_stm32_bh1750.c` / `vendor_stm32_buzzer.c` | I2C1 BH1750 驱动（等待超时约 1~2 ms，NACK 快速失败）、PB0 蜂鸣器驱动 |
| `VENDOR/vendor_stm32_dtu_uart.c` | USART6 + DMA2（RX Stream1 循环 / TX Stream6） |
| `IMPLEMENT/impl_stm32_debug_uart.c` | USART1 115200、RX DMA 1024 B、**TX 4 KB 非阻塞环 + DMA2_Stream7**、`read_bytes/write_bytes`、`printf` 重定向 |
| `IMPLEMENT/impl_stm32_board.c` | 板级对象组装（含 `light_sensor`、`buzzer`、`dtu_uart`） |
| `SERVICE/stepper_service.c` 等 | TL60-P 步进已停用，保留文件但**不初始化** |
| `CORE/startup_stm32f40_41xxx.s` | Stack_Size 0x800（2 KB） |

**启用 4G/光照时的初始化顺序**（`APP_ENABLE_4G=1`）：`adc_stream_service_init()` → 调试串口 init → `platform_time_init()`（TIM6 1 ms）→ `link_service_init()` → `light_service_init()` → `light_service_set_cloud_upload(1)` → USART6 init + `dtu_service_init()`。主循环：`link_service_poll()` → `light_service_poll()` → `dtu_service_poll()` → `adc_stream_service_poll()` → `app_debug_uart_poll()`。USART1 发送已改为 DMA 非阻塞环（`printf`/AA55 帧只入环，环满时文本丢字符、帧由 `link_service` 下次 poll 重试），BH1750 I2C 等待超时约 1~2 ms 且 NACK 快速失败，主循环不再被遥测/串口发送长时间阻塞。

---

## 4. 通信协议速查

### 4.1 USB CDC（数据口）

- 采集启动后连续输出原始 ADC 字节，每个字节 = 一次采样，**没有帧头/分隔/转速帧**。
- 旧上位机若通过 USB 口发 `字符 + 0x00` 命令，固件仍兼容（`adc_stream_service` 自带 USB RX 回调）：`4F 00`=启动采集、`43 00`=停止、`45 00`=PB11 高（激光开）、`44 00`=PB11 低（激光关）、`46 00/52 00`=FIR（`ADC_FIR_ENABLE=0` 时无效）。**新上位机不再走这条路**，只从 USB 读 ADC。

### 4.2 USART1（调试串口，115200-8-N-1，混合流）

- **文本遥测**（MCU→PC）：
  - `BOOT ...` 启动横幅；
  - `EV START` / `EV STOP` 采集状态变化；
  - `D t=... st=... rpm=... q=... dr=... ov=... z=... zp=... hw=... zc=... zb=... zg=... ze=... ppr=...` 采集中 1 Hz；`zc`=最近一个有效 Z 周期样本数（4000 模式正常 4000，2000 模式正常 2000）、`zb`=坏圈累计（≠每转点数）、`zg`=累计缺失样本、`ze`=累计多触发样本、`ppr`=当前每转采样点数（默认 4000，可由 `PPR 2000` 切换为 2000）；`zc` 仅表示最近一圈，`zb/zg/ze` 为累计值，`O\0` 清零；
  - `RPM rpm=... st=... z=... zp=... ppr=...` 空闲 500 ms（同样带 `ppr`）；
  - RX2 在启动前发送 `SID` 与 `PPR`，控制口回传 `ADC START/END`，结束后支持 `END? <SID>` 补发，详见 [RX2 协议](项目架构.md)。
  - `LUX lux=<u16> raw=<u16> th=<u16> alarm=<0/1> ok=<0/1> err=<0/1/2>` 1 Hz（err：0 无/1 初始化失败/2 读取失败）。
- **控制命令**（PC→MCU）：`O\0`/`C\0` 采集启停、`E\0`/`D\0` 激光开/关；文本命令 `LUX TH=<0..65535>\r\n`（0=关闭报警）、`PPR 2000\r\n` / `PPR 4000\r\n`（切每转采样点数，仅未采集态生效；2000 由 TIM2 CH1 输入捕获 2 分频实现，上电默认 4000；结果以 `D`/`RPM` 行 `ppr=` 确认）。
- **AA55 帧**（PC↔MCU，与文本共存于 USART1）：

```text
0 2 SOF=AA55 | 2 1 VER=01 | 3 1 TYPE | 4 1 FLAGS | 5 2 SEQ(LE) |
7 2 LEN(LE, ≤1024) | 9 LEN PAYLOAD | 9+LEN 2 CRC16-CCITT(LE, 覆盖 VER..PAYLOAD)
```

| TYPE | 方向 | 名称 | payload |
|---:|---|---|---|
| 0x01 | PC→MCU | HELLO | `01 50 43 31`（协议 1 + "PC1"） |
| 0x81 | MCU→PC | HELLO_ACK | `VER, CAPS, '1', 'A'`（CAPS bit0=DTU） |
| 0x02 / 0x82 | PC↔MCU | BYE / BYE_ACK | 空；只影响 4G 事件帧是否发送，不影响 ADC |
| 0x30 / 0x31 | PC→MCU / MCU→PC | DTU_QUERY / DTU_STATUS | 空 / UTF-8 JSON |
| 0x40 / 0x41 | PC→MCU / MCU→PC | LOCATION_REQ / LOCATION | 空 / UTF-8 JSON |
| 0x42 / 0x54 | PC→MCU / MCU→PC | DTU_UPLOAD_REQ / SERVER_ACK | 空 / `STATUS(1)+MSG_ID(4LE)+CRC_OK(1)+SOURCE(1)` |
| 0x32 / 0x33 | PC→MCU / MCU→PC | TELEMETRY / TELEMETRY_ACK | UTF-8 JSON ≤512 / 1 字节（0 入队，1 忙） |
| 0x10 | MCU→PC | ADC_DATA | 旧协议保留类型，当前固件不发送（ADC 走 USB 裸流） |
| 0x7F | 双向 | ERROR | 1 字节错误码（3=忙等） |

> `SERVER_ACK.SOURCE`：0 无 / 1 定位 / 2 仪器状态 / 3 自动光照。
> HELLO/BYE 不再影响 ADC/采集；LEGACY 模式下固件只丢弃 4G 事件帧。

### 4.3 MCU↔服务器（经 M100MG-C1 透传）

- YB4G 46 字节头：`YB4G` + VER=1 + TYPE=1（固件恒为 1）+ FLAGS + 保留 + HEADER_LEN=46 + PAYLOAD_LEN + CRC32(payload) + MSG_ID + TIMESTAMP_MS + DEVICE_ID(IMEI 16B)，后接 JSON payload。
- JSON 类型：定位 `type="telemetry"`；仪器状态 `type="status"`；光照 `type="lux"`（`lux/raw/th/alarm/ts_ms`）。
- 服务器回 12 字节 YBAK：`"YBAK"+VER+STATUS+MSG_ID(4LE)+CRC16(2LE)`。
- 细节与云端 API 见 `4G模块开发指南.md`。

---

## 5. 关键数字与硬约束

| 项 | 值/说明 |
|---|---|
| 每转采样点 | 默认 **4000**（编码器 4000 脉冲/转）；可用 `PPR 2000` 切 **2000 点/转**（高转速降 USB 带宽；2D 图宽随之为 2000；上位机保存的 `.probe.json` 记录 `counts_per_rev`，2D 和 3D 生图优先按它重排） |
| 典型探针转速 | 3000 rpm（4000 点/转：`f_s = 4000 × rpm / 60` → 200 kSa/s；2000 点/转减半） |
| ADC | 8-bit，3.3 V 参考，12.89 mV/LSB；当前工作区宏 `ADC_SampleTime_28Cycles`（历史 144 周期，以 `VENDOR/vendor_stm32_encoder_adc.c` 宏为准） |
| Z 轴 | 禾川 X3E，200 rpm ≈ 13.33 mm/s，**90 脉冲/mm** |
| 光照 | BH1750 默认阈值 500 lx（0=关闭）；`lux = (raw*5+3)/6` |
| 4G 周期 | 状态查询 30 s、定位约 5 min、光照 60 s；DTU config 命令间隔 ≥2 s；LBS 最长 60 s；上传等 YBAK 10 s、失败重试 1 次 |
| 云设备活跃 | 近 10 分钟收到数据即“近期活跃”，不代表真实 TCP 在线 |

**不可破坏的契约**：

1. 不要往 USB ADC 字节流插帧、插文本、插转速。
2. 图宽取本次采集点数，默认 4000，可选 2000。原始 PNG 默认保持原始灰度。
3. `O/C/E/D` 命令语义保持 `字符 + 0x00`；新上位机走 USART1，旧 USB 路径仍兼容。
4. Z 轴是禾川伺服，TL60-P 步进已停用（不初始化 TIM4、不产生 PUL/DIR）。
5. 上位机正本在 `E:\Desktop\上位机\...`，不要改 `HOST/` 副本；不引入 Pillow（JPEG 用 Qt/cv2）。
6. DTU 服务器地址只在 DTU WEB 配置，不写死在固件；不自动 git commit、不自动部署云端。

---

## 6. 文档导航（按角色/主题）

### 根目录当前文档

| 文档 | 内容 | 谁该读 |
|---|---|---|
| `README.md`（本文） | 总入口、当前状态、协议/构建/文献地图 | 所有人/AI |
| [联合入口](AI交接文档.md) / [固件交接](交接文档.md) | 进度、版本、代码地图、验证和专题 | 新接手开发/AI |
| `4G模块开发指南.md` | **4G/DTU/AA55/YB4G/云服务/多设备管理/OTA 规划与实施指南** | 后续做多设备、云端、OTA 的开发 |
| `接线总览.md` | 新板接口/引脚/电源/地/天线/BH1750/蜂鸣器/上电联调 | 硬件/现场/AI |
| `开发板PCB改版设计说明.md` | 给硬件同事的 PCB 改版需求：新增 4G/BH1750/蜂鸣器的接口、3.8V DCDC、天线/结构、布局/验收 | 硬件设计/结构 |
| `操作手册.md` | 构建烧录、首次上电、上位机操作、串口命令、故障排查 | 操作/测试人员 |
| `圆壁测量仪噪声问题研究报告.md` | 噪声问题**权威研究记录与 EMC 整改方案**（根因假设、证据、三方向方案） | EMC/硬件/项目方 |
| `噪声滤波设计方案.md` | 上位机 4K/8K 尖峰剔除 + 梳状陷波、归一化、中值等算法与验收规范 | 上位机开发/同事 |
| `圆壁测量仪产品技术报告.md` | 产品背景、物理模型、原始数据契约（编写于 2026-11-11，部分实现细节以本 README/交接文档为准） | 产品/算法/新人 |
| `伺服电机控制说明.md` | 禾川 X3E Z 轴调速/运动流程与寄存器 | 上位机运动控制 |
| `台达变频器控制说明.md` | 台达 MS300 探针变频器 Modbus/闭环/参数 | 上位机运动控制 |

### 参考资料（`docs/reference/`）

| 文件 | 内容 |
|---|---|
| `docs/reference/M100MG-C1使用说明手册.md` | 银尔达 M100MG-C1 模块厂商手册 |
| `docs/reference/C100m 4G模块 OTA升级STM32F4固件指南.md` | 同类银尔达 DTU 的 STM32 OTA 详细参考（UPFILE/Bootloader/分区/测试） |
| `docs/reference/ADC采集与USB带宽计算.md`、`docs/reference/ADC采集和上传方案对比.md` | 采样率/USB 带宽/平台选型历史计算 |
| `docs/reference/台达+变频器+ms300+使用说明书(1).md` | MS300 手册文本版（PDF 在根目录） |

### 归档（`docs/archive/`，仅历史追溯，不作为当前状态）

- `docs/archive/noise/`：`噪声问题解决报告.md`、`伺服8kHz干扰-排查与解决说明.md`、`传感器端EMI屏蔽与隔离方案.md`、`工业现场电磁兼容原理与抗干扰技术简述.md`（噪声过程与方案已整合进 `圆壁测量仪噪声问题研究报告.md`）。
- `docs/archive/4g/`：旧版 `4G模块开发文档.md`、`M100MG-C1_*交接.md`、`M100MG-C1接入方案设计.md`、`参考方案设计.md`（DM430 参考）（当前开发以 `4G模块开发指南.md` 为准）。

### 上位机相关文档（`E:\Desktop\上位机\QTapp_revision\QTapp_revision`）

`README.md`、`交接文档.md`、`禾川伺服电机控制指南.md`、`新力川伺服电机控制指南.md`、`上位机摄像头开发和使用文档.md`、`机器校准识别_AI交接文档.md`、`ArUco识别_30mm码_18cmROI/`、`管口自动对中/`。

### 推荐阅读顺序

- **新人 / AI 接手**：`README.md` → `交接文档.md` → 按任务读 `4G模块开发指南.md` / `噪声滤波设计方案.md` / `接线总览.md`。
- **4G/云/OTA**：`4G模块开发指南.md`（需要底层参考再看 `docs/archive/4g/` 与 `docs/reference/`）。
- **噪声/EMC**：`圆壁测量仪噪声问题研究报告.md` → `噪声滤波设计方案.md`（软件缓解）。
- **硬件接线**：`接线总览.md` + `开发板原理图.pdf`（注意新板 BH1750/蜂鸣器/RST 变化）。

---

## 7. 已知问题与下一步

1. **噪声根因未关闭**：8k/4k/20k 干扰随装配/线位/铁盒变化；EMC 工程师按研究报告 §5 先测路径。上位机 4K/8K 滤波仅是临时出图手段，不要写成根治。
2. **新 DTU ACK 超时排查（当前活跃）**：新 M100MG-C1（`YED_DTU4_2.0.6`，IMEI `868926080036251`）云端能收到定位/光照，但 MCU 收不到/解析不到 YBAK。已确认平台误开的数据流模版/任务/自动轮询/短信转发已关闭，待验证保存下发+重启；若仍超时，交叉换旧 DTU 或抓 DTU TXD→PC7 原始字节确认下行格式（详见 `4G模块开发指南.md` §9.1）。
3. **云端改名功能部署**：网页重命名已本地完成并打包（20 tests OK）；`yb4g_deploy.zip` 需上传解压并重启服务后生效。
4. **采集完整性**　RX2 在原校验上新增异常圈明细、队列峰值、按 SID 补发和只读诊断。未做逐圈重对齐，高速实测与判据见 [测试记录](测试记录.md)。
5. **阶段 2b / 3 未做**：2D JPEG 分块上传、Bootloader + STM32 OTA 尚未实现；无 Bootloader 前不要改应用链接地址/直接覆盖应用区。
6. **2D 完成后自动回传仪器状态**：手动按钮已验证，自动路径仍待现场确认；定位上传偶发丢帧需看云端日志。
7. **GNSS**：历史上 GPS LED 常灭/`gpsext valid=0`，当前以 LBS 回退为主；新模块 LBS 正常。
8. **配置/现场**：上位机打包会覆盖包内配置；现场 COM/速度/阈值/标定要同步。采集机与开发机是两台 PC。
9. **ADC 采样时间 28 周期**：当前代码为 `ADC_SampleTime_28Cycles`，改动/调试前确认是否为现场有意设置；文件头注释未同步。

---

## 8. 给 AI 的开发约定

- 回答与新增注释用中文简体；新增业务代码按项目中文 Doxygen 风格，不随意改已有 `[NEW]`/中文注释。
- 先读文档和代码，再列计划；有不确定先问用户，不猜硬件参数/寄存器/现场配置。
- 外科手术式修改：只改必要文件，不顺手重构；不删除用户文件；不自动 git commit；不自动部署云端。
- 固件保持分层：`APP → SERVICE → PLATFORM ← IMPLEMENT → VENDOR`，SERVICE 不直接碰寄存器。
- 根据改动范围做固件构建、上位机回归、云端测试或独立打包，不能把离线结论当成现场验收。
- 每次修改后按 [AGENTS.md](AGENTS.md) 同步开发进度与相关文档，涉及协议时同步两端。
