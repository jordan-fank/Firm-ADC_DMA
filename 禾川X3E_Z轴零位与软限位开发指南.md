# 禾川 X3E Z 轴固定零位与软限位开发指南

> 面向对象：负责上位机开发的同事 / AI 助手
> 适用硬件：禾川 SV-X3E 伺服驱动器 + SV-X2MH040A-B2LA（17 bit 绝对值编码器，带电池）
> 参考实现：`E:\Desktop\上位机\QTapp_revision\QTapp_revision`（Qt/Python 上位机正本）
> 编写日期：2026-12-19（内容基于真机 COM14 实测与单元测试）

---

## 0. AI 速读（10 条硬结论）

1. **零位不是物理回零，是软件绝对坐标零位**：把用户选定的高位时读到的 `P21.07` 存下来，之后 `当前 mm = (P21.07 - home_abs_pos) / 90`。
2. **回零动作**：读 `P21.07` → `位移 = home_abs_pos - 当前P21.07`（32 位回绕差值）→ 用现有相对定位流程走这个位移。
3. **软限位分两层**：
   - 上位机软限位：每次写 `P08.06` 前读 `P21.07` 算目标，目标超出 `[home + min_mm×90, home + max_mm×90]` 就拒绝下发；
   - 驱动器软限位（可选）：写 `P07.24/P07.26` + `P07.08` 第 4 个十六进制位=1，驱动器自己拦。
4. **前提：驱动器必须是绝对值系统且电池正常**。这台机原来 `P06.47=0`（增量系统），实测断电后 `P21.07` 从 2700 变 0；改成 `P06.47=1` 并做 `P20.06=7` 圈数初始化、装上 3.6V 编码器电池后，实测断电重启 `P21.07 = -2531`、`P21.32(圈数) = -8` 保持不变。
5. **上位机软限位必须放在“唯一必经的底层写位移入口”**（`MotorController.write_displacement`，仅 `slave_id==3`），这样手动升降/自动测量/关闭复位/精度测试/回零全部自动被覆盖，不用逐处加判断。
6. **X/Y 轴（slave 1/2）和新力川/步进品牌不受影响**：拦截器只挂在禾川控制器的 Z（slave 3）上，且只有当前品牌是禾川时生效。
7. **限位规则**：边界包含等号；当前位置已在限位外时，只允许朝限位内运动；启用限位但未设零位 → 拒绝所有 Z 位移；读不到 `P21.07` → 拒绝运动（fail-closed）。
8. **连接后自动回零只允许“已设零位 + 已启用限位 + 当前位置在限位内”才执行**；否则不动并提示。并且先检查 `P06.47`，增量系统直接跳过自动回零（安全拦截）。
9. **驱动器参数地址规则**：组号(十六进制)<<8 + 组内偏移，如 P08.06=`0x0806`、P07.24=`0x0718`、P21.07=`0x1507`；32 位参数低字在前、有符号；写 EEPROM 用 `地址 + 0xE000`。
10. **配置持久化**：零位/限位/自动回零开关保存到上位机 `config.json` 的 `motion.z_axis`；打包 exe 时如果会覆盖 `config.json`，新增键必须同时写进默认配置和实际 `config.json`。

---

## 1. 目标与边界

需要实现的功能：

1. **固定零位**：用户把 Z 轴停在选定的高位（安全参考位），点“当前位置设为零位”，把当前 `P21.07` 存进配置，以后一直有效（重启/断电都在）。
2. **一键回零**：按钮读 `P21.07`，自动算出相对位移回到保存零位。
3. **断电再上电自动回零**：重新连接禾川 Z 后，在满足条件时后台自动回零，不需要再点“回零位”。
4. **软件限位**：以零位为基准的上下限（mm，上升为正、下降为负），防止向下采集时探针撞物体。
   - 第一层：上位机拦截（必须做）；
   - 第二层：驱动器 `P07.24/P07.26/P07.08` 软限位（可选，现场验证后再开）。

**不包含**：物理原点开关、驱动器原点回归模式（P08.88 目前=0）、急停/STO 安全回路。软件限位和软件回零不能替代硬件急停。

---

## 2. 现场硬件与驱动器实测状态

### 2.1 通信链路

