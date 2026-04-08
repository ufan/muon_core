# MUON DAQ 形式化协议说明

源文档：`通信协议说明-251107-1539.docx`  
源文档文件名日期串：`251107`，对应 `2025-11-07`  
源文档修订日期：2025-11-07、2025-11-11

## 1. 范围

本文档将原始通信说明整理为适合实现、评审和联调使用的形式化协议描述。根事实来源为 Word 文档 `通信协议说明-251107-1539.docx`，其文件名中明确包含日期串 `251107`，即 `2025-11-07`。配套 ASN.1 定义文件见 [`schema/protocol.asn`](../schema/protocol.asn)。

协议分为两个方向：

- Host PC -> DCM：命令帧
- DCM -> Host PC：状态帧和采集数据帧

采集数据路径采用三级层次结构：

1. `USB Frame`
2. `ADM Frame`
3. `Chip Frame`

## 2. 系统工作流程

设备的预期工作流程如下：

1. 主机发送 `Check` 命令，探测在线的 ADM 前端板。
2. 主机发送各类配置命令。
3. 主机发送 `Start` 命令，启动采集。
4. 设备持续上传采集 `USB Frame` 数据包。
5. 主机发送 `Stop` 命令，结束采集并触发复位。

每发送一帧命令，下位机都应在 `0..2 s` 内返回一帧 4 字节的 `StatusFrame`。

若主机在 2 秒内未收到状态帧，则主机应：

1. 发送 `Stop`
2. 将设备视为进入复位/恢复流程
3. 重新开始配置

## 3. 通用约定

### 3.1 字节序

DCM 上传至主机的所有采集数据均采用大端序编码。

### 3.2 板卡选择

`ADM_Select` 是一个 8 bit 位图。

- bit7 对应第 8 块前端板
- bit0 对应第 1 块前端板
- 某一位为 `1` 表示该板被选中

### 3.3 操作类型保留区间

- `0x01` 到 `0x80`：前端相关操作
- `0x81` 到 `0xFD`：后端相关操作
- `0xFE` 和 `0xFF`：保留给前后端内部通信，PC 不得发送

### 3.4 主机命令帧长度限制

主机通过 USB 发送给 DCM 的命令帧长度不得取 512 的整数倍，尤其应避开 512 和 1024 字节，否则 USB 芯片给出的标志信号可能异常，导致 FPGA 无法正确读取芯片内缓存的数据。

## 4. Host 到 DCM 的命令帧

### 4.1 通用命令帧格式

所有命令帧均以相同的 4 字节头部开始：

| 字节索引 | 字段 | 长度 | 含义 |
| --- | --- | --- | --- |
| 0 | `frame_header` | 8 bit | 固定为 `0xFA` |
| 1 | `adm_select` | 8 bit | 板卡选择位图 |
| 2 | `op_type` | 8 bit | 操作码 |
| 3 | `op_value` | 8 bit | 操作参数 |

后续可选负载内容由 `op_type` 决定。

### 4.2 检查链路

- `op_type = 0x01`
- `adm_select = 0xFF`
- `op_value = 0x00`

用途：探测当前在线的 ADM 板卡集合。

### 4.3 配置 ADAS1128 寄存器

- `op_type = 0x02`：写入 `REG1`
- `op_type = 0x03`：写入 `REG0`
- 负载由重复的如下元组组成：
  - `chip_id`
  - `reg_value[23:16]`
  - `reg_value[15:8]`
  - `reg_value[7:0]`

源文档以 `0..5` 号芯片为例定义了寄存器项，实际条目数量可根据 ADM 上芯片数量进行裁剪或扩展。

复位行为：在复位或 `Stop` 后清零。

### 4.4 配置阈值数据

- `op_type = 0x04`
- `op_value = ram_id`
- 负载包含 128 个通道阈值项：
  - `channel_id`
  - `threshold[23:16]`
  - `threshold[15:8]`
  - `threshold[7:0]`

复位行为：在复位或 `Stop` 后保留，掉电后丢失。

### 4.5 配置阈值门限数

- `op_type = 0x05`
- `op_value = threshold_count`

复位行为：在复位或 `Stop` 后清零。

### 4.6 配置采集模式

- `op_type = 0x06`
- `op_value = 0x01`：宇宙线模式
- `op_value = 0x00`：基线模式

复位行为：在复位或 `Stop` 后清零。

### 4.7 开始或结束采集

- `op_type = 0x07`
- `op_value = 0x01`：开始采集
- `op_value = 0x00`：结束采集

`adm_select` 用于指定进入采集状态的前端板集合。

`Stop` 的行为定义如下：

- 前端进入全局复位状态
- 阈值 RAM 数据保留
- 其余前端配置被清除
- 后端仅复位与前端的通信模块，不复位与 PC 的通信模块

### 4.8 配置触发层数

- `op_type = 0x81`
- `adm_select = 0x00`
- `op_value = trigger_layer_count`

复位行为：在复位或 `Stop` 后保留，掉电后丢失。

## 5. DCM 到 Host 的状态帧

状态帧格式如下：

