# C100m 4G 模块 OTA 升级 STM32F4 固件指南

> **适用对象**：YED-C100m **银尔达 DTU 透传固件版**（Air780EP）+ STM32F4；存储分区示例以 **STM32F407ZGT6、1 MiB Flash** 为例。  
> **主要读者**：负责生成 STM32 代码的 AI 编程助手，以及进行评审、调试和量产的工程师。  
> **文档版本**：v1.0，整理日期 2026-11-10。  
> **目标**：让 AI 在不了解 C100m 的情况下，也能按本文实现“版本检查 → DTU 下载 → 串口分包接收 → 完整校验 → Bootloader 安装 → 新 APP 确认”的 OTA 功能。

---

## 0. 给开发 AI 的任务说明（可直接复制）

你负责开发 STM32F4 的 Bootloader、APP 端 OTA 接收程序和必要的上位机打包/测试工具。4G 模块是银尔达 YED-C100m DTU 透传固件版，网络下载由模块完成，**不要在 STM32 上实现 HTTP/MQTT 客户端来下载固件，也不要把本文命令当成合宙 AT 指令**。

必须遵守以下约束：

1. 使用 DTU 的 `upcheck`、`upin`、`upsta` 机制；命令严格以 `\r\n` 结尾。
2. WEB 升级参数中的“数据识别码”选择 `UPFILE` 模式，按 `UPFILE:总长度:当前长度:本包长度:二进制数据` 解析。
3. UART 是**无边际字节流**。DMA 完成、半完成或 IDLE 只表示当前收到一段字节，不等于一个 DTU 升级包；必须处理任意拆包、粘包和二进制负载。
4. `UPFILE` 负载按本包长度精确消费。负载中可能出现 `UPFILE:`、`config`、`\r\n`、0x00 等任意内容，禁止使用字符串函数处理固件，禁止在负载中搜索标志来分包。
5. 升级期间不要向 DTU 发送其他 `config` 命令。`upsta=0` 只表示 DTU 下载流程成功，不表示 STM32 已校验、安装或启动成功。
6. 接收完成后必须检查总长度、产品型号、硬件版本、APP 链接地址、负载 CRC32；量产版本还应验证数字签名。全部通过并持久化升级元数据后才能复位。
7. Bootloader 必须独立于 APP。下载或安装中断电时，不得因元数据半写而跳转到无效程序；元数据采用双记录、序号和记录 CRC。
8. 示例 Flash 地址只适用于本文指定的 STM32F407ZGT6 分区。移植时必须依据实际料号、Flash 容量和扇区表修改，不得直接套用。
9. 串口 ISR 只维护 DMA/环形缓冲区，不擦写 Flash、不打印大量日志、不调用阻塞函数。Flash 操作在主循环或受控任务中执行。
10. 官方资料未明确 `UPFILE` 的“当前长度”究竟表示包起始偏移还是接收后累计长度。初版代码可以保存该字段用于日志，但先按顺序写入；只有实测确认语义后才用它做偏移校验或随机寻址。
11. 不使用未经本文或官方资料证实的 DTU 命令、ACK、断点续传控制或每包 CRC 机制。缺失能力由 MCU 端完整 CRC、超时重启和重新升级解决。
12. 生成代码时划分清晰模块，提供可替换的 HAL/裸机移植接口和主机侧单元测试。参考代码是工程骨架，必须结合原理图、STM32 实际型号和编译环境审查、编译及实测。

建议 AI 交付：`ota_config.h`、`ota_ctrl.c`、`upfile_parser.c`、`ota_package.c`、`ota_meta.c`、`ota_storage.c`、`ota_crc32.c`、`bootloader.c`、APP 链接脚本修改、`system_stm32f4xx.c` 修改、`ota_pack.py` 和解析器单元测试。

---

## 1. 先理解：C100m 在 OTA 中负责什么

### 1.1 官方已经明确的能力

- C100m 是基于合宙 Air780EP 的 TTL 核心板，支持银尔达 DTU 透传固件，并支持“给用户设备进行固件升级”。AT 与 DTU 版本硬件不同、不兼容，固件不可互刷。[S1]
- 这里的升级对象是 **STM32 等客户 MCU 的固件**，不是 C100m/DTU 自身固件。Air780 DTU 固件需 **V1.1.12 或更高版本**。[S2][S3][S4]
- DTU 使用 HTTP 从文件服务器分包下载文件，再从绑定串口发送给 MCU。DTU 只尽可能按顺序传输文件，**不负责也不保证客户 MCU 最终升级成功**。[S2][S4]
- MCU 用 `upcheck` 查询 WEB 中配置的文件版本，用 `upin` 启动下载，DTU 结束后主动上报 `upsta`。[S2]
- WEB 可配置每包长度、每包最小间隔、绑定串口和数据识别码。数据识别码可设为 `UPFILE`，从而携带文件总长度和每包长度。[S3]

### 1.2 STM32 必须自己完成的工作

1. 决定是否升级，避免版本相同或降级反复刷写。
2. 准备足够的下载存储区，处理 UART 字节流并拼接文件。
3. 验证包格式、长度、CRC32，量产时验证签名。
4. 维护可靠的升级元数据，断电后可恢复。
5. Bootloader 校验并安装固件，检查向量表后跳转。
6. 新 APP 首启自检并确认；失败时进入恢复流程，或在有旧版本备份时回滚。

### 1.3 总体数据流

```text
编译 APP（链接到 APP_ADDR）
        │
        ▼
ota_pack.py：增加产品/硬件/版本/长度/CRC 等包头
        │
        ▼
银尔达文件服务器（文件 ID）或自建 HTTP 文件服务器（支持 Range）
        │  HTTP 分包下载
        ▼
C100m DTU ── UART：UPFILE 分包 ──► STM32F4 APP
  ▲    │                              │
  │    └── upsta 状态                 ├─ 解析包头、顺序写下载区
  │                                   ├─ 全文件 CRC/签名校验
  └── upcheck / upin                  └─ 写 OTA_READY 后复位
                                          │
                                          ▼
                                   STM32 Bootloader
                                   校验下载区 → 擦写 APP 区
                                   → 再校验 → 跳转 → APP 确认
```

