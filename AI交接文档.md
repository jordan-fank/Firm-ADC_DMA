# 圆壁测量仪 · 新对话入口

先读 [协作规则](AGENTS.md) 和 [开发进度](开发进度.md)。当前配套包和哈希只查 [版本记录](版本记录.md)，是否经过实机验收只查 [测试记录](测试记录.md)。

| 工作区 | 正本与入口 |
|---|---|
| 单片机、4G 服务端、联合记录 | `E:/Desktop/MCU_revision1` · [固件交接](交接文档.md) · [README](README.md) |
| Python / PyQt5 上位机 | `E:/Desktop/上位机/QTapp_revision/QTapp_revision` · [上位机交接](../上位机/QTapp_revision/QTapp_revision/交接文档.md) · [README](../上位机/QTapp_revision/QTapp_revision/README.md) |

编码器 B 相触发 ADC，USB 仅传 8 位样本，USART1 传控制、会话校验及遥测。每圈 4000 或 2000 点，点数与探针转速独立。保存原始 TXT 时保留同名 `.probe.json`。两端必须配套验收。

- 改采集或成像先看 [项目架构](项目架构.md) 和 [RX1 协议及验证](docs/reference/第一阶段采集校验与验证记录.md)。
- 排障与后续计划看 [问题清单](问题清单.md)。4G、运动、校准等专题从项目架构进入。
- 两个仓库均可能有未提交工作。核对现场版本、工作区和测试证据后再改。若跨仓链接失效，请按上表定位另一个工程，不能拿副本替代。

**新对话可直接粘贴**

> 继续圆壁测量仪项目。先读 E:/Desktop/MCU_revision1/AGENTS.md、AI交接文档.md 和开发进度.md，按任务核对两端源码与版本记录。先简述当前进度、未验证项和下一步，再处理我本次的要求。每次修改后更新相关文档并说明验证结果。
