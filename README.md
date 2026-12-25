# Mousedeliver

**基于 STM32F407VE 的单芯片全速 USB HID 透明桥**

把一只真实的 USB 鼠标或 USB 接收器接到本板的下游 USB 口，电脑从上游 USB 口看到的仍然是这台设备：设备描述符、配置树、字符串和 HID Report 描述符都由固件从下游设备动态采集并原样返回。鼠标移动、按键、滚轮，以及键盘、媒体键和厂商自定义 HID 接口的报告，按接口映射后以原始字节转发。

电脑无需安装专用驱动，固件也不维护目标设备的 VID/PID 白名单。当前版本是已经过实物板测的原型固件，**不是通用 USB 透明代理**，适用范围见[支持范围与已知限制](#支持范围与已知限制)。

## 主要特性

- **单 MCU、双 USB 口**：下游使用 `OTG_FS` Host，上游使用 `OTG_HS` Device，两路都走内置全速 PHY，链路速率为 12 Mbit/s。
- **运行时描述符镜像**：读取下游 Device、各配置的完整描述符树、各语言字符串和每个 HID 接口的 Report 描述符；上游按原始字节应答，不硬编码目标设备描述符。
- **多接口 HID 复合设备**：按原始接口号、端点地址、备用设置和配置值建立路由，保留 Report ID 和报文边界。
- **双向报告**：下游 Interrupt IN 转发至上游；支持上游 Interrupt OUT 及 HID 类控制请求转发至下游。
- **异步控制传输**：`SET_CONFIGURATION`、`SET_INTERFACE` 以及 HID 类 `GET_REPORT`、`SET_REPORT`、`GET_IDLE`、`SET_IDLE`、`GET_PROTOCOL`、`SET_PROTOCOL` 等请求由下游真实应答，再把长度和状态返回给电脑。
- **拔插与重枚举**：下游未就绪时不向电脑上线；下游拔出、换设备或接口布局切换后，会撤销旧路由并让电脑重新枚举。
- **板内诊断**：串口输出报告计数、错误、队列峰值、控制请求结果，以及基于 DWT 周期计数器的转发延迟统计。

## 系统结构

```mermaid
flowchart LR
    PC["上游：电脑"] <-->|"OTG_HS Device · 全速<br/>PB14 / PB15"| MCU["STM32F407VET6<br/>Mousedeliver"]
    MCU <-->|"OTG_FS Host · 全速<br/>PA11 / PA12"| DEV["下游：鼠标 / USB 接收器"]
```

固件基于 [TinyUSB](https://github.com/hathach/tinyusb) 0.21.0，由其 DWC2 驱动同时接管两个 USB 控制器。业务层分为三部分：

| 模块 | 源文件 | 职责 |
| --- | --- | --- |
| 双口控制与日志 | [usb_tinyusb.c](Core/Src/usb_tinyusb.c) | 初始化两路 USB、依据 VBUS 上线或断开上游、调度任务、处理 USB 中断、输出串口日志、记录时间戳 |
| 描述符采集与缓存 | [usb_descriptor_cache.c](Core/Src/usb_descriptor_cache.c) | 从下游采集原始描述符，解析 HID 接口布局，为上游 Device 栈提供 Device、Configuration、String 和 HID Report 描述符 |
| HID 桥接状态机 | [usb_hid_bridge.c](Core/Src/usb_hid_bridge.c) | 接口路由、输入/输出报告队列、HID 类控制请求异步转发、配置与备用设置切换、速率和延迟统计 |

### 一次连接的工作流程

1. 下游设备以全速接入后，Host 完成枚举并触发挂载回调；此时上游 Device **尚未连接**。
2. 描述符缓存状态机读取 Device 描述符、每个配置索引对应的完整配置树，以及描述符引用的字符串（按 LANGID 分别读取原始 UTF-16LE 字节）。必要时临时选择配置或备用设置，读取其 HID Report 描述符，采集结束后恢复配置。
3. 采集完成且 `PB12 / Vbus_sense` 为高后，固件才初始化并连接上游 Device，由缓存直接应答电脑的描述符请求。
4. 电脑下发 `SET_CONFIGURATION` 或 `SET_INTERFACE` 时，固件同步切换下游布局并按新布局重建路由；随后按接口独立收发报告。
5. 下游拔出时卸载 Host、清空缓存和路由，并断开上游。重新接入后重复上述过程；断开到再次上线之间保留 200 ms 间隔，让电脑能观察到设备的移除和重新枚举。

### 报告路径

- 下游每个 HID 接口的 Interrupt IN 报告进入独立的输入队列；上游 Device 就绪后按原长度、原字节发送。队列深度为 8，单份报告最多 64 字节。
- 上游 Interrupt OUT 收到的报告进入同一接口的输出队列，再通过下游的 Interrupt OUT 端点发出。队列同样是 8 深、单份最多 64 字节。
- 报告原样保留 Report ID；固件不解释鼠标按键、DPI 或键盘 LED 的含义。HID 的 `SET_REPORT` 控制请求单独沿控制通道转发，不经过报告数据队列。
- 报告缓存满、长度超过上限或端点传输失败时会计入该方向的 `err`，并表现为丢报或重试；固件不提供端到端重传。

### HID 控制与描述符应答

- `GET_DESCRIPTOR` 使用采集到的原始缓存应答，覆盖 Device、Configuration、String 和 HID Report。上游 EP0 最大包长取自下游 Device 描述符的 `bMaxPacketSize0`。
- HID 类控制请求先校验方向、请求类型、`wValue`、`wIndex` 和 `wLength`，再异步发送到下游；下游返回的应答长度与状态决定上游是正常返回还是 STALL。超时时间为 400 ms。
- 固件不解释 Report 描述符或报告内容的含义。只要使用标准 HID 报告和上述 HID 类请求，厂商自定义的 Usage Page、Report ID、Feature Report 也会原样转发。
- `SET_REPORT` 的 OUT 数据阶段先完整接收，其状态阶段等待下游完成后再应答。
- 每次控制传输带独立令牌；被新 SETUP 取代或已过期的下游完成事件不会回复到新的控制请求。引起布局变化的请求如果失败，会让上游断开后重新枚举，避免继续使用旧映射。

## 硬件连接

目标 MCU 为 **STM32F407VET6（LQFP100）**。系统时钟 168 MHz，外部 HSE 8 MHz，USB 时钟 48 MHz。引脚和时钟以 [Mousedeliver.ioc](Mousedeliver.ioc) 与 [usb_tinyusb.c](Core/Src/usb_tinyusb.c) 为准。

| 用途 | STM32 资源 | 连接与说明 |
| --- | --- | --- |
| 下游 USB Host | `OTG_FS`：PA11 = D−，PA12 = D+ | 接鼠标或 USB 接收器；内置全速 PHY，直连下游设备，不经 Hub |
| 上游 USB Device | `OTG_HS`：PB14 = D−，PB15 = D+ | 接电脑；使用 HS 控制器的内置全速 PHY（AF12），**不是** 480 Mbit/s 高速模式 |
| 上游 VBUS 检测 | PB12 / `Vbus_sense`，GPIO 输入，高有效 | 高电平且描述符缓存就绪时才允许上线；无内部上下拉 |
| 日志串口 | `USART1`：PA9 = TX，PA10 = RX | 115200、8 数据位、无校验、1 停止位；3.3 V TTL 电平，日志从 TX 通过 DMA 输出 |
| 指示与按键 | PA6 / `LED2`；PA7 / `LED3`；PE3、PE4、PA0 / 按键 | `LED2` 跟随 PB12 的采样电平；其余 LED 和按键未参与桥接逻辑 |

硬件集成时需要注意：

- 两路 USB 都使用内置全速 PHY，不需要 ULPI；下游接高速设备时只会出现全速设备或不支持的结果。
- 下游 USB 口的 5 V 供电由板级硬件提供，当前固件不控制下游 VBUS 开关。接入鼠标或接收器时应能带载，并共地。
- PB12 是 3.3 V GPIO 输入，PC 侧 VBUS 必须经板级电路转换为符合 GPIO 电平要求的信号，且有效时为高。板子保持供电而电脑 USB 拔出时，上游接口不得向电脑反灌 5 V。
- **PA12 上拉注意**：部分 STM32F407VE 最小系统板在 PA12 上焊有 1.5 kΩ 上拉电阻。作 OTG_FS Host 时应拆除，否则下游空载时 D+ 仍为高电平，Host 无法识别拔出。开发过程中确认过该现象，拆除后拔出和重插检测正常。

## 支持范围与已知限制

| 项目 | 当前实现范围 |
| --- | --- |
| 下游速度 | 仅支持全速 12 Mbit/s；低速设备会在描述符采集前被拒绝，高速设备不在内置全速 PHY 的能力范围内 |
| 下游拓扑 | 单设备直连。`CFG_TUH_DEVICE_MAX = 1`、`CFG_TUH_HUB = 0`，不支持经 Hub 连接 |
| 设备类别 | 每个配置中的非 IAD 接口都必须是 HID 类；每个 HID 接口至少有一个 Interrupt IN，最多一对 IN/OUT，端点类型必须为 Interrupt，`wMaxPacketSize` 不超过 64 字节，`bInterval` 非零。只支持 HID 复合设备，不支持 HID 与音频、存储、视频等混合的配置 |
| 配置与接口数量 | 最多 4 个配置；每个配置最多 4 个 HID 接口；所有配置和备用设置合计最多 48 个“配置值 / 接口号 / 备用设置”变体 |
| 描述符缓存 | 只缓存 Device、Configuration、String 和 HID Report。单个配置树或 Report 描述符不超过 1024 字节，字符串不超过 254 字节；最多 24 个字符串索引、8 个 LANGID，原始缓存约 12 KiB |
| 未镜像的描述符与请求 | 不缓存也不转发 BOS、Device Qualifier、Other-Speed Configuration、HID Physical、Microsoft OS 或厂商扩展描述符；USB 厂商自定义控制请求（`bmRequestType` 的请求类型为 Vendor）不会转发到下游。通过标准 HID 类 `GET_REPORT` / `SET_REPORT` 承载的厂商自定义报告不属于此列，详见下文 |
| 报告 | Interrupt 报告原始载荷最多 64 字节；每个接口的每个方向有 8 条队列。队列满、超长或传输失败只计数，不保证无损 |
| HID 类控制 | 支持 `GET_REPORT`、`SET_REPORT`、`GET_IDLE`、`SET_IDLE`、`GET_PROTOCOL`、`SET_PROTOCOL`（含厂商自定义的 Input/Output/Feature Report），其中协议切换仅对 Boot 接口有效；有数据阶段的请求不超过 160 字节。其他 HID 类请求返回 STALL |
| 上游 EP0 | 支持 8、16、32、64 字节最大包长并跟随下游设置；实物板测目前只覆盖 8 字节和 64 字节 |
| 其他接口/类 | 不转发大容量存储、音频、视频、CDC 等非 HID 类，也不支持自定义 USB 设备类 |

### 厂商私有软件与基于 HID 的私有协议

**“厂商私有”不等于“不能透传”。** 本固件不解析具体厂商的命令，但会把原始报告和标准 HID 类控制请求交给下游，由真实设备应答。厂商自定义的 Usage Page、Report ID、Input/Output/Feature Report，以及通过 Interrupt IN、Interrupt OUT、`GET_REPORT` / `SET_REPORT` 实现的私有 HID 协议，都会原样通过；上游的 VID/PID、字符串和 Report 描述符也与下游一致。因此，只要厂商软件只通过标准 HID 通道与设备通信，它就属于支持范围，桥接不要求固件认识该厂商的协议。

一个实用判断：**如果鼠标在未安装厂商软件的电脑上仍能使用此前配置好的功能**（如 DPI、按键映射、宏或板载配置），通常说明这些配置保存在设备内，并由标准 HID 报告触发或读取。这类设备及其基于 HID 的私有协议是支持的。

真正不支持的是另一类“厂商私有”：需要 USB 厂商自定义控制请求（`bmRequestType` 的请求类型为 Vendor，而非 HID 类）、Microsoft OS 扩展描述符、WinUSB 或专用驱动、非 HID 伴随接口或专用通道的功能。当前固件不会镜像或转发这些请求。基于 HID 的私有报告也仍受报告长度和控制缓冲上限的约束。

## 目录与核心文件

```text
Mousedeliver/
├── README.md
├── Mousedeliver.ioc                  # CubeMX 引脚、时钟与外设配置
├── Core/
│   ├── Inc/
│   │   ├── tusb_config.h             # TinyUSB 角色、实例数和缓冲区
│   │   ├── usb_tinyusb.h
│   │   ├── usb_descriptor_cache.h
│   │   └── usb_hid_bridge.h
│   └── Src/
│       ├── main.c                    # 时钟/HAL 初始化、主循环
│       ├── usb_tinyusb.c             # 双口 USB 初始化、任务、回调、日志
│       ├── usb_descriptor_cache.c    # 描述符采集、缓存和上游应答
│       └── usb_hid_bridge.c          # 报告路由、控制转发、统计
├── Drivers/                          # STM32CubeF4 HAL 与 CMSIS
├── Middlewares/Third_Party/TinyUSB/  # 固定版本的 TinyUSB 源码及本地修改
└── MDK-ARM/
    ├── Mousedeliver.uvprojx          # Keil 工程（唯一构建入口）
    ├── startup_stm32f407xx.s
    └── RTE/
```

工程中常见的调参入口：

| 要调整的内容 | 位置 |
| --- | --- |
| USB 角色、HID 实例数、接口/端点上限、枚举缓冲、HID 端点缓冲、DWC2 完成回调 | [tusb_config.h](Core/Inc/tusb_config.h) |
| 配置、字符串、HID 变体、原始描述符缓存的容量 | [usb_descriptor_cache.c](Core/Src/usb_descriptor_cache.c) 文件开头的枚举 |
| 报告队列深度与单份长度、控制超时、延迟统计窗口 | [usb_hid_bridge.c](Core/Src/usb_hid_bridge.c) 文件开头的枚举 |
| 上游重连延时、日志 FIFO 大小 | [usb_tinyusb.c](Core/Src/usb_tinyusb.c) 文件开头的枚举 |

`Core/Src/usb_otg.c` 是 CubeMX 生成的 USB 初始化参考文件，HAL 的 USB HCD/PCD 驱动源码也保留在 `Drivers/` 中，但它们**不在当前 Keil 目标里编译**。当前固件由 [usb_tinyusb.c](Core/Src/usb_tinyusb.c) 配置 USB 引脚、时钟和中断，并由 TinyUSB 直接接管控制器。

## 构建

环境已验证：

- Keil MDK-ARM 5.43.1，Arm Compiler 6.24
- Keil.STM32F4xx_DFP 3.1.1，ARM CMSIS 6.4.0
- `.ioc` 由 STM32CubeMX 6.19.0 / STM32CubeF4 1.28.3 生成

步骤：

1. 安装 Keil MDK-ARM 及上表中的设备包、CMSIS 包；其他兼容版本未验证。
2. 用 Keil µVision 打开 [MDK-ARM/Mousedeliver.uvprojx](MDK-ARM/Mousedeliver.uvprojx)，目标选择 `Mousedeliver`。
3. 执行 Build 或 Rebuild（F7）。本工程没有 Makefile 或 CMake 入口，Keil 工程即构建入口。
4. 构建产出位于 `MDK-ARM/Mousedeliver/`，包括 `.axf` 和可烧录的 `.hex`。

按当前源码重新完整构建的结果为 **0 Error(s), 0 Warning(s)**。

> 构建输出目录 `MDK-ARM/Mousedeliver/`、`*.uvguix.*` 以及串口/烧录日志可能包含本机路径、主机名、账户名或调试器信息，不属于源代码，发布时请勿提交。

## 烧录与运行

1. 确认板级供电、下游 5 V VBUS、PB12 检测电路和 PA12 上拉处理符合[硬件连接](#硬件连接)中的说明。
2. 通过 Keil 和板上调试接口下载程序，或用支持 STM32F4 的 SWD 烧录器写入生成的 HEX，然后复位。
3. 将鼠标或接收器接到下游 `OTG_FS` 口，将电脑接到上游 `OTG_HS` 口。上下游谁先接入都可以；在描述符缓存完成前，电脑侧不会出现设备。
4. 可选：用 3.3 V TTL 串口工具连接 USART1，设置 115200 8N1，观察启动、采集、枚举、速率和控制日志。

正常启动并接入设备后，串口会依次出现类似阶段标记（省略了具体数值）：

```text
[USB] FS Host ready, HS Device waiting for descriptors and PC VBUS
[HOST] mounted ... speed=full
[BRIDGE] cached ... configurations=... hid=... strings=... lang=... ep0=...
[DEVICE] attaching with downstream descriptors
[DEVICE] mounted, speed=full
[RATE] if=... in=... err=0 peak=...
```

常见日志行：

| 前缀 | 含义 |
| --- | --- |
| `[HOST]` / `[HID]` | 下游挂载、卸载，以及 HID 接口和 Report 描述符长度信息 |
| `[BRIDGE]` | 描述符采集结果；`descriptor capture failed at step ...` 后会给出失败原因，此时上游不会上线 |
| `[CTRL]` | 控制请求的方向、请求值、实际返回长度、下游结果以及上游应答状态 |
| `[RATE]` | 约每秒一次，按接口统计输入/输出收到的数量、发送成功数、错误数和队列峰值 |
| `[LAT]` | 按接口给出的延迟汇总，包括计数、最小/最大周期数及 p50/p95/p99 的上界（微秒） |
| `LAT100,...` | 当前固件对第一个 Mouse 协议接口每 10 ms 输出一行窗口统计，包含有效报告数、延迟周期总和、最小/最大周期数及跳过数 |

说明：

- `LAT` 的计时从下游 Host 接收完成中断到同一份报告在上游 Device 发送完成中断，使用 168 MHz 的 DWT 周期计数器。它**包含固件排队和等待电脑 USB IN 轮询的时间**，不是从鼠标传感器到屏幕显示的端到端延迟。
- 若 Cortex-M4 的 DWT 周期计数器不可用，延迟统计会被跳过，不影响 USB 报告转发。
- 串口日志走一个约 2 KiB 的队列和 256 字节的 DMA 缓冲；队列满时会丢弃日志，不阻塞 USB 转发。日志是诊断辅助，报告计数和错误应以串口统计、协议抓包或两侧应用的实际结果交叉核对。

### 常见问题

| 现象 | 排查方向 |
| --- | --- |
| 电脑侧始终不出现设备 | 确认下游已挂载且日志出现 `[BRIDGE] cached`；确认 PB12 为高电平；查看采集失败的具体原因 |
| 下游已识别，但上游不转发 | 确认 `[DEVICE] mounted` 出现；检查报告是否超出 64 字节、接口或端点是否超出支持范围 |
| 下游空载仍像是被插入，拔出检测无效 | 检查 PA12 是否仍有外部上拉电阻 |
| 电脑侧反复断开重连 | 查看 `[CTRL]` 是否有超时或 `[DEVICE] detaching: control state changed`；检查下游供电、共地和接口兼容性 |
| 日志不完整 | 115200 波特率下日志本身可能被队列丢弃；减少同时活动的接口或降低统计输出后再观察 |

## 验证状态

以下为开发阶段的实测或离线验证摘要。本目录只包含固件工程，离线测试夹具、抓包和原始测量记录未随本目录提供；测试样本以下游设备类别表示，未列出品牌、VID/PID 或测试主机信息。

| 验证项 | 结果 |
| --- | --- |
| 描述符镜像 | 三款全速 USB 无线接收器在相同速度和已观测请求下，直连与桥接的 Device、Configuration、String、HID Report 响应字节一致；换插时上游 EP0 包长按 64 → 8 → 64 字节切换，三款设备均能枚举 |
| 多接口与 HID 控制 | 2、3、4 个 HID 接口的接收器完成板测；通过下游执行的 `SET_IDLE`、`SET_REPORT`、`GET_REPORT` 等请求能返回电脑。电脑侧拔出重插后收到 1502 份鼠标报告，STM32 两侧计数一致，错误 0 |
| 回报率 | 全速有线鼠标连续移动 14 s，下游收到 14,000 份报告，上游发送 13,999 次，平均 999.93 Hz，传输错误 0，最高队列深度 2。另一次 9 s 回归中板端和 USB 抓包均记录 9,000 份报告，错误 0，队列峰值 2 |
| 板内转发延迟 | 全速有线鼠标共 8,026 份有效报告，平均 0.482 ms，最短 0.069 ms，最长 1.068 ms，传输错误和跳过样本均为 0 |
| 状态机离线验证 | 使用固件的缓存和桥接状态机配合模拟 Host/Device API，覆盖配置值切换、备用设置 0/1 的端点和 Report 映射、独立 Interrupt OUT 队列及背压、Report ID、延后 `SET_REPORT` 状态应答、短包 `GET_REPORT`、STALL、Boot Protocol 选择、过期 SETUP 和超时恢复 |
| 当前源码构建 | Arm Compiler 6.24 完整重建为 0 Error(s), 0 Warning(s) |

仍待实物验证或不支持的范围：

- 现有板测样机都只声明单配置、备用设置 0 和 Interrupt IN。多配置切换、非默认备用设置、Interrupt OUT 和 Boot Protocol 切换只经过离线状态机验证，尚无对应实物链路数据。
- 低速设备不支持；16/32 字节 EP0、实际提供的非 ASCII 字符串、扩展描述符仍需对应实物验证。ZLP、STALL 的物理包级行为尚待总线分析仪确认。
- 尚缺少长时间、高回报率下的丢包/延迟统计，以及更多设备类别的兼容性矩阵。

## 二次开发注意事项

### TinyUSB 补丁不是上游原样代码

随附的 TinyUSB 基于 0.21.0（上游提交 `dae3f9a366bfcddbf9dcf1b48d7500286a849539`），并对 Device、Host、HID 和 DWC2 做了本地修改，例如：

- 允许同一 MCU 的两个控制器分别以 Host 和 Device 工作，并在运行时按应用条件连接或断开上游 Device；
- 让上游 EP0 包长跟随下游 Device 描述符；
- 支持延迟应答或延迟 OUT 状态阶段、按令牌隔离过期控制传输，以及在配置/备用设置改变后重开 HID 接口；
- 在重配置时保留当前 SETUP 包与总线状态，重置 HID 类驱动并重开对应端点；
- 修正 DWC2 Host 在 1 ms 中断 IN 已完成时额外停通道造成的隔帧漏收；
- 为 Device 的 HID 接口重配置预留固定 FIFO，并提供 Host/Device IN 完成时间戳钩子。

修改记录和接口说明见 [TinyUSB/README.md](Middlewares/Third_Party/TinyUSB/README.md)。升级 TinyUSB 时不能直接覆盖这些文件，应逐项重放并重新做描述符、控制传输和回报率验证。

### CubeMX 重新生成有覆盖风险

[Mousedeliver.ioc](Mousedeliver.ioc) 已配置 `OTG_FS` 为 Host、`OTG_HS` 为 Device 全速模式。直接用 CubeMX 重新生成 Keil 工程时，可能重新插入 HAL 的 USB 初始化调用，或覆盖 `main.c`、GPIO/USART 初始化及 TinyUSB 源文件组。重新生成后请确认：

- Keil 目标仍保留 TinyUSB 源文件组和 `Middlewares/Third_Party/TinyUSB/src` 头文件路径；
- `main()` 仍调用 `usb_tinyusb_init()` 和每轮循环的 `usb_tinyusb_task()`；
- CubeMX 生成的 `usb_otg.c` 及 HAL HCD/PCD 编译单元不进入当前目标，避免与 TinyUSB 重复接管 USB 中断和控制器；
- TinyUSB 的本地修改仍在，且编译无新增错误或警告。

建议把当前工程作为基线，用版本差异逐项合并 CubeMX 生成结果，而不是整目录覆盖。

## 第三方组件与许可

以下组件归各自作者所有，随工程保留了许可证文件，再分发时请一并保留：

| 组件 | 位置 | 许可证 |
| --- | --- | --- |
| TinyUSB 0.21.0（含本地修改） | [Middlewares/Third_Party/TinyUSB](Middlewares/Third_Party/TinyUSB) | MIT，见 [LICENSE](Middlewares/Third_Party/TinyUSB/LICENSE) |
| STM32F4xx HAL Driver | [Drivers/STM32F4xx_HAL_Driver](Drivers/STM32F4xx_HAL_Driver) | BSD-3-Clause，见 [LICENSE.txt](Drivers/STM32F4xx_HAL_Driver/LICENSE.txt) |
| CMSIS / STM32F4 设备头文件 | [Drivers/CMSIS](Drivers/CMSIS) | Apache-2.0，见 [LICENSE.txt](Drivers/CMSIS/Device/ST/STM32F4xx/LICENSE.txt) |

第三方许可证不改变工程自有代码的授权方式；如要正式对外开源，请由项目作者在仓库根目录补充项目级 `LICENSE` 文件并在此说明。