**重要边界**：DTU 是“下载器和串口传输器”，不是 STM32 Bootloader，也不理解 STM32 Flash 分区。

---

## 2. 硬件连接与前置检查

### 2.1 C100m 与 STM32F4 的推荐接线

以下管脚编号来自 C100m 官方 2×7 排针定义。[S1]

| C100m 管脚 | 名称 | 连接到 STM32F4 | 说明 |
|---|---|---|---|
| 1 | VIN | 外部 5～12 V 电源正极 | 官方要求 10 W 电源，推荐 5 V 以上；保证 4G 发射瞬时电流 |
| 2 | GND | 电源地、STM32 GND | 必须共地 |
| 10 | TXD | 所选 USART_RX | C100m 输出，和 STM32 RX 交叉连接 |
| 11 | RXD | 所选 USART_TX | C100m 输入，和 STM32 TX 交叉连接 |
| 12 | VCCIO | **3.3 V 系统悬空** | 官方说明：3.3 V 兼容应用下 VCCIO 悬空；不要接 5 V |
| 9 | RST | 一个可控 GPIO | 官方定义高电平持续 1 s 复位；用于 DTU 升级异常后的硬件恢复 |
| 6 | G27/NET LED | 可选 GPIO 输入 | 网络状态指示，高电平有效；不应代替升级协议状态机 |
| 7 | G26/RDY LED | 可选 GPIO 输入 | 服务器连接状态指示，高电平有效 |

注意：

- C100m 的 TTL 主串口支持 3.3 V/5 V 电平，参数范围为 1200～460800 baud。首次联调建议 **115200、8N1**，稳定后再考虑提高波特率。[S1]
- 主串口与第二路 TTL 串口不要混淆。C100m 官方将固件升级功能绑定在主串口 TTL1；WEB 的“绑定通讯串口”也必须选择实际连接 STM32 的串口。[S1][S3]
- RST GPIO 上电默认不要误输出高电平。复位时拉高至少 1 s，再释放，并等待模块重新联网。
- 安装天线和有效 SIM 卡。NET LED 500 ms 或 1000 ms 闪烁一次可作为网络正常的现场检查依据，但最终仍以业务流程实测为准。[S4]
- 不要只依赖电脑 USB 口给 4G 模块供电。电源压降会导致下载中断、反复重启等难以定位的问题。
- 在 PCB 上预留 STM32 调试串口、SWD 和 C100m UART 测试点，方便抓取原始升级字节流。

### 2.2 开始编码前的检查表

- [ ] 实物是 **DTU 透传固件版**，不是不兼容的 AT 硬件版本。
- [ ] DTU 固件版本 ≥ V1.1.12。
- [ ] STM32 完整料号、Flash 容量、原理图、电源和串口连接已确认。
- [ ] Bootloader 和 APP 的链接地址、向量表偏移和 Flash 扇区表已确认。
- [ ] 已有可正常运行的 APP，并能用 SWD 恢复整片 Flash。
- [ ] 已在银尔达平台完成设备、分组和设备分组分配。[S4]

---

## 3. 银尔达 WEB 平台配置

平台入口：<https://dtu.yinerda.com>。测试平台：<http://test.yinerda.com>。[S4]

在分组参数的“固件升级”部分配置：[S3]

| 参数 | 配置方法 |
|---|---|
| 是否启动 | 启用，并确保其余参数完整正确 |
| 文件版本号 | 自定义版本，例如 `1.0.1`；`upcheck` 返回的就是这个字符串 |
| 文件获取方式 | 二选一：银尔达文件服务器的“文件 ID”，或自建服务器“下载 URL” |
| 文件下载路径 | 文件 ID 方式填文件管理中的 ID；URL 方式填实际下载地址 |
| 绑定通讯串口 | 选择 C100m 与 STM32 相连的主 TTL 串口 |
| 每包长度 | 官方用于避免超过 MCU 串口/内存接收能力；初次建议 1024 字节，实测后调整 |
| 每包间隔 | 是包间**最小**间隔，网络延迟会使实际间隔更大；115200 下可先从 50～100 ms 试起 |
| 数据识别码 | 推荐启用 `UPFILE` 格式，不建议初版使用完全无标记的纯透传 |

上表中的 1024 字节和 50～100 ms 是**工程调试起点，不是官方固定默认值**。必须依据波特率、Flash 写入耗时、环形缓冲区高水位和丢字节情况进行调整。

### 3.1 两种文件服务器

**方式 A：银尔达文件服务器**

1. 在文件管理中上传打包后的 OTA 文件。
2. 复制文件 ID 到升级参数。
3. 更新版本号并保存分组参数。
4. 确认设备已获得新分组参数；不要假定网页保存后所有在线设备都立即同步。

官方命令手册说明：银尔达升级文件服务器限制为**一小时内 6 次、一天 10 次**；超限后需在账号下解除文件限制才能重新下载。[S2] 因此测试脚本禁止循环调用 `upin`，量产升级也应有退避策略。

**方式 B：自建 HTTP 文件服务器**

官方要求支持断点续传。[S3] 上线前验证：

- Range 请求返回正确的 `206 Partial Content`、`Content-Range` 和分段长度。
- 下载期间文件内容、长度和 URL 不发生变化；新版本使用新文件名/新 URL。
- 不存在把 404/502 HTML 错误页当固件返回的情况。
- 服务器超时、并发和流量策略能够支撑设备数量。

官方升级命令文档明确描述的是 HTTP 下载。不要因为 C100m 其他功能支持 HTTPS，就未经验证地假定“MCU 固件升级 URL”一定支持某种 HTTPS/TLS 配置；需要时应查最新文档或向厂商确认并实测。

---

## 4. DTU 串口协议（AI 必须严格实现）