| 项 | 值 |
|---|---|
| 驱动器 | 禾川 SV-X3E |
| 通信 | RS485 / Modbus RTU |
| 串口参数 | **9600、8 数据位、无校验、2 停止位**（P09.01=2、P09.02=0） |
| 站号 | **Z = 3**（X=1、Y=2 可能挂在同一条 485 总线上） |
| 脉冲当量 | **90 脉冲/mm**（P00.08=360 指令单位/转，丝杠导程 4 mm/转） |
| 方向 | 上升为正、下降为负 |
| 实测 COM 口 | COM14（USB-RS485，FTDI 0403:6001） |

### 2.2 关键寄存器地图

| 参数 | Modbus 地址 | 类型 | 用途 |
|---|---:|---|---|
| P00.08 | `0x0008` | U32×2 | 每转指令单位（实测 360） |
| P06.47 | `0x062F` | U16 | 绝对值系统设定：**个位 0=增量，1=绝对值**；十位 0=电池欠压只告警，1=欠压报故障停机；写 EEPROM 用 `0xE62F` |
| P06.48 | `0x0630` | U16 | 编码器电池低压阈值（0.1V/位，默认 30 = 3.0V） |
| P07.08 | `0x0708` | U16 | 功能选项 1：**第 4 个十六进制位（0xF000）**=软限位检测：0 不检测、1 上电即检测、2 回零完成后才检测；其余位可能承载其他功能，必须读-改-写 |
| P07.24 | `0x0718` | S32×2 | 正向软限位（绝对值坐标，默认 +2147483647） |
| P07.26 | `0x071A` | S32×2 | 负向软限位（默认 -2147483648） |
| P08.00 | `0x0800` | U16 | 多段位置执行方式（实测 3=通信切换运行） |
| P08.04 | `0x0804` | U16 | 位置指令类型：0=相对、1=绝对 |
| P08.06 | `0x0806` | S32×2 | 第 1 段相对位移量（低字在前） |
| P08.08 | `0x0808` | U16 | 第 1 段最大速度（rpm） |
| P08.09 | `0x0809` | U16 | 第 1 段加减速时间（ms，实测 100） |
| P09.06 | `0x0906` | U16 | 通信 DI 使能 2：BIT9=`0x0200` 对应 DI25（内部多段位置使能） |
| P09.09 | `0x0909` | U16 | 通信 DO 使能 1：BIT7=`0x0080` 对应 DO7/COIN |
| P09.11 | `0x090B` | U16 | 通信命令保持时间（s，实测 15） |
| P20.06 | `0x1406` | U16 | 系统初始化功能：0 无操作、**7=绝对值编码器复位**；停机生效 |
| P20.11 | `0x140B` | U16 | 通信选择多段指令序号（P08.00=3 时用） |
| `0x3608` | `0x3608` | 写 | 通信写 DI 状态 2：写 `0x0200` 触发 DI25，写 `0x0000` 释放；**只写不读**（03H 读会返回异常码 3） |
| `0x3688` | `0x3688` | 读 | 通信读 DO 状态 1：bit7=`0x0080` = COIN 到位（实测仅启用 DO7 时为 0x0080） |
| `0x3689` | `0x3689` | 读 | DO16~31 状态 |
| P21.07 | `0x1507` | S32×2 | **绝对位置计数器**（指令单位，低字在前，可负，32 位回绕） |
| P21.15 | `0x150F` | S32×2 | 指令脉冲计数（仅核对） |
| P21.17 | `0x1511` | S32×2 | 反馈脉冲计数（编码器最小分辨率，131072 计数/转） |
| P21.32 | `0x1520` | S32×2 | 绝对编码器圈数 |
| P21.34 | `0x1522` | S32×2 | 绝对编码器单圈位置（0~131071） |
| P21.41 | `0x1529` | U16 | 故障码：0=正常；12=Err.012 绝对值编码器圈数异常；18=Err.018 控制电欠压 |

**没有固定“停止”以外的回零物理流程**：停止 = `0x3608 = 0`（释放 DI25），不是安全急停。

### 2.3 绝对值编码器前提（踩过的坑，必读）

电机铭牌：`SV-X2MH040A-B2LA`，400 W，编码器代号 A = **17 bit 绝对值**，带 24 V 抱闸。

X3E 手册原文：编码器反馈为“**1 转绝对式 17 bit（追加电池后，用作多圈绝对式编码器的功能）**”；外部电源 BAT：DC 2.4~5.5 V，典型 3.6 V，消耗电流 Typ 10 µA。编码器线插头有 BAT+/GND 针脚。

