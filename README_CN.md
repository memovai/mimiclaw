# MimiClaw: $5 芯片上的口袋 AI 助理

<p align="center">
  <img src="assets/banner.png" alt="MimiClaw" width="500" />
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-yellow.svg" alt="License: MIT"></a>
  <a href="https://deepwiki.com/memovai/mimiclaw"><img src="https://img.shields.io/badge/DeepWiki-mimiclaw-blue.svg" alt="DeepWiki"></a>
  <a href="https://discord.gg/r8ZxSvB8Yr"><img src="https://img.shields.io/badge/Discord-mimiclaw-5865F2?logo=discord&logoColor=white" alt="Discord"></a>
  <a href="https://x.com/ssslvky"><img src="https://img.shields.io/badge/X-@ssslvky-black?logo=x" alt="X"></a>
</p>

<p align="center">
  <strong><a href="README.md">English</a> | <a href="README_CN.md">中文</a> | <a href="README_JA.md">日本語</a></strong>
</p>

**$5 芯片上的 AI 助理（OpenClaw）。没有 Linux，没有 Node.js，纯 C。**

MimiClaw 把一块小小的 ESP32-S3 开发板变成你的私人 AI 助理。插上 USB 供电，连上 WiFi，通过 Telegram 跟它对话 — 它能处理你丢给它的任何任务，还会随时间积累本地记忆不断进化 — 全部跑在一颗拇指大小的芯片上。

## 认识 MimiClaw

- **小巧** — 没有 Linux，没有 Node.js，没有臃肿依赖 — 纯 C
- **好用** — 在 Telegram 发消息，剩下的它来搞定
- **忠诚** — 从记忆中学习，跨重启也不会忘
- **能干** — USB 供电，0.5W，24/7 运行
- **可爱** — 一块 ESP32-S3 开发板，$5，没了

## 工作原理

![](assets/mimiclaw.png)

Telegram、飞书和 WebSocket 共用板上的 Agent 循环。ESP32-S3 从 Flash 选取上下文，调用远端 Anthropic、OpenAI 或 Gemini 模型，在本地执行工具并回复。会话和记忆保存在板上，选入提示词的内容和工具结果会发送到模型端点。

## Benchmark 结果

以下为论文定稿《Personal Agents on Resource-Constrained Edge Devices》第 3 至 6 章的历史实测。各行采用各自的任务集和配置。

| 实验 | 样本与指标 | 定稿结果 |
|---|---|---|
| 完整 τ-bench | 零售 115 题、航空 50 题，每题每端各 3 次；相同 Gemini 3.7 Flash 策略，模拟用户和数据库在笔记本上 | 单次成功率：ESP32-S3 **78.8%**，笔记本 **80.4%**。配对差 −1.6 个百分点，95% 区间 [−3.6, +0.4]。共完成 990 次。 |
| 改编 PinchBench | 52 题，每模型每题 3 次，单次得分 ≥0.5 为通过 | GPT-5.4 与 Gemini 3.7 Flash 均有 **38/52** 题至少通过一次；三次全过分别为 **33/52** 和 **21/52**。 |
| 本地 CSV 算子 | 3 个选定任务，每种配置各重复 3 次，同提示词比较分页读取与本地计算 | 数值小节正确率从 **16.1% 升至 43.5%**，累计请求体字节减少 **42.3%**；平均回复时间未缩短。 |
| 记忆选择 | 9 段历史对话重建、144 问，固定 2 KiB 上下文预算 | 使用查询相关性后答对 **48/144**，无查询信号时为 **12/144**；提升 **25.0 个百分点**，按对话重采样的 95% 区间为 [16.7, 32.6]。 |
| 带检查的多步计划 | GPT-5.4，36 个留出任务，四种配置合计 431 次有效评分 | 平均模型调用 **8.1 → 5.8**，平均得分 **0.728 → 0.757**，达到预设非劣效标准。仅提示模型批处理已贡献约三分之二的调用节省。 |
| Lua 技能库 | 8 个适配设备预算的 SkillsBench 任务，每题每组 3 次 | 封装库成功 **20/24** 次，无技能 **5/24**、文字指令 **4/24**、模型现场编写脚本 **3/24**。 |