### 4.1 查询版本：`upcheck`

请求：

```c
"config,get,upcheck\r\n"
```

有配置时的应答示例：

```text
config,upcheck,ok,V1.1.1\r\n
```

无有效升级配置时：

```text
config,upcheck,error\r\n
```

该版本字符串由 WEB 配置，不包含 STM32 固件长度或 CRC。建议把版本编码规则固定为语义化版本，并在 OTA 包头中再放一份机器可比较的数值版本、产品 ID 和硬件 ID。

### 4.2 启动下载：`upin`

请求：

```c
"config,set,upin\r\n"
```

应答：

```text
config,upin,ok\r\n
```

或：

```text
config,upin,error\r\n
```

官方说明：只要 WEB 配置了参数，进入升级模式就会返回成功；`ok` 后约 **3 s** 开始请求固件。[S2] 因此 MCU 应在发送 `upin` **之前**完成接收缓冲区、下载区擦除和元数据准备。

### 4.3 下载结果：`upsta`

这是 DTU 主动上报，不需要 MCU 查询：

```text
config,upsta,ok,0\r\n
```

状态码：[S2]

| 状态码 | 官方含义 | MCU 建议处理 |
|---:|---|---|
| 0 | 升级成功（指 DTU 下载流程） | 继续核对 MCU 已收长度和完整 CRC；不能直接认定刷机成功 |
| 1 | 无权限 | 停止本次流程，检查平台配置/账号权限，不频繁重试 |
| 2 | 文件不存在 | 检查文件 ID、URL 和发布配置 |
| 3 | 文件限制下载（超频率） | 退避，按平台规则处理，不循环重试 |
| 4 | 网络异常 | 记录失败，稍后重试或恢复 DTU |

### 4.4 `UPFILE` 数据格式

WEB“数据识别码”启用后，每个下载包的格式为：[S3]

```text
"UPFILE:" + "文件总长度:" + "当前长度:" + "本包长度:" + 二进制数据
```

前四个字段是 ASCII 字符串并用冒号分隔。一个示意包为：

```text
UPFILE:39012:0:1024:<随后的 1024 个字节就是文件内容>
```

解析规则：

1. 在**预期包头边界**识别 `UPFILE:`，依次解析总长度、当前长度和本包长度。
2. 读到第 4 个冒号后，后续 `本包长度` 个字节全部视为二进制负载，即使其中包含冒号、换行、0x00 或 `UPFILE:`。
3. 负载消费完后，才重新进入“包头或 ASCII 状态应答”解析状态。
4. 包头自身可能被拆成多次 UART 回调；负载也可能和下一包头或 `config,upsta` 粘在同一次回调中。
5. `文件总长度`是上传对象的总长度。如果使用本文的 64 字节自定义包头，它等于 `64 + APP 原始 bin 长度`。
6. 官方未明确“当前长度”的起点/累计语义。先用已知小文件抓首包、第二包和末包确认；在此之前只记录该字段，写入位置由 MCU 已接收负载长度决定。
7. 官方没有在该格式中说明每包 CRC、MCU 每包 ACK、转义或重传控制。不能把 UDP/TCP/HTTP 的可靠性等同于 UART 写入 Flash 的完整性，最终 CRC 必须执行。

### 4.5 官方升级注意事项

以下来自 DTU 命令手册，应直接转化为软件约束：[S2]

- 升级时当前串口的自动轮询停止，网络下发到该串口的普通数据被过滤；本地 `config` 命令逻辑仍存在，但**不要发送命令，只接收数据**。
- 其他网络通道的数据不会透传到升级串口，其他串口通道不受影响。
- HTTP 每一包最大超时时间为 5 s，网络异常会重试 3 次，失败后退出升级模式。
- 任意两个包间隔超过 60 s，可认为升级失败或异常。MCU 可使用略大于 60 s 的接收看门狗，并结合 `upsta` 判断。
- 升级过程中没有停止升级命令；`reboot` 虽可应答但不会生效。需要中止时只能复位或重新上电 DTU。
- 升级过程中 DTU 理论上不会自动重启，网络维护和自动重启逻辑会退出。
- `upsta` 可能与最后一个升级包一起传给串口；其上报与最后一次通信至少间隔 5 s。
- 下载包过大时，尤其要检查“最后一包 + upsta”的粘包处理。

---

## 5. STM32F407ZGT6 示例存储设计

### 5.1 推荐入门架构：Bootloader + 单 APP + 下载区

以下示例适用于 **1 MiB、单 Bank 的 STM32F407ZGT6**，并假定 32 KiB 能容纳 Bootloader。STM32F40x/41x 的 Flash 扇区大小不一致，必须按扇区边界分区。[S5]

| 区域 | 地址范围 | 扇区 | 大小 | 用途 |
|---|---|---|---:|---|
| Bootloader | `0x08000000～0x08007FFF` | 0～1 | 32 KiB | 独立启动、校验、安装、跳转 |
| 元数据 A | `0x08008000～0x0800BFFF` | 2 | 16 KiB | 双记录槽 A |
| 元数据 B | `0x0800C000～0x0800FFFF` | 3 | 16 KiB | 双记录槽 B |
| APP | `0x08010000～0x0807FFFF` | 4～7 | 448 KiB | 当前运行程序 |
| 下载区 | `0x08080000～0x080FFFFF` | 8～11 | 512 KiB | 存放新 APP 原始负载，不含 OTA 包头 |

对应编译常量：

```c
#define OTA_BOOT_ADDR       0x08000000u
#define OTA_META_A_ADDR     0x08008000u
#define OTA_META_B_ADDR     0x0800C000u
#define OTA_APP_ADDR        0x08010000u
#define OTA_APP_MAX_SIZE    0x00070000u  /* 448 KiB */
#define OTA_STAGING_ADDR    0x08080000u
#define OTA_STAGING_SIZE    0x00080000u  /* 512 KiB */
#define OTA_PACKAGE_HEADER_SIZE 64u
```

约束：