| 字节索引 | 字段 | 长度 | 含义 |
| --- | --- | --- | --- |
| 0 | `frame_header` | 8 bit | 固定为 `0xFA` |
| 1 | `return_op_type` | 8 bit | 返回的命令类型 |
| 2 | `value` | 8 bit | 状态值 |
| 3 | `frame_tail` | 8 bit | 固定为 `0xFE` |

### 5.1 状态值解释

- `return_op_type = 0x00`：设备端命令解码错误，主机应重发或进入恢复流程
- `return_op_type in {0x01..0x07}`：
  - `value` 为 ADM 应答位图
  - 某一位为 `1` 表示对应 ADM 板已正确接收该命令
- `return_op_type = 0x81`：
  - `value = 0x00` 表示后端命令执行失败
  - `value != 0x00` 表示后端命令执行成功

## 6. DCM 到 Host 的采集数据

## 6.1 USB Frame

每个上传数据包中恰好包含一个 `ADM Frame`。

| 双字索引 | 线缆值 | 含义 |
| --- | --- | --- |
| 1 | `ffab53xx` | USB 帧头，`xx = 0x0B` 表示普通触发模式，`0x0F` 表示基线模式 |
| 2 | `xxxxd4yy` | `xxxx = frame_index`，`yy = adm_index` |
| 3 | `yyyyyyyy` | `dcm_sync_id` |
| 4..N | `ADM Frame` | 恰好一个嵌入的 ADM 帧 |
| N+1 | `timestamp` | 设备时间戳，单位为 8 ns |
| N+2 | `ffcc0000` | 固定尾字 |
| N+3 | `crc` | CRC 校验字 |

规则如下：

- `frame_index` 从 0 开始连续递增
- `frame_index` 不连续表示丢包，属于严重硬件错误
- 同一事件的多个 ADM 数据会分别装入多个 USB 帧上传
- 这些 USB 帧不要求按 `adm_index` 顺序发送

## 6.2 ADM Frame

| 双字索引 | 线缆值 | 含义 |
| --- | --- | --- |
| 0 | `ac0fxxxx` | `xxxx = frame_length_words`，其中 `frame_length_words = byte_length / 4 + 5` |
| 1 | `trigger_id` | 事件标识 |
| 2 | `yyyyyyyy` | `adm_sync_id` |
| 3 | `byte_length` | 不包含 ADM 头和尾的字节数 |
| 4..M | chip frames | 芯片帧，按芯片编号顺序排列 |
| M+1 | `fffeaaaa` | 固定 ADM 帧尾 |

规则如下：

- `adm_index` 不在 ADM 帧体内，而由外层 USB 帧提供
- `adm_sync_id` 表示采样周期编号
- 在同一个逻辑事件内，具有相同 `trigger_id` 的各帧应携带相同的 `SYNC_ID`

## 6.3 Chip Frame

| 双字索引 | 线缆值 | 含义 |
| --- | --- | --- |
| 0 | `faxxyyee` | `xx = chip_id`，`yy = ram_id`，`ee = word_count` |
| 1 | `xxyyzzzz` | 温度记录，源文档固定 `yy = 0x0A`，`zzzz = TEMP` |
| 2..O+1 | `xxyyyyyy` | 击中通道记录，`xx = channel_id`，`yyyyyy = adc_data(24 bit)` |
| O+2 | `xxyyzzzz` | 尾部遥测项，`xx = 0x81`，`yy = status_register`，`zzzz = voltage_test` |
| O+3 | `xxyyyyyy` | `xx = 0x82`，`yyyyyy = config_register_0` |
| O+4 | `xxyyyyyy` | `xx = 0x83`，`yyyyyy = config_register_1` |

规则如下：

- 一个 Chip Frame 包含单颗芯片的全部过阈通道数据
- 未击中的通道会被压缩掉，不上传
- 即使某颗芯片没有过阈通道，也应上传空 Chip Frame，以保持三级 Frame 结构稳定
- `ram_id` 用于保证同一事件内各层数据窗口对齐

## 7. 事件聚合模型

在主机侧进行事件构建时：

- 严格事件键为 `trigger_id`
- `sync_id`、`frame_index`、`device_timestamp` 属于辅助元数据
- 一个事件最多可汇聚 8 个 ADM 载荷
- `sync_id` 应做一致性检查，但不作为主聚合键

建议的事件字段定义见 ASN.1 中的 `Event` 类型。

## 8. 复位与持久化语义

| 项目 | Stop/复位后 | 掉电后 |
| --- | --- | --- |
| ADAS1128 寄存器配置 | 清除 | 清除 |
| 阈值数据 RAM | 保留 | 丢失 |
| 阈值门限数 | 清除 | 清除 |
| 采集模式 | 清除 | 清除 |
| 触发层数 | 保留 | 丢失 |

## 9. 一致性要求

若某实现满足以下条件，则可认为符合本形式化协议描述：

1. 按照本文定义生成和解析精确的帧哨兵值及打包字布局
2. 每条命令都必须以收到合法 `StatusFrame` 为确认依据
3. 严格执行 `0..2 s` 状态超时规则
4. 采集数据按 `trigger_id` 进行事件聚合
5. 将 `frame_index` 不连续视为故障