**故障现象（改造前）**：

- `P06.47=0`（增量系统）、`P07.11=0`、`P07.19=0`
- 驱动器重新上电后 `P21.07` 从 2700 变成 **0**；`P21.32` 圈数 12→0；`P21.34` 单圈值 61786→61431（单圈绝对量还在）
- 结论：按增量系统运行，上电位置清零；并且需要接编码器电池才能保持多圈。

**现场处理过程（2026-12-19 实测通过）**：

1. 编码器线已接电池：Delta 绝对值编码器电池盒（标签 `ASD-MOBTO100`，对应常见 ASD-MDBT0100 系列，ER14505 3.6 V 一次性锂亚电池），实测电压 3.6 V。
2. 备份原参数：`P06.47=0`、`P06.48=30`、`P07.11=0`、`P07.19=0`、`P20.06=0`。
3. 写 `P06.47 = 1`（绝对值系统，写 EEPROM 地址 `0xE62F`）。读回 `P06.47=1`，断电重启后仍为 1。
4. 第一次上电报 `P21.41=12`（Err.012：绝对值编码器圈数异常，手册明确是“P06.47 设为绝对值系统后未做初始化”）。
5. **故障状态下**写 `P20.06 = 7` 成功（0x06/0x10 均可）；`P20.06` 读回变 0（动作参数自动清）。
   - 注意：在正常无故障、伺服使能状态写 `P20.06=7` 或 `P20.01=1` 会返回 Modbus 异常码 3；此时把它当作不需要/条件未满足，按手册用面板做“系统初始化”，或等出现 Err.012 后再写。不要反复重试。
6. 再次断电重启：`P21.41=0`，`P21.07=168`。
7. 第三次断电重启：`P21.07=168` 保持。
8. 多圈验证：上移 `+900` 脉冲（10 mm，约 2.5 圈）后 `P21.07=-2531`、`P21.32=-8`、`P21.34=126901`；断电重启后 `P21.07=-2531`、`P21.32=-8`、`P21.41=0` 全部保持。**绝对多圈断电保持成功。**

**回滚**：把 `P06.47` 写回 0（0x062F 或 EEPROM 0xE62F）并重启；必要时面板做系统初始化。

**给上位机的强制安全保护**：连接 Z 后读 `P06.47`（0x062F）；个位=0（增量系统）时**跳过自动回零和驱动器软限位下发**，并弹窗提示“驱动器为增量系统（P06.47=0），P21.07 断电会清零，已跳过自动回零”。否则断电后 `P21.07` 归零会与保存零位产生巨大错误差值，自动回零可能撞机。

---

## 3. 行为规则

### 3.1 位置与限位换算

- 零位 `home_abs_pos`：保存的是 `P21.07` 原始值（指令单位/脉冲）。
- `mm = (abs_pos - home_abs_pos) / pulses_per_mm`，`pulses_per_mm = 90.0`。
- 限位以 mm 相对零位保存：`min_mm`（下限，通常负）、`max_mm`（上限，通常正）。
- 校验：有限数字、`min_mm < max_mm`、`min_mm <= 0 <= max_mm`（零位必须在限位内）。
- 脉冲边界保守取整：
  ```
  lo = ceil(min_mm * pulses_per_mm)
  hi = floor(max_mm * pulses_per_mm)
  ```
- 例子：`[-50, 100] mm` → `(-4500, 9000)` 脉冲。

### 3.2 上位机软限位拦截规则（`check_displacement`）

```text
if not limits_enabled: 允许（不读 P21.07）
if home_abs_pos is None: 拒绝，提示先设零位
rel_now = wrap_delta(home_abs_pos, current_abs)
rel_tgt = rel_now + displacement
if lo <= rel_tgt <= hi: 允许（边界包含）
elif rel_now < lo and displacement > 0 and rel_tgt <= hi: 允许（从下限外朝内）
elif rel_now > hi and displacement < 0 and rel_tgt >= lo: 允许（从上限外朝内）
else: 拒绝，提示“Z轴软限位：目标 X mm 超出允许范围 [min, max] mm（当前 Y mm）”
```

其他要求：

- **读不到 `P21.07` → 拒绝运动（fail-closed）**，错误信息带读取失败原因。
- 32 位回绕：`wrap_delta(before, after)` = 有符号差值（范围外的 ±2³¹ 修正）。
- 限位关闭（默认）时**不读串口、不改变任何现有行为**。
- 拦截必须发生在写 `P08.06` 之前；被拒后不能触发 DI25。