```text
APP 原始 bin 长度 = payload_len
OTA 包总长度 = 64 + payload_len
容量要求：payload_len ≤ min(OTA_APP_MAX_SIZE, OTA_STAGING_SIZE)
```

负载写入下载区时会去掉 64 字节包头，所以下载区只需要容纳 `payload_len`，不需要容纳完整 OTA 包。OTA 包总长度最多可比下载区容量大 64 字节；接收解析器仍须先检查包头和各个长度字段，防止整数溢出或越界写入。

> **移植警告**：STM32F401/F411/F429 等型号容量、扇区和 Bank 组织可能不同；甚至同为 F4 也不能共用这张表。如果 Bootloader 超过 32 KiB，必须整体重排，不能侵占元数据或 APP。

### 5.2 这种分区能保证什么、不能保证什么

**可以保证的恢复能力**：

- 下载中断电：旧 APP 尚未擦除，重启继续运行旧 APP。
- `OTA_READY` 后、安装过程中断电：Bootloader 重新验证下载区，从头擦写 APP，直到得到完整可启动镜像。
- 元数据写入中断电：另一个有效记录仍可被选中。

**不能自动保证旧版本回滚**：安装时旧 APP 已被擦除，下载区又只保存新 APP。如果新 APP 启动后自检失败，没有旧 APP 可直接跳回，只能进入 Bootloader 恢复模式或重新安装有效镜像。

如果产品要求“新固件运行异常自动回到旧版本”，必须额外设计：

- 两个可容纳 APP 的运行槽（真正 A/B），并保留旧槽直到新槽确认；或
- 足够大的外部 SPI Flash，同时保存旧镜像和新镜像；或
- 其他经过验证的旧版本备份机制。

**不要把“有下载区”误写成“天然支持旧版本回滚”。**

---

## 6. OTA 文件格式与打包工具

### 6.1 为什么建议在 bin 前增加自定义包头

DTU 的 `upcheck` 只提供版本字符串，`UPFILE` 只提供传输长度信息，都没有提供产品匹配和完整 CRC。本文定义一个简单的 v1 OTA 包：

```text
┌───────────────────────┬────────────────────────────┐
│ 64 字节小端 OTA 包头  │ APP 原始 bin（负载）       │
└───────────────────────┴────────────────────────────┘
```

包头字段：

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | `char[4]` | magic | 固定 `YOTA` |
| 4 | `uint16_le` | header_version | v1 固定为 1 |
| 6 | `uint16_le` | header_size | v1 固定为 64 |
| 8 | `uint32_le` | product_id | 产品型号，用户统一分配 |
| 12 | `uint32_le` | hw_id | 硬件版本，用户统一分配 |
| 16 | `uint32_le` | fw_version | 建议 `(major<<16)|(minor<<8)|patch` |
| 20 | `uint32_le` | load_addr | 必须等于 `OTA_APP_ADDR` |
| 24 | `uint32_le` | payload_len | 原始 bin 字节数 |
| 28 | `uint32_le` | payload_crc32 | 与 Python `zlib.crc32` 一致的软件 CRC |
| 32 | `uint32_le` | flags | v1 填 0 |
| 36 | `uint32_le` | signature_len | v1 填 0；签名方案升级时另行定义 |
| 40 | `byte[20]` | reserved | 全 0，接收端 v1 可要求全 0 |
| 60 | `uint32_le` | header_crc32 | 对前 60 字节计算同一 CRC32 |
| 64 | — | payload | APP 原始 bin |

MCU 接收时先收集 64 字节包头并校验，随后只把 payload 写入下载区。不要把这个 OTA 包头一起复制到 APP 运行地址。

CRC32 用于发现传输/写入错误，**不能防止恶意伪造固件**。量产需要数字签名时，应定义新版本包格式，由 Bootloader 使用内置公钥验证签名；仅使用 HTTPS 或 CRC 都不能替代固件来源认证。

### 6.2 参考打包脚本 `ota_pack.py`

```python
#!/usr/bin/env python3
import argparse
import struct
import zlib
from pathlib import Path

HEADER_SIZE = 64
# magic, version, size, 8 个 uint32，20 字节保留区；最后再追加 header_crc32
HEADER_WITHOUT_CRC = "<4sHHIIIIIIII20s"
assert struct.calcsize(HEADER_WITHOUT_CRC) == 60

def auto_int(s):
    return int(s, 0)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input", type=Path, help="链接到 OTA_APP_ADDR 的原始 .bin")
    ap.add_argument("output", type=Path)
    ap.add_argument("--product", type=auto_int, required=True)
    ap.add_argument("--hw", type=auto_int, required=True)
    ap.add_argument("--version", required=True, help="例如 1.2.3")
    ap.add_argument("--load-addr", type=auto_int, default=0x08010000)
    args = ap.parse_args()

    major, minor, patch = (int(x) for x in args.version.split("."))
    if not (0 <= major <= 255 and 0 <= minor <= 255 and 0 <= patch <= 255):
        raise ValueError("版本每段必须在 0..255")
    fw_version = (major << 16) | (minor << 8) | patch

    payload = args.input.read_bytes()
    if len(payload) == 0:
        raise ValueError("空固件")
    payload_crc = zlib.crc32(payload) & 0xFFFFFFFF

    hdr = struct.pack(
        HEADER_WITHOUT_CRC,
        b"YOTA", 1, HEADER_SIZE,
        args.product, args.hw, fw_version, args.load_addr,
        len(payload), payload_crc, 0, 0, bytes(20)
    )
    hdr += struct.pack("<I", zlib.crc32(hdr) & 0xFFFFFFFF)
    assert len(hdr) == HEADER_SIZE
    args.output.write_bytes(hdr + payload)

    print(f"payload_len={len(payload)}")
    print(f"package_len={len(hdr) + len(payload)}")
    print(f"payload_crc32=0x{payload_crc:08X}")
    print(f"fw_version=0x{fw_version:08X}")

if __name__ == "__main__":
    main()
```