实验固件开关、运行命令和 τ-bench 分领域数据见[实验指南](experiments/README.md)。

## 快速开始

### 你需要

- 一块 **ESP32-S3 开发板**，16MB Flash + 8MB PSRAM（如小智 AI 开发板，~¥30）
- 一根 **USB Type-C 数据线**
- 一个 **Telegram Bot Token** — 在 Telegram 找 [@BotFather](https://t.me/BotFather) 创建
- 一个 **Anthropic API Key** — 从 [console.anthropic.com](https://console.anthropic.com) 获取，或一个 **OpenAI API Key** — 从 [platform.openai.com](https://platform.openai.com) 获取

### 安装

```bash
# 需要先安装 ESP-IDF v5.5+:
# https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/

git clone https://github.com/memovai/mimiclaw.git
cd mimiclaw

idf.py set-target esp32s3
```

<details>
<summary>Ubuntu 安装</summary>

建议基线：

- Ubuntu 22.04/24.04
- Python >= 3.10
- CMake >= 3.16
- Ninja >= 1.10
- Git >= 2.34
- flex >= 2.6
- bison >= 3.8
- gperf >= 3.1
- dfu-util >= 0.11
- `libusb-1.0-0`、`libffi-dev`、`libssl-dev`

Ubuntu 安装与构建：

```bash
sudo apt-get update
sudo apt-get install -y git wget flex bison gperf python3 python3-pip python3-venv \
  cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0

./scripts/setup_idf_ubuntu.sh
./scripts/build_ubuntu.sh
```

</details>

<details>
<summary>macOS 安装</summary>

建议基线：

- macOS 12/13/14
- Xcode Command Line Tools
- Homebrew
- Python >= 3.10
- CMake >= 3.16
- Ninja >= 1.10
- Git >= 2.34
- flex >= 2.6
- bison >= 3.8
- gperf >= 3.1
- dfu-util >= 0.11
- `libusb`、`libffi`、`openssl`

macOS 安装与构建：

```bash
xcode-select --install
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

./scripts/setup_idf_macos.sh
./scripts/build_macos.sh
```

</details>

### 配置

MimiClaw 使用**两层配置**：`mimi_secrets.h` 提供编译时默认值，串口 CLI 可在运行时覆盖。CLI 设置的值存在 NVS Flash 中，优先级高于编译时值。

```bash
cp main/mimi_secrets.h.example main/mimi_secrets.h
```

编辑 `main/mimi_secrets.h`：

```c
#define MIMI_SECRET_WIFI_SSID       "你的WiFi名"
#define MIMI_SECRET_WIFI_PASS       "你的WiFi密码"
#define MIMI_SECRET_TG_TOKEN        "123456:ABC-DEF1234ghIkl-zyx57W2v1u123ew11"
#define MIMI_SECRET_API_KEY         "sk-ant-api03-xxxxx"
#define MIMI_SECRET_MODEL_PROVIDER  "anthropic"     // "anthropic" 或 "openai"
#define MIMI_SECRET_SEARCH_KEY      ""              // 可选：Brave Search API key
#define MIMI_SECRET_TAVILY_KEY      ""              // 可选：Tavily API key（优先）
#define MIMI_SECRET_PROXY_HOST      "10.0.0.1"      // 可选：代理地址
#define MIMI_SECRET_PROXY_PORT      "7897"           // 可选：代理端口
```

然后编译烧录：

> **仅首次安装使用完整烧录。** 完整烧录会覆盖 SPIFFS 中的记忆、对话、定时任务和自定义技能。[升级前请先备份](docs/FLASH_UPGRADE.md)。设备从 `ota_0` 启动且分区和文件系统配置兼容时，可用 `idf.py -p PORT app-flash` 仅更新应用。

```bash
# 完整编译（修改 mimi_secrets.h 后必须 fullclean）
idf.py fullclean && idf.py build

# 查找串口
ls /dev/cu.usb*          # macOS
ls /dev/ttyACM*          # Linux

# 烧录并监控（将 PORT 替换为你的串口）
# USB 转接器：大概率是 /dev/cu.usbmodem11401（macOS）或 /dev/ttyACM0（Linux）
idf.py -p PORT flash monitor
```

> **注意：请插对 USB 口！** 大多数 ESP32-S3 开发板有两个 Type-C 接口，必须插标有 **USB** 的那个口（原生 USB Serial/JTAG），**不要**插标有 **COM** 的口（外部 UART 桥接）。插错口会导致烧录/监控失败。
>
> <details>
> <summary>查看参考图片</summary>
>
> <img src="assets/esp32s3-usb-port.jpg" alt="请插 USB 口，不要插 COM 口" width="480" />
>
> </details>

### 代理配置（国内用户）

在国内需要代理才能访问 Telegram 和 Anthropic API。MimiClaw 内置 HTTP CONNECT 隧道支持。

**前提**：局域网内有一个支持 HTTP CONNECT 的代理（Clash Verge、V2Ray 等），并开启了「允许局域网连接」。

可以在 `mimi_secrets.h` 中编译时设置，也可以通过串口 CLI 随时修改：

```
mimi> set_proxy 192.168.1.83 7897   # 设置代理
mimi> clear_proxy                    # 清除代理
```

> **提示**：确保 ESP32-S3 和代理机器在同一局域网。Clash Verge 在「设置 → 允许局域网」中开启。

### CLI 命令（通过 UART/COM 口连接）

通过串口连接即可配置和调试。**配置命令**让你无需重新编译就能修改设置 — 随时随地插上 USB 线就能改。

**运行时配置**（存入 NVS，覆盖编译时默认值）：

```
mimi> wifi_set MySSID MyPassword   # 换 WiFi
mimi> set_tg_token 123456:ABC...   # 换 Telegram Bot Token
mimi> model_use openai gpt-6.3-astra
mimi> set_api_key <key>
mimi> llm_info
mimi> set_proxy 192.168.1.83 7897  # 设置代理
mimi> clear_proxy                  # 清除代理
mimi> set_search_key BSA...        # 设置 Brave Search API Key
mimi> set_tavily_key tvly-...      # 设置 Tavily API Key（优先）
mimi> config_show                  # 查看所有配置（脱敏显示）
mimi> config_reset                 # 重置连接配置，保留 Telegram 主人绑定和离线任务
```

支持 Anthropic、Gemini 和自定义 HTTPS 网关。先选择模型和地址，再在私密终端输入密钥。详见[模型接入与本地模拟](docs/MODEL_SETUP.md)。

**调试与运维：**

```
mimi> wifi_status              # 连上了吗？
mimi> memory_read              # 看看它记住了什么
mimi> memory_write "内容"       # 写入 MEMORY.md
mimi> heap_info                # 还剩多少内存？
mimi> session_list             # 列出所有会话
mimi> session_clear 12345      # 删除一个会话
mimi> heartbeat_trigger           # 手动触发一次心跳检查
mimi> cron_start                  # 立即启动 cron 调度器
mimi> restart                     # 重启
```

### USB (JTAG) 与 UART：哪个口做什么

大多数 ESP32-S3 开发板有 **两个 USB-C 口**：

| 端口 | 用途 |
|------|------|
| **USB**（JTAG） | `idf.py flash`、JTAG 调试 |
| **COM**（UART） | **REPL 命令行**、串口控制台 |

> **REPL 必须连接 UART（COM）口。** USB（JTAG）口不支持交互式 REPL 输入。

<details>
<summary>端口详情与推荐工作流</summary>

| 端口 | 标注 | 协议 |
|------|------|------|
| **USB** | USB / JTAG | 原生 USB Serial/JTAG |
| **COM** | UART / COM | 外置 UART 桥接芯片（CP2102/CH340） |

ESP-IDF 控制台默认配置为 UART 输出（`CONFIG_ESP_CONSOLE_UART_DEFAULT=y`）。

**同时连接两个口时：**

- USB（JTAG）口负责烧录/下载，并提供辅助串口输出
- UART（COM）口提供主要的交互式控制台，用于 REPL
- macOS 下两个口都会显示为 `/dev/cu.usbmodem*` 或 `/dev/cu.usbserial-*`，用 `ls /dev/cu.usb*` 区分
- Linux 下 USB（JTAG）通常是 `/dev/ttyACM0`，UART 通常是 `/dev/ttyUSB0`

**推荐工作流：**

```bash
# 通过 USB（JTAG）口烧录
idf.py -p /dev/cu.usbmodem11401 flash

# 通过 UART（COM）口打开 REPL
idf.py -p /dev/cu.usbserial-110 monitor
# 或使用任意串口工具：screen、minicom、PuTTY，波特率 115200
```

</details>

## 在设备上体验

[Heuge 离线模型系统](heuge/README.md)让 Lua 技能和串口 harness 共用板端模型。第一个示例是 MNIST 手写数字识别。运行 `bash heuge/build.sh` 和 `python3 heuge/models/mnist/demo.py` 即可在电脑上试画。

[Heuge 任务发现](heuge/README.md#discover-rules-from-confirmed-events)可以按任务积累带真实标签的读数，自动训练并用后续数据检验规则。运行 `bash heuge/build.sh`，再运行 `python3 experiments/heuge/discover.py experiments/heuge/example-history.csv` 即可离线回放示例。结果中，`light` 通过后续验证，建议审批。 `drift` 因预测失准被标记为数据漂移。

单路传感器二分类可调用 `heuge_build` 自动比较阈值和区间规则。设备所有者在串口用独立样本验收后，Lua 就能用 `heuge.run("active", "80")` 离线预测。参见[构建、审批和回滚示例](heuge/README.md#search-and-approve-a-sensor-rule)。

[Heuge 接入指南](docs/HEUGE_GATEWAY.md)介绍板端 HTTP 拟合与推理、已有模型 API 的工具调用，以及可选的 Codex、Claude Code 和 Ollama 网关。

在私密 USB 串口里运行 `doctor` 查看本地诊断，运行 `pair` 获取配网热点密码和设备令牌。两者每次重启都会更换。[管理页面](docs/WIFI_ONBOARDING_AP.md)和 WebSocket 使用明文传输，只在可信网络使用。

- 在可信局域网中打开 `http://设备IP:18789/live`，查看[实时面板](docs/LIVE_ACTIVITY.md)。面板只读，无需登录，局域网内可见使用统计。
- 通过串口[定时运行一个本地 Lua 技能](docs/OFFLINE_SKILLS.md)。运行时无需联网或调用模型。`offline start` 仅本次启动有效，`offline save` 可在重启校验通过后恢复。
- 用 `skill_version` [保存或恢复 Lua 脚本检查点](docs/SKILL_VERSION.md)。回滚前执行 `offline stop` 并确认 `saved=none`。
- 用 `tg_owner set <用户ID>` [仅接收本人 Telegram 私聊](docs/TELEGRAM_OWNER.md)。默认关闭，绑定后 `config_reset` 仍保留此限制。
- 用串口命令 `mem_explain "favorite book" 128` 预览 128 字节预算下的画像记忆取舍。终端会显示私人信息。
- [会话轮转](docs/ARCHITECTURE.md#storage-layout-spiffs)默认关闭，启用后每个会话保留最近两代文件。

## 记忆

默认 L3 配置会按当前问题对用户资料排序，在字节预算内选取记录，并结合近期事件构造上下文。串口命令 `mem_level`、`mem_stat`、`mem_dump` 可查看配置和内容。

| 文件 | 说明 |
|------|------|
| `SOUL.md` | 机器人的人设 — 编辑它来改变行为方式 |
| `USER.md` | 关于你的信息 — 姓名、偏好、语言 |
| `MEMORY.md` | 长期记忆 — 它应该一直记住的事 |
| `profile.tsv`、`events.tsv` | 结构化资料和带日期的事件记录 |
| `HEARTBEAT.md` | 待办清单 — 机器人定期检查并自主执行 |
| `cron.json` | 定时任务 — AI 创建的周期性或一次性任务 |
| `2026-02-05.md` | 每日笔记 — 今天发生了什么 |
| `tg_12345.jsonl` | 聊天记录 — 你和它的对话 |

## 工具

工具在板端执行。文件支持分页读取；CSV 工具直接扫描 Flash 上的数据并返回聚合结果；Lua 技能目录可同时包含说明和复用脚本。串口输入 `exp plan=on guards=on` 可开启多步计划。某一步的检查失败后，设备停止后续步骤，将实际结果返回模型重新规划，已完成的操作仍然生效。

| 工具 | 说明 |
|------|------|
| `web_search` | 通过 Tavily（优先）或 Brave 搜索网页，获取实时信息 |
| `get_current_time` | 通过 HTTP 获取当前日期和时间，并设置系统时钟 |
| `cron_add` | 创建定时或一次性任务（LLM 自主创建 cron 任务） |
| `cron_list` | 列出所有已调度的 cron 任务 |
| `cron_remove` | 按 ID 删除 cron 任务 |

启用网页搜索可在 `mimi_secrets.h` 中设置 [Tavily API key](https://app.tavily.com/home)（优先，`MIMI_SECRET_TAVILY_KEY`），或 [Brave Search API key](https://brave.com/search/api/)（`MIMI_SECRET_SEARCH_KEY`）。

## 定时任务（Cron）

MimiClaw 内置 cron 调度器，让 AI 可以自主安排任务。LLM 可以通过 `cron_add` 工具创建周期性任务（"每 N 秒"）或一次性任务（"在某个时间戳"）。任务触发时，消息会注入到 Agent 循环 — AI 自动醒来、处理任务并回复。

任务持久化存储在 SPIFFS（`cron.json`），重启后不会丢失。典型用途：每日总结、定时提醒、定期巡检。

## 心跳（Heartbeat）

心跳服务会定期读取 SPIFFS 上的 `HEARTBEAT.md`，检查是否有待办事项。如果发现未完成的条目（非空行、非标题、非已勾选的 `- [x]`），就会向 Agent 循环发送提示，让 AI 自主处理。

这让 MimiClaw 变成一个主动型助理 — 把任务写入 `HEARTBEAT.md`，机器人会在下一次心跳周期自动拾取执行（默认每 30 分钟）。

## 其他功能

- **WebSocket 网关**使用端口 18789，握手时需发送 `Authorization: Bearer <device-token>`。
- **OTA 更新** — WiFi 远程刷固件，无需 USB
- **双核** — 网络 I/O 和 AI 处理分别跑在不同 CPU 核心
- **HTTP 代理** — CONNECT 隧道，适配受限网络
- **多提供商**：运行时可切换 Anthropic、OpenAI 和 Gemini
- **定时任务** — AI 可自主创建周期性和一次性任务，重启后持久保存
- **心跳服务** — 定期检查任务文件，驱动 AI 自主执行
- **工具调用**：ReAct 循环将模型的工具请求分派给板端处理函数

## 开发者

技术细节在 `docs/` 文件夹：

- **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** — 系统设计、模块划分、任务布局、内存分配、协议、Flash 分区
- **[docs/TODO.md](docs/TODO.md)** — 功能差距和路线图
- **[docs/WIFI_ONBOARDING_AP.md](docs/WIFI_ONBOARDING_AP.md)** — 说明本地 `MimiClaw-XXXX` onboarding / 管理热点的使用方式
- **[docs/im-integration/](docs/im-integration/README.md)** — IM 通道集成指南（飞书等）

## 贡献

提交 Issue 或 Pull Request 前，请先阅读 **[CONTRIBUTING.md](CONTRIBUTING.md)**。

## 贡献者

感谢所有为 MimiClaw 做出贡献的开发者。

<a href="https://github.com/memovai/mimiclaw/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=memovai/mimiclaw" alt="MimiClaw contributors" />
</a>

## 许可证

MIT

## 致谢

灵感来自 [OpenClaw](https://github.com/openclaw/openclaw) 和 [Nanobot](https://github.com/HKUDS/nanobot)。MimiClaw 为嵌入式硬件重新实现了核心 AI Agent 架构 — 没有 Linux，没有服务器，只有一颗 $5 的芯片。

## Star History

<a href="https://www.star-history.com/?repos=memovai%2Fmimiclaw&type=date&legend=top-left">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/image?repos=memovai/mimiclaw&type=date&theme=dark&legend=top-left" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/image?repos=memovai/mimiclaw&type=date&legend=top-left" />
   <img alt="Star History Chart" src="https://api.star-history.com/image?repos=memovai/mimiclaw&type=date&legend=top-left" />
 </picture>
</a>