### 3.3 设零位 / 清除零位

- “当前位置设为零位”：读当前 `P21.07`（必须在禾川 Z 已连接时），写入 `config` 的 `motion.z_axis.home_abs_pos` 并 `save()`；成功后 `_current_z_pos = 0`，刷新标签。
- 若已开启驱动器软限位，设零位后应立即用新零位重新换算并下发。
- “清除零位”：确认后写 `home_abs_pos = null` 并保存；已连接且之前启用驱动器软限位时下发“关闭驱动器软限位”（恢复默认 + 清 nibble）。

### 3.4 一键回零

- 读 `P21.07` → `disp = wrap_delta(current_abs, home_abs_pos)`（目标 - 当前）。
- `abs(disp) <= 3` 脉冲：视为已在零位（`HOME_TOLERANCE_PULSES = 3`）。
- 否则走现有的相对定位：`write_speed` → `write_displacement(disp)` → 触发 DI25 → 轮询 COIN → 释放 DI25；超时 `max(60, |disp|/ppm*15/rpm*1.5+5)`。
- 速度：自动回零用配置 `home_speed_rpm`；手动“回零位”沿用界面“上升/下降速度”输入框（也可以统一成 home_speed_rpm，按你们产品交互决定）。
- 成功后回读 `P21.07` 更新显示，`_current_z_pos = 0`。
- 原“电机复位”按钮可以复用：当 `brand==hanchuan && home_abs_pos != null` 时文案改为“回零位”走上述逻辑；否则保留旧的软件记账复位（兼容新力川/步进/未设零位）。

### 3.5 连接后自动回零（安全顺序）

连接禾川 Z 串口成功后在**后台线程**依次执行（伪代码）：

```text
release_trigger(3)                        # 0x3608 = 0，先释放 DI25
read P06.47 (0x062F)                      # 判断是否绝对值系统
incremental = (P06.47 & 0x000F) == 0
apply_drive_soft_limit_state(...)         # 若 incremental → 强制不写驱动器限位
                                          # 否则按 settings.drive_soft_limit 开/关
pos, err = read_abs_position(3)           # P21.07
if home_abs_pos is None: 只刷新，不动
rel = wrap_delta(home_abs_pos, pos)
if not auto_home_on_connect: 不动
elif incremental: 跳过 + 告警
elif not limits_enabled: 不动（无用户限位不自动运动）
elif rel 不在 [lo, hi]: 不动 + 弹窗“当前 Z 位置 X mm 超出软限位，未自动回零，请人工确认”
elif |rel| <= 3: 已在零位
else:
    disp = -rel
    move_motor_and_wait(slave_id=3, displacement=disp,
                        speed_rpm=home_speed_rpm, timeout=...)
```

要点：

- 自动回零必须用 **QThread / 后台线程**，不能阻塞 UI；完成后通过信号回主线程更新 UI、弹窗、写日志。
- 这个后台线程应占用现有 Z 运动互斥（如 `_z_move_worker`），让手动移动/测量/断开/品牌切换等 busy 检查能自动挡住并发。
- `P09.11=15 s`（本机实测）：200 rpm 约 13.33 mm/s，15 s 能覆盖约 200 mm；低速/超长距离回零可能中途失去 DI25，需要在轮询中周期重写 `0x3608=0x0200` 或提高回零速度。
- 目前没有“驱动器掉电自动重连检测”：如果上位机一直开着且串口没关，驱动器断电再上电后不会自动触发；需要用户重新连接串口或重启上位机。如产品需要完全自动，可以加串口失联检测/定时重连，再调同一套连接同步流程。

### 3.6 驱动器软限位（可选第二层）

- 开启条件：`limits_enabled=True` 且 `home_abs_pos != None` 且 `drive_soft_limit=True` 且非增量系统。
- 绝对方坐标：`pos_abs = home_abs_pos + hi`，`neg_abs = home_abs_pos + lo`，必须落在 S32 范围。
- 写入顺序：
  1. 读 `P07.08`（失败则**不写任何寄存器**，返回失败）；
  2. 写 `P07.24 = pos_abs`（0x10 写 2 个寄存器，低字在前）；
  3. 写 `P07.26 = neg_abs`；
  4. `new_0708 = (cur_0708 & 0x0FFF) | 0x1000`，不同才写；
  5. 读回 `P07.24/P07.26/P07.08` 逐项比对，不一致返回失败；
  6. 记录 `P07.08` 原值/新值日志。