示例：

```bash
python3 ota_pack.py app.bin app_v1.0.1.yota \
  --product 0x00010001 --hw 1 --version 1.0.1 \
  --load-addr 0x08010000
```

上传的是生成的 `.yota` 文件，不是原始 `app.bin`。

### 6.3 MCU 端 CRC32

为避免 STM32F4 硬件 CRC 外设与 PC/zlib 在多项式、输入反射、初值、结果异或和字节序上的差异，初版建议统一使用以下软件 CRC：

```c
#include <stdint.h>
#include <stddef.h>

uint32_t ota_crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}
```

已知测试向量：ASCII `123456789` 的结果必须为 `0xCBF43926`。流式计算时把上一次返回值直接传给下一次 `ota_crc32_update`，最后与包头中的 CRC 比较。

---

## 7. STM32 APP 端软件设计

### 7.1 模块划分

| 模块 | 责任 |
|---|---|
| `ota_ctrl` | 版本检查、启动升级、超时、错误退避、复位决策 |
| `upfile_parser` | 跨 UART 回调解析包头、精确截取二进制负载 |
| `ota_package` | 收集并验证 64 字节包头，剥离包头，统计负载长度和 CRC |
| `ota_storage` | 下载区擦除、顺序写、回读；隔离内部 Flash/外部 SPI Flash 差异 |
| `ota_meta` | 双槽元数据、状态提交、掉电恢复 |
| `ota_crc32` | 与打包脚本一致的 CRC |
| `bootloader` | 启动决策、安装、二次校验、向量表检查和跳转 |
| `app_confirm` | 新 APP 首启自检并写入确认状态 |

### 7.2 UART 接收要求

推荐 DMA 循环接收 + 环形缓冲区，或等效双缓冲方案：

- DMA 半传输、全传输、IDLE 回调只更新可读区间或把数据块放入环形缓冲区。
- 主循环调用 `ota_rx_feed(buffer, length)`；解析器不知道也不依赖 DMA 回调边界。
- 缓冲区初版可从 4～8 KiB 起步，但必须记录高水位和溢出计数；大小不是越大越好，应结合 RAM 和最大处理阻塞时间计算。
- Flash 写入放在主循环。STM32F407 的内部 Flash 编程/擦除会影响取指和系统实时性，禁止在长 Flash 操作期间关闭中断或输出大量日志。
- 在发送 `upin` 前完成整个下载区擦除，避免下载刚开始就长时间擦除。
- 如果环形缓冲区溢出、UART 出现 ORE/FE/NE 错误或存储写失败，本次下载必须失败，不能继续拼文件。

115200、8N1 下，理论字节约为 11520 B/s。1024 字节负载仅线上传输就约需 89 ms，尚未计包头、包间隔和 Flash 写入。可据此估算包间隔，但最终以实测高水位为准。

### 7.3 `UPFILE` 解析状态机

建议只有两个核心模式：

```text
RX_HEADER_OR_ASCII
  ├─ 收满 UPFILE:总长度:当前长度:本包长度: → RX_PAYLOAD
  ├─ 收满一行 config,... → 交给 DTU 命令应答解析器
  └─ 非预期二进制、非法数字、字段溢出或包头超长 → 本次升级失败

RX_PAYLOAD
  ├─ 每次取 min(当前输入长度, 本包剩余长度)，直接交给包数据处理
  ├─ 本包剩余长度变为 0 → 回到 RX_HEADER_OR_ASCII
  └─ 此模式绝不识别 config、UPFILE、CRLF 或其他“标志”
```

解析伪代码：

```c
while (input_len > 0) {
    if (mode == RX_PAYLOAD) {
        n = min(input_len, packet_remaining);
        if (ota_package_feed(input, n) != OK) return OTA_ERR_STORAGE;
        input += n;
        input_len -= n;
        packet_remaining -= n;
        last_progress_ms = millis();
        if (packet_remaining == 0) {
            mode = RX_HEADER_OR_ASCII;
            header_len = 0;
        }
        continue;
    }

    byte = *input++;
    input_len--;
    append_to_small_header_buffer(byte);  /* 建议上限 64 字节，溢出即失败 */

    if (已经获得完整 UPFILE 包头) {
        解析三个十进制字段，检查加法/转换溢出；
        要求 total_len > 64、packet_len > 0；
        要求 total_len <= 64 + 下载区容量；
        要求已收总长度 + packet_len <= total_len；
        packet_remaining = packet_len;
        mode = RX_PAYLOAD;
        header_len = 0;
    } else if (已经获得一行以 CRLF 结尾的 ASCII) {
        处理 config,upin / config,upsta 等应答；
        header_len = 0;
    }
}
```

额外要求：

- 十进制解析不能用未检查越界的 `atoi`；推荐显式累积并检查 `value > (UINT32_MAX-digit)/10`。
- `本包长度`不应大于 WEB 配置值加一个合理裕量；超过即失败。
- 包头不能假定以 `\r\n` 结尾；第 4 个冒号才是二进制负载起点。
- 失步时不要在整个二进制流中反复搜索 `UPFILE:`，因为负载可能天然包含该字符串。发生非法状态应终止本次下载并重新升级，而不是冒然写入未知偏移。
- 初版按顺序写负载。实测确认“当前长度”语义后，可增加每包位置一致性检查；CRC 仍不可省略。

### 7.4 APP 端 OTA 控制状态机

```text
IDLE
  │ 收到服务器升级通知，或按产品策略定期检查
  ▼
CHECK_SEND → 等 upcheck 应答
  │ 版本不需要升级 → IDLE
  │ 版本需要升级
  ▼
PREPARE
  ├─ 校验产品允许升级、下载区容量足够
  ├─ 停止可能干扰升级的业务写入，保留必要看门狗
  ├─ 擦除下载区，清空接收器/包解析器
  └─ 元数据提交 DOWNLOADING
  ▼
UPIN_SEND → 等 config,upin,ok
  ▼
RECEIVING
  ├─ 收 UPFILE，更新长度/CRC，刷新进度看门狗
  ├─ upsta 1/2/3/4 → ERROR
  ├─ 60 s 以上无数据/无状态 → TIMEOUT
  └─ 收满声明总长度 → VALIDATE
  ▼
VALIDATE
  ├─ 包头、产品/硬件/版本、地址、负载长度、CRC、签名全部通过
  ├─ 显式错误 upsta 到达 → ERROR
  ├─ 提交 OTA_READY，并回读确认
  └─ 等待合理的 upsta 尾部时间，避免立即复位截断串口日志
  ▼
REBOOT → Bootloader

ERROR/TIMEOUT
  ├─ 保留旧 APP，记录错误，清理本次接收上下文
  ├─ 必要时通过 RST 管脚复位 DTU（高电平至少 1 s）
  └─ 退避后回到 IDLE；禁止立即无限重试
```

关于尾部处理：如果已经收满全部文件且 CRC 通过，但 `upsta` 因异常没有到达，可记录“状态上报缺失”并按产品策略决定是否接受完整有效文件；若收到明确非零 `upsta`，建议放弃本次结果。无论采用哪种策略，都不能用 `upsta=0` 替代本地长度和 CRC 校验。

### 7.5 元数据结构与掉电安全

参考记录：

```c
typedef enum {
    OTA_META_EMPTY = 0,
    OTA_META_DOWNLOADING,
    OTA_META_READY,
    OTA_META_COPYING,
    OTA_META_TRIAL,
    OTA_META_CONFIRMED,
    OTA_META_FAILED
} ota_meta_state_t;

typedef struct {
    uint32_t magic;          /* 例如 0x4F544131，即 "OTA1" */
    uint32_t format_version;
    uint32_t sequence;       /* 每次提交递增 */
    uint32_t state;
    uint32_t product_id;
    uint32_t hw_id;
    uint32_t fw_version;
    uint32_t load_addr;
    uint32_t payload_len;
    uint32_t payload_crc32;
    uint32_t boot_attempts;
    uint32_t last_error;
    uint32_t record_crc32;   /* 对此字段之前的全部字节计算 */
} ota_meta_t;
```

双槽提交流程：

1. 读取 A/B 两个槽，分别检查 magic、格式版本、合理状态和记录 CRC。
2. 选择序号最大的有效记录作为当前状态；序号回绕策略要定义。
3. 新记录写入**另一个槽**：先擦另一个槽，再写完整记录，回读并验证 CRC。
4. 新槽验证成功前，旧槽必须保持有效。新槽成功后可作废旧槽，也可保留并由序号选择。
5. 只在关键状态变化时写元数据，**不要每收一包就写 Flash**，以免磨损并增加掉电风险。
6. `OTA_READY` 表示新镜像已经完整验证；`OTA_COPYING` 必须在擦除旧 APP 前提交；`OTA_TRIAL` 在跳转前提交；`OTA_CONFIRMED` 只由新 APP 写入。

---

## 8. Bootloader 设计

### 8.1 启动决策

```c
meta = ota_meta_load_latest_valid();

if (meta.state == OTA_META_READY || meta.state == OTA_META_COPYING) {
    if (staging_image_matches_meta_and_crc()) {
        ota_meta_commit(OTA_META_COPYING);  /* 必须先于擦除 APP */
        erase_all_app_sectors();
        copy_staging_payload_to_app_and_readback();
        if (crc32(app_payload) == meta.payload_crc32 && app_vector_valid()) {
            ota_meta_commit(OTA_META_TRIAL);
            jump_to_app();
        }
    }
    enter_recovery_or_keep_old_app_if_still_valid();
}

if (meta.state == OTA_META_TRIAL) {
    if (meta.boot_attempts >= MAX_TRIAL_BOOTS) {
        ota_meta_commit(OTA_META_FAILED);
        rollback_if_old_image_exists();      /* 单 APP 示例没有旧镜像可回滚 */
        enter_recovery_mode();
    } else {
        increment_trial_attempts_and_commit();
        if (app_matches_meta() && app_vector_valid()) jump_to_app();
    }
}

if (app_vector_valid()) jump_to_app();       /* 含 DOWNLOADING/CONFIRMED/无升级记录 */
enter_recovery_mode();
```

要点：

- `READY` 和 `COPYING` 都允许从头安装，覆盖“安装中断电后重启”的情况。
- 安装完成后重新读取 **APP 区实际字节**计算 CRC，不能只相信写函数返回值。
- Bootloader 每次启动不应无条件等待 4G 或长时间串口命令，避免设备无法启动。
- 初版不要通过同一 OTA 流程升级 Bootloader 自身；先用 SWD 固定并充分验证。

### 8.2 向量表检查与跳转骨架

```c
#include "stm32f4xx.h"
#include <stdint.h>
#include <stdbool.h>

typedef void (*app_entry_t)(void);

static bool app_vector_valid(uint32_t app_addr, uint32_t app_size)
{
    uint32_t sp  = *(volatile uint32_t *)(app_addr + 0u);
    uint32_t rst = *(volatile uint32_t *)(app_addr + 4u);
    uint32_t pc  = rst & ~1u;

    /* 按实际 F407 RAM/链接脚本调整；栈顶可等于 RAM 末尾 */
    bool sp_main = (sp >= 0x20000000u && sp <= 0x20020000u);
    bool sp_ccm  = (sp >= 0x10000000u && sp <= 0x10010000u);
    bool pc_app  = (pc >= app_addr && pc < app_addr + app_size);

    return (sp_main || sp_ccm) && ((rst & 1u) != 0u) && pc_app;
}

static void jump_to_app(uint32_t app_addr)
{
    uint32_t sp  = *(volatile uint32_t *)(app_addr + 0u);
    uint32_t rst = *(volatile uint32_t *)(app_addr + 4u);

    /* 停止 Bootloader 使用过的 UART/DMA/TIMER/USB 等，并清除挂起中断 */
    board_quiesce_peripherals();
    __disable_irq();
    SysTick->CTRL = 0;
    SysTick->LOAD = 0;
    SysTick->VAL  = 0;

    for (uint32_t i = 0; i < 8; ++i) {
        NVIC->ICER[i] = 0xFFFFFFFFu;
        NVIC->ICPR[i] = 0xFFFFFFFFu;
    }

    SCB->VTOR = app_addr;
    __DSB();
    __ISB();
    __set_MSP(sp);
    __DSB();
    __ISB();

    ((app_entry_t)(uintptr_t)rst)();
    while (1) { }
}
```