- 关闭时：先读 `P07.24/P07.26`；若已是默认（+2147483647 / -2147483648）且 `P07.08 & 0xF000 == 0` 则零写入；否则写回默认并 `new_0708 = cur_0708 & 0x0FFF`。
- 只写 RAM（每次连接重下发），不写 EEPROM；驱动器断电重启后恢复默认。
- 原值（本机）：`P07.08=0x0000`、`P07.24=+2147483647`、`P07.26=-2147483648`。
- 风险：参数写错可能阻挡正常运动；所以默认关闭、现场小行程（如 ±2 mm）验证后再开。不要用 0 表示“关闭”，0 是普通坐标值。

---

## 4. 参考架构与可复用实现

参考代码在 `E:\Desktop\上位机\QTapp_revision\QTapp_revision`（**正本**；`E:\Desktop\MCU_revision1\HOST\QTapp_revision\...` 是副本，不要改）。

### 4.1 分层

```
core/z_axis_limits.py          纯逻辑（无 Qt）：配置清洗、限位判定、guard、P07 读写
        │ 挂到 hanchuan_motor.z_axis_guard
        ▼
core/motor_controller.py         write_displacement(slave_id, displacement)
        │  唯一必经的写位移入口 → 自动覆盖所有 Z 运动入口
        ▼
ui/main_window.py                零位/限位 UI + QThread worker + 连接/关闭/品牌切换流程
core/imaging_pipeline.py         测量流程完成时刷新标签
ui/xyz_accuracy_page.py          连接成功回调通知主窗口走连接同步
config/config_manager.py         默认配置 motion.z_axis
config/config.json               实际配置（打包会覆盖时需要同步）
```

### 4.2 `core/z_axis_limits.py` API 清单（可直接照抄/import）

```python
DEFAULT_PULSES_PER_MM = 90.0
HOME_TOLERANCE_PULSES = 3
REG_SOFT_LIMIT_ENABLE = 0x0708
SOFT_LIMIT_NIBBLE_MASK = 0xF000
SOFT_LIMIT_NIBBLE_ON = 0x1000
REG_POS_SOFT_LIMIT = 0x0718
REG_NEG_SOFT_LIMIT = 0x071A

@dataclass(frozen=True)
class ZAxisSettings:
    home_abs_pos: Optional[int] = None
    pulses_per_mm: float = 90.0
    home_speed_rpm: int = 200
    auto_home_on_connect: bool = True
    limits_enabled: bool = False
    min_mm: float = -50.0
    max_mm: float = 100.0
    drive_soft_limit: bool = False

load_z_axis_settings(config) -> ZAxisSettings   # 读 motion.z_axis.* 并清洗非法值
validate_limits(min_mm, max_mm) -> (bool, str)  # 有限、min<max、min<=0<=max
limits_pulses(settings) -> (lo, hi)             # ceil/floor 保守取整
wrap_delta(before, after) -> int                # 32 位回绕有符号差
home_displacement(current_abs, home_abs) -> int # = wrap_delta(current, home)
check_displacement(current_abs, displacement, settings) -> (bool, str)
class ZAxisGuard:  # __call__(displacement) -> (ok, err)
    def __init__(self, reader, settings_provider, active=None)
drive_limit_abs_values(home_abs, settings) -> ((pos_abs, neg_abs), msg)
apply_drive_soft_limit_state(controller, slave_id, settings, want_enabled) -> (bool, str)
```

### 4.3 `MotorController.write_displacement` 拦截钩子（关键两行）

```python
def write_displacement(self, slave_id: int, displacement: int) -> tuple[bool, str]:
    guard = self.z_axis_guard
    if guard is not None and int(slave_id) == 3:
        ok, err = guard(int(displacement))
        if not ok:
            return False, err
    ...
```

初始化时只给禾川控制器挂：

```python
self.hanchuan_motor.z_axis_guard = ZAxisGuard(
    reader=lambda: self.hanchuan_motor.read_abs_position(3),
    settings_provider=lambda: load_z_axis_settings(self.config),
    active=lambda: self.motor_controller.brand == BRAND_HANCHUAN,
)
```