这段代码只展示顺序，仍需按实际工程实现 `board_quiesce_peripherals()`，并复核 FPU、MPU、时钟、Cache（若适用）、DMA 和中断状态。不要在尚有 DMA 写内存时跳转。

### 8.3 APP 工程必须同步修改

以示例 `OTA_APP_ADDR = 0x08010000` 为例：

**GCC 链接脚本：**

```ld
FLASH (rx) : ORIGIN = 0x08010000, LENGTH = 448K
```

**向量表偏移：** 在 `system_stm32f4xx.c` 中设置与 APP 地址一致的 `VECT_TAB_OFFSET`，或在 APP 最早启动阶段明确设置：

```c
SCB->VTOR = OTA_APP_ADDR;
```

同时检查：

- Keil/IAR 的 ROM 起始地址和大小也要改。
- 生成的是原始 bin，不包含 Bootloader，不夹带 `.hex` 地址记录。
- APP 的启动文件、链接脚本、中断向量表和下载算法地址一致。
- APP 与 Bootloader 使用相同的产品 ID、硬件 ID、版本编码和元数据格式。
- APP 首启自检完成后调用 `ota_confirm_running_app()`；不要以“4G 已联网”作为唯一确认条件，否则现场断网会误杀好固件。
- 自检至少覆盖关键外设、配置区和主要任务启动；确认前保持看门狗可恢复。

---

## 9. 推荐的开发与联调顺序

### 阶段 A：只用电脑验证 DTU，不写 STM32 Flash

1. 用 USB-UART 连接 C100m 主串口，按 WEB 教程配置普通透传并确认设备在线。
2. 配置一个很小的测试文件，启用 `UPFILE`。
3. 电脑发送 `config,get,upcheck\r\n`，保存原始应答。
4. 发送 `config,set,upin\r\n`，用能保存二进制的串口工具/Python 脚本抓取完整流。
5. 离线解析抓包，核对文件总长度、每包长度、末包和 `upsta`；比较重建文件与服务器原文件的 SHA-256/CRC。
6. 明确记录“当前长度”的首包、第二包数值语义，作为后续代码依据。
7. 测试无文件、错误 URL、断网和限频场景，核对 `upsta`。

### 阶段 B：不用 4G，先验证 Bootloader

1. 用 SWD 烧写 Bootloader 和链接到 APP 地址的旧 APP。
2. 用调试器预置一个已知有效的新镜像到下载区，并构造有效元数据。
3. 验证 READY → COPYING → TRIAL → CONFIRMED 全流程。
4. 在擦除 APP、复制到 10%/50%/99%、写元数据等位置分别断电，确认重启行为符合设计。
5. 写入错误 CRC、错误 SP、错误 Reset_Handler，Bootloader 必须拒绝跳转。

### 阶段 C：STM32 接收小文件

1. APP 只接收并写下载区，不复位安装。
2. 用已知模式的小文件检查每个偏移、长度和 CRC。
3. 人为把 UART 数据按每 1 字节、随机块、包头与负载混合块喂给解析器测试。
4. 检查 DMA 错误、环形缓冲区高水位和 Flash 回读错误。

### 阶段 D：完整 OTA 与故障注入

先执行 `1.0.0 → 1.0.1`，用 LED、串口或版本查询确认新 APP 运行，再测试异常。

---

## 10. 必做测试与验收标准

### 10.1 解析器主机单元测试

- [ ] 每 1 字节输入一次，仍能解析完整文件。
- [ ] 随机拆分包头、数字字段、负载和 `upsta`。
- [ ] 多个 `UPFILE` 包合并在一次输入中。
- [ ] 最后一包和 `config,upsta,ok,0\r\n` 合并。
- [ ] 二进制负载含 `UPFILE:`、`config,upsta`、0x00、0xFF、CRLF。
- [ ] 非 4 字节对齐的总长度和最后一包。
- [ ] 空包、超大包、长度溢出、缺冒号、非数字、包头超长均安全失败。
- [ ] UART 环形缓冲区溢出后不会继续生成“看似完整”的镜像。
- [ ] CRC 测试向量 `123456789 → 0xCBF43926`，并与 Python 对随机数据交叉验证。

### 10.2 设备故障注入

| 场景 | 期望结果 |
|---|---|
| `upcheck` 无配置/超时 | 保持旧 APP，记录错误，不进入下载 |
| `upin` 返回 error | 保持旧 APP，不等待固件数据 |
| 文件不存在、无权限、限频 | 正确处理 `upsta` 1/2/3，不无限重试 |
| 下载中拔 SIM/断网 | 超时或收到网络错误，旧 APP 仍可运行 |
| 超过 60 s 无数据无状态 | 判定异常，必要时 RST 恢复 DTU |
| 下载 10%/50%/末包时断电 | 重启运行旧 APP，可稍后重新升级 |
| 安装擦除/复制中断电 | Bootloader 从有效下载区重新安装 |
| 元数据 A 半写/CRC 错 | 选择另一个有效记录 |
| 包头产品/硬件/地址不匹配 | 拒绝安装，不擦旧 APP |
| 负载任意 1 字节改变 | CRC 失败，不进入 READY |
| 新 APP 不确认、反复看门狗复位 | 达到次数后进入恢复；有旧镜像时才执行回滚 |
| DTU 卡死、串口无响应 | RST 复位后业务可恢复，升级状态不损坏 |
| 新 APP 链接地址/VTOR 错误 | 在实验阶段被发现，Bootloader/启动自检不静默通过 |

### 10.3 发布门槛

- 同一版本重复查询不会无意义重复刷写。
- 全量升级、异常恢复和断电测试通过。
- 原始串口抓包与服务器文件可逐字节重建一致。
- 新 APP 的确认逻辑和 Bootloader 的失败策略均经过实际复位测试。
- 量产有灰度发布、版本撤回、失败统计和退避策略。
- 对不可信固件来源有威胁时，已经实现并验证数字签名，而不只是 CRC。

---

## 11. 常见错误（AI 生成代码后重点审查）

1. **把 AT 固件教程用于 DTU 版**：本文不是 `AT+HTTP...` 方案，两种硬件/固件不可混用。
2. **把 UART IDLE 当作一个 DTU 包**：必然在拆包/粘包时出错。
3. **用 `strlen/strcpy/strstr` 处理 bin**：遇到 0x00 或伪造字符串就破坏数据。
4. **在二进制负载中搜索 `UPFILE:`**：负载可能天然包含该字节序列。
5. **收到 `upsta=0` 就直接复位**：可能长度不足、CRC 错或 Flash 写失败。
6. **只校验版本，不校验产品/硬件/链接地址**：可能把其他产品的固件刷入设备。
7. **直接比较 `zlib.crc32` 与默认 STM32 硬件 CRC 结果**：算法参数和字节序可能不同。
8. **APP 没改链接地址或 VTOR**：安装后无法运行或中断异常。
9. **擦除 APP 后才写 COPYING**：中途断电无法可靠判断下一步。
10. **每包更新一次元数据扇区**：Flash 磨损严重，且增加掉电风险。
11. **宣称单 APP + 下载区支持旧版回滚**：旧 APP 已被擦除时无法回滚。
12. **升级中继续发送 config/普通业务数据**：可能与固件流或状态应答混合。
13. **测试脚本连续自动重试**：容易触发银尔达文件服务器频率限制。
14. **把 CRC 当安全签名**：CRC 只能检错，不能阻止恶意固件。
15. **让 Bootloader 长时间等待网络**：4G 故障会扩大成整机无法启动。

---

## 12. 官方未明确、需要实测或向厂商确认的事项

- `UPFILE`“当前长度”的精确计数语义和起始值。
- 客户 MCU 升级文件的最大允许大小、各配置项的取值边界。
- `UPFILE` 包头在异常失步后是否有转义/重同步机制。
- MCU 侧每包 ACK、逐包 CRC、重传请求或跨 MCU 复位续传接口。
- 自建下载 URL 对该升级功能具体支持的 HTTPS/TLS 版本和证书配置。
- 不同 DTU 固件版本是否改变命令应答或文件服务器限频策略。

在这些信息未确认前，采用本文的保守方案：**顺序接收、精确长度、全文件 CRC、掉电重新升级、失败退避、RST 恢复**。

---

## 13. 资料来源与可追溯性

### 银尔达官方资料

- **[S1] C100m 产品说明、硬件参数与管脚定义**  
  <https://yinerda.yuque.com/yt1fh6/4gdtu/ygwhuqxn8ny5lekv>
- **[S2] 12、DTU 透传固件升级客户固件命令**（`upcheck/upin/upsta`、注意事项、状态码和限频）  
  <https://yinerda.yuque.com/yt1fh6/4gdtu/py7g1e2x5rh7tma1>
- **[S3] WEB 配置参数含义说明，第十二节“固件升级”**（文件来源、包长、间隔、绑定串口、`UPFILE`）  
  <https://yinerda.yuque.com/yt1fh6/4gdtu/gsccog81mv0hpii7#OfWeH>
- **[S4] (Air780) DTU 升级客户 MCU 固件实例**  
  <https://yinerda.yuque.com/yt1fh6/4gdtu/sdaxhokk7vbdfhuh>

### ST 资料

- **[S5] RM0090：STM32F405/415、STM32F407/417、STM32F427/437、STM32F429/439 参考手册**  
  <https://www.st.com/resource/en/reference_manual/rm0090-stm32f405415-stm32f407417-stm32f427437-and-stm32f429439-advanced-armbased-32bit-mcus-stmicroelectronics.pdf>
- **[S6] STM32F407ZG 产品页**（实际项目还应下载对应料号最新数据手册）  
  <https://www.st.com/en/microcontrollers-microprocessors/stm32f407zg.html>

### 事实与本文设计的区别

- 命令、状态码、C100m 管脚、`UPFILE` 格式、WEB 参数和升级限制来自上述官方资料。
- 64 字节 `YOTA` 包头、产品/硬件 ID、Flash 示例分区、双槽元数据、状态机、CRC/签名和测试策略是本文给出的 **STM32 工程建议**，不是银尔达规定的协议。
- 厂商文档和 DTU 固件可能更新；量产前应以实际设备版本和最新官方说明复核。

---

## 14. 最小实现清单

如果时间有限，第一版至少实现以下内容，不能继续删减安全边界：

- [ ] C100m DTU V1.1.12+，主 UART 接线正确，RST 可由 STM32 控制。
- [ ] WEB 配置 `upcheck/upin/upsta` 和 `UPFILE` 已用电脑抓包验证。
- [ ] UART DMA + 环形缓冲区，跨回调解析 `UPFILE`，支持末包粘 `upsta`。
- [ ] 独立 Bootloader、APP 链接地址与 VTOR 已修改。
- [ ] 下载区、64 字节包头、产品/硬件/地址/长度/CRC 校验。
- [ ] 元数据双槽和 READY/COPYING/TRIAL/CONFIRMED 状态。
- [ ] 下载中断、安装中断、错误 CRC、新 APP 不确认的故障测试。
- [ ] 明确当前方案是否具备旧版本回滚；没有旧镜像时绝不声称支持回滚。
- [ ] 量产前评估并优先加入固件数字签名。