### 4.4 配置结构（`motion.z_axis`）

```json
{
  "home_abs_pos": null,
  "pulses_per_mm": 90.0,
  "home_speed_rpm": 200,
  "auto_home_on_connect": true,
  "limits": {
    "enabled": false,
    "min_mm": -50.0,
    "max_mm": 100.0,
    "drive_soft_limit": false
  }
}
```

- 旧配置缺该键时依靠配置管理器深度合并自动补默认；**默认必须 limits.enabled=false、drive_soft_limit=false、home_abs_pos=null**。
- 每次改 JSON 前先 `set` 再 `save()`；打包版若会覆盖 `config.json`，记得在新包的默认配置里也同步这些键。
- 老现场如果已有 `home_abs_pos` 但驱动器还是增量系统（P06.47=0），连接时会被增量保护拦截。

### 4.5 UI 控件（可照搬布局思路）

在机器控制页动态注入 `groupBoxZHome("Z轴零位与软限位")`：

- `btnSetZHome` “当前位置设为零位” → 读 P21.07 并保存
- `btnClearZHome` “清除零位”
- `lblZHomeStatus`：`零位 P21.07=xxxx | 当前 +0.00 mm`
- `chkZLimitEnable` “启用软限位”
- `chkZDriveSoftLimit` “驱动器软限位 (P07.24/26)”
- `spinZLimitMin` / `spinZLimitMax` 下限/上限(mm)
- `chkZAutoHome` “连接后自动回零”
- `spinZHomeSpeed` 回零速度 rpm
- `btnApplyZLimits` “保存并下发”

刷新点（缺一个就会出现“数值不变”的假象）：设零/回零/清零/保存限位/连接成功/断开/品牌切换/**手动升降完成 `_on_z_move_done`**/**测量完成 `_on_measure_done`**/**精度测试 Z 记账 `_on_xyz_axis_moved`**。

### 4.6 参考实现的 worker 与处理函数（`ui/main_window.py`）

| 类/函数 | 作用 |
|---|---|
| `_ZSetHomeWorker` | 后台读 P21.07 给“设为零位” |
| `_ZHomeMoveWorker` | 读 P21.07 → 算位移 → `move_motor_and_wait` |
| `_ZDriveLimitWorker` | 后台调用 `apply_drive_soft_limit_state` |
| `_ZConnectSyncWorker` | 连接后：释放 DI25 → 读 P06.47 → 驱动器限位 → 读 P21.07 → 自动回零判定 |
| `_setup_z_home_controls` / `_refresh_z_home_ui` | UI 注入与刷新 |
| `on_set_z_home` / `on_clear_z_home` / `on_apply_z_limits` | 按钮槽 |
| `_start_z_home_move` / `_on_z_home_done` | 手动回零位 |
| `_start_z_connect_sync` / `_on_z_connect_sync_done` | 连接同步（主窗口连接 + 精度页连接回调都会调） |
| `on_motor_reset` | 禾川已设零位时改走 `_start_z_home_move("回零位")`，否则保持旧逻辑 |
| `closeEvent` | 关闭时若禾川已设零位：读 P21.07 算 `home - current` 回零；否则保持旧的 `-self._current_z_pos` |

所有新 worker 都赋给 `self._z_move_worker`，自动继承既有的 `isRunning()` 忙检查、`_xyz_motion_busy()`、`_wait_motion_workers()`、`move_motor_and_wait` 内部 `_motion_lock`。如果你们现有上位机已有运动互斥/worker 结构，按同样思路挂进去即可。

---

## 5. 移植到你们代码的步骤（给 AI/开发者的执行顺序）

### Step 0：硬件预检（不做这一步后面全白干）

1. 连接 Z 驱动器（站号 3，9600-8-N-2），读 P06.47、P21.07、P21.32、P21.34、P21.41。
2. 确认编码器电池已接（3.6 V，≥3.0 V），确保 `P06.47` 个位 = 1；如原为 0：
   - 备份原值 → 写 `P06.47=1` 到 EEPROM（`0xE62F`）→ 断电重启；
   - 若报 Err.012（P21.41=12），写 `P20.06=7`（若通信被拒，用面板“系统初始化”），再断电重启，确认 P21.41=0；
   - 记录 P21.07 → 断电 ≥1 分钟 → 上电再读，必须一致；再移动 >1 圈后重复一次，确认 P21.32 圈数也保持。
3. 确认运动流程可用：写 P08.08 速度 → 写 P08.06 相对位移（S32 低字在前）→ 写 0x3608=0x0200 → 轮询 0x3688 bit7 → 写 0x3608=0。注意 P08.00=3 时手册要求 P20.11 选段（精度测试工具每步写 P20.11=1；现场本机 P20.11=0 时运动也能执行，遇到不动作先查 P08.00/P20.11 与 P09.11）。

### Step 1：实现纯逻辑模块（建议新建 `z_axis_limits.py`）

按 §4.2 实现 `ZAxisSettings`、`load_z_axis_settings`、`validate_limits`、`limits_pulses`、`wrap_delta`、`check_displacement`、`ZAxisGuard`、`apply_drive_soft_limit_state`。全部纯 Python，无 UI 依赖，先用假 Modbus 控制器单测覆盖（见 §6）。

### Step 2：加配置

在配置默认值新增 `motion.z_axis`（§4.4），同步改仓库的 config.json；注意保存和打包覆盖问题。

### Step 3：在底层写位移入口加 guard

找到现有禾川 Z 轴最终写 `P08.06` 的函数（本项目是 `MotorController.write_displacement`），在真正写寄存器之前调用 guard（仅 `slave_id==3` 且当前品牌为禾川）。确认所有 Z 运动入口都经过这里：
- 手动上/下/复位
- 自动测量下降/上升
- 关闭程序自动复位
- XYZ 精度测试（直接调 `write_displacement` 的路径）
- 回零位
- 新力川/步进 Z 品牌分支不经过禾川控制器，不受影响；X/Y slave 1/2 不触发 guard。

### Step 4：UI 与按钮

做“当前位置设为零位”“清除零位”“启用软限位/下限/上限/保存并下发/连接后自动回零/回零速度”，并把原“电机复位”按钮在禾川已设零位时切换为“回零位”。所有 Modbus 读写放 QThread worker，不要卡 UI。

### Step 5：连接同步 worker

按 §3.5 伪代码实现：释放 DI25 → 读 P06.47 → 驱动器软限位（若开且非增量）→ 读 P21.07 → 条件判断后自动回零。绑定到**所有**能有 Z 串口连接成功的路径（主窗口连接按钮、精度测试页连接按钮等）。设零/保存限位后如果已连接要立即重新计算并下发驱动器限位。

### Step 6：关闭/刷新

- 关闭程序时：若禾川 + 已设零位，读 P21.07 算 `home - current` 回零（否则保留旧的软件记账复位）。
- 在手动移动/测量/精度测试完成后刷新“当前 mm”标签。

---

## 6. 测试与验收

### 6.1 单元测试（参考 `tests/unit/test_z_axis_limits.py`，27 个用例）

- 配置默认值/非法值清洗/旧 JSON 自动合并
- `validate_limits`、`limits_pulses` 取整、`wrap_delta` 回绕
- `check_displacement`：禁用放行、未设零位拒绝、边界含等号、超限拒绝、限位外只许向内、跨边界拒绝、错误信息含 mm
- `ZAxisGuard`：禁用/非激活不读串口；读失败 fail-closed
- `apply_drive_soft_limit_state`：32 位低字在前、P07.08 nibble 读改写保留其它位、读 P07.08 失败零写入、读回不一致报错、关闭时恢复默认/已默认零写入
- `MotorController`：guard 仅拦 slave 3，被拒时不写 0x0806/不触发 0x3608；slave 1/2 不受影响
- 配置持久化：`home_abs_pos` 保存/重载

运行（本项目）：`python -m pytest tests/unit -q --ignore=tests/unit/test_env_check.py` → 217 passed。

### 6.2 现场验收（本机实测通过）

1. 设零位 → 状态行 `零位 P21.07=xxxx | 当前 +0.00 mm`；重启程序仍在。
2. 手动下降 2~5 mm → “当前”变成负值；点“回零位” → 回到 `+0.00 mm`。
3. 小范围限位测试（如 `-2 ~ +2 mm`）：下降 1 mm 正常；再下降 2 mm 弹窗 `Z轴软限位：目标 -3.00 mm 超出允许范围 [-2, 2] mm`，电机不动；上升回位正常。
4. 自动测量下降距离越过下限 → 拒绝并停止采集，探针按既有逻辑停止。
5. 关闭程序 / 精度测试 Z 步进超限同样被拦。
6. 断电重连自动回零：零位已设 + 启用软限位 + 连接后自动回零 + 当前位置在限位内 → 驱动器断电 5~10 秒上电 → 重新连接串口 → 后台自动回到零位，无需再点“回零位”。
7. 绝对值保持：记录 P21.07 → 断电重启 → P21.07 不变（本机验证：-2531/-8 圈跨断电保持）。
8. 驱动器软限位（如启用）：确认 P07.08 高 nibble=1 且其它位未变、P07.24/P07.26 正确、读回一致；用 ±2 mm 小范围直接触发越限命令验证第二层能挡住；之后关闭可恢复默认。

### 6.3 现场已知参数快照（2026-12-19）

- P00.08=360（90 脉冲/mm），P08.00=3，P08.01=1，P08.02=3，P08.04=0，P08.09=100 ms，P04.47=100
- P09.06=0x0200（DI25），P09.09=0x0080（COIN），P09.11=15 s，P09.05=0，P09.10=0
- P20.11=0（P08.00=3 时实际运动可执行；如遇不动作检查此项）
- P06.47=1（EEPROM），P06.48=30，P20.06=7 已执行
- P07.08=0x0000，P07.24=+2147483647，P07.26=-2147483648（驱动器软限位未启用）
- P04.01=1（物理 DI1 = S-ON）
- `0x3608` 只写不读（03H 读异常码 3）；`0x3688` 实测 0x0080

---

## 7. 常见坑 / FAQ

| 现象 | 原因/处理 |
|---|---|
| 断电重启 `P21.07` 变 0 / `P21.32` 变 0 | P06.47=0 增量系统，或电池没接/没电。见 §2.3 |
| 改 P06.47=1 后上电报 `Err.012`（P21.41=12） | 未做绝对值初始化：写 P20.06=7（被拒就用面板），再断电上电 |
| 写 P20.06=7 返回异常码 3 | 正常/使能状态不允许写停机生效动作参数；等故障 Err.012 出现后再写或用面板；不要反复写 |
| 自动回零把轴往错误方向走 | 八成 P21.07 断电清零 + 限位范围恰好包含错误坐标。务必做 P06.47 检查 + 限位内判定；增量系统跳过 |
| 设置/移动后“当前 xx mm”不刷新 | 忘了在移动/测量/精度回调里调用刷新函数 |
| 手动下降被拒、但实际未到限位 | 检查零位是否设置、限位 mm 是否填对、是否用了旧配置（打包覆盖）；查看 `P21.07-read` |
| 回零时低速/长距离中途停止 | `P09.11` 通信命令保持时间到期，DI25 失效；提高回零速度或在轮询中周期重写 `0x3608=0x0200` |
| 示教零位后重启失效 | 配置没保存（`set` 后没 `save`），或打包 exe 后改的是错误目录的 config.json |
| 调完 P07.08 后其他功能异常 | P07.08 是高/低多个十六进制位复用，必须读-改-写（`(cur & 0x0FFF) | 0x1000`），不要整字覆盖 |
| 多个程序同时打开 COM 口 | 同一 COM 只能一个进程占用；上位机和调试脚本不要并发连接 |
| 误以为 P21.00 状态字位 | 手册未给出位定义，不要猜；用 P21.41 故障码 + 0x3688 COIN 判断 |

---

## 8. 参考资料

- `X3E系列伺服驱动用户手册V5.2 20211101(1)(1).pdf`（本仓库根目录；文本 `_x3e_text.txt`）
  - 10.1 通信读写参数规则 / 10.2 03H/06H/10H / 10.3 通信控制 DI / 10.4 通信读取 DO
  - P06.47/P06.48 绝对值系统/电池阈值、P07.08/P07.24/P07.26 软限位、P07.19/P07.11 断电存储、P20.06 系统初始化、P21.32/P21.34/P21.07/P21.41 监控、9.1/9.2 报警表
- 项目文档：`伺服电机控制说明.md`、`禾川伺服电机控制指南.md`（上位机正本目录）
- 参考代码（上位机正本）：`core/z_axis_limits.py`、`core/motor_controller.py`、`ui/main_window.py`、`ui/xyz_accuracy_page.py`、`core/imaging_pipeline.py`、`config/config_manager.py`、`tests/unit/test_z_axis_limits.py`
