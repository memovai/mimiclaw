# MimiClaw: Pocket AI Assistant on a $5 Chip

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

**The world's first AI assistant(OpenClaw) on a $5 chip. No Linux. No Node.js. Just pure C**

MimiClaw turns a tiny ESP32-S3 board into a personal AI assistant. Plug it into USB power, connect to WiFi, and talk to it through Telegram — it handles any task you throw at it and evolves over time with local memory — all on a chip the size of a thumb.

## Meet MimiClaw

- **Tiny** — No Linux, no Node.js, no bloat — just pure C
- **Handy** — Message it from Telegram, it handles the rest
- **Loyal** — Learns from memory, remembers across reboots
- **Energetic** — USB power, 0.5 W, runs 24/7
- **Lovable** — One ESP32-S3 board, $5, nothing else

## How It Works

![](assets/mimiclaw.png)

Telegram, Feishu and WebSocket messages enter the same FreeRTOS agent loop. The ESP32-S3 selects context from flash, calls a remote Anthropic, OpenAI or Gemini model, executes the requested tools and returns the reply. Session history and memory persist on the board. Selected context and tool results travel to the configured model endpoint.

## Benchmarks

These measurements come from the final thesis *Personal Agents on Resource-Constrained Edge Devices* (chapters 3–6). Each row describes its own experiment on ESP32-S3 with 8 MiB PSRAM and remote inference.

| Study | Workload and comparison | Measured result |
|---|---|---|
| Full τ-bench | 115 retail and 50 airline tasks, three trials per task per host. The device and laptop ran the same Gemini 3.7 Flash policy. The simulator and database ran on the laptop. | Success per trial was **78.8% on device and 80.4% on laptop**. The paired difference was −1.6 percentage points (95% interval −3.6 to +0.4). All 990 episodes finished. |
| Adapted PinchBench | 52 tasks, three trials per model. A trial passed at a score of 0.5 or higher. | GPT-5.4 and Gemini 3.7 Flash each passed **38/52** tasks at least once. They passed all three trials on **33/52** and **21/52** respectively. |
| Local CSV tools | Three selected tasks, three repetitions in each of four conditions. Compare paged reads with streaming operators under the same prompt. | Mean numerical-section correctness rose from **16.1% to 43.5%**. Cumulative request-body bytes fell **42.3%**. Mean reply time did not fall. |
| Memory selection | 144 questions over nine reconstructed historical conversations, with the same 2 KiB prompt budget. | Query-ranked flat selection answered **48/144** correctly against **12/144** without the query signal. The gain was **25.0 points** (conversation-bootstrap 95% interval 16.7 to 32.6). |
| Guarded plans | GPT-5.4, 36 held-out tasks, 431 scored runs across four configurations. | Mean calls fell from **8.1 to 5.8** and mean score moved from **0.728 to 0.757**, meeting the prespecified non-inferiority margin. The batching instruction alone accounted for about two thirds of the call reduction. |
| Packaged Lua skills | Eight device-feasible SkillsBench tasks, three trials per task in each condition. | Packaged libraries solved **20/24** runs, versus **5/24** without a skill, **4/24** with written instructions and **3/24** with model-written scripts. |

See the [benchmark guide](experiments/README.md) for firmware settings, runner commands and the archived τ-bench domain breakdown.

## Quick Start

### What You Need

- An **ESP32-S3 dev board** with 16 MB flash and 8 MB PSRAM (e.g. Xiaozhi AI board, ~$10)
- A **USB Type-C cable**
- A **Telegram bot token** — talk to [@BotFather](https://t.me/BotFather) on Telegram to create one
- An **Anthropic API key** — from [console.anthropic.com](https://console.anthropic.com), or an **OpenAI API key** — from [platform.openai.com](https://platform.openai.com)

### Install

```bash
# You need ESP-IDF v5.5+ installed first:
# https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/

git clone https://github.com/memovai/mimiclaw.git
cd mimiclaw

idf.py set-target esp32s3
```

<details>
<summary>Ubuntu Install</summary>

Recommended baseline:

- Ubuntu 22.04/24.04
- Python >= 3.10
- CMake >= 3.16
- Ninja >= 1.10
- Git >= 2.34
- flex >= 2.6
- bison >= 3.8
- gperf >= 3.1
- dfu-util >= 0.11
- `libusb-1.0-0`, `libffi-dev`, `libssl-dev`

Install and build on Ubuntu:

```bash
sudo apt-get update
sudo apt-get install -y git wget flex bison gperf python3 python3-pip python3-venv \
  cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0

./scripts/setup_idf_ubuntu.sh
./scripts/build_ubuntu.sh
```

</details>

<details>
<summary>macOS Install</summary>

Recommended baseline:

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
- `libusb`, `libffi`, `openssl`

Install and build on macOS:

```bash
xcode-select --install
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

./scripts/setup_idf_macos.sh
./scripts/build_macos.sh
```

</details>

### Configure

MimiClaw uses a **two-layer config** system: build-time defaults in `mimi_secrets.h`, with runtime overrides via the serial CLI. CLI values are stored in NVS flash and take priority over build-time values.

```bash
cp main/mimi_secrets.h.example main/mimi_secrets.h
```

Edit `main/mimi_secrets.h`:

```c
#define MIMI_SECRET_WIFI_SSID       "YourWiFiName"
#define MIMI_SECRET_WIFI_PASS       "YourWiFiPassword"
#define MIMI_SECRET_TG_TOKEN        "123456:ABC-DEF1234ghIkl-zyx57W2v1u123ew11"
#define MIMI_SECRET_API_KEY         "sk-ant-api03-xxxxx"
#define MIMI_SECRET_MODEL_PROVIDER  "anthropic"     // "anthropic" or "openai"
#define MIMI_SECRET_SEARCH_KEY      ""              // optional: Brave Search API key
#define MIMI_SECRET_TAVILY_KEY      ""              // optional: Tavily API key (preferred)
#define MIMI_SECRET_PROXY_HOST      ""              // optional: e.g. "10.0.0.1"
#define MIMI_SECRET_PROXY_PORT      ""              // optional: e.g. "7897"
```

Then build and flash:

> **First install only.** Full flashing replaces SPIFFS, including memory, conversations, schedules and custom skills. [Back up before upgrading](docs/FLASH_UPGRADE.md). For a compatible device booting from `ota_0`, use `idf.py -p PORT app-flash` to update only the application.

```bash
# Clean build (required after any mimi_secrets.h change)
idf.py fullclean && idf.py build

# Find your serial port
ls /dev/cu.usb*          # macOS
ls /dev/ttyACM*          # Linux

# Flash and monitor (replace PORT with your port)
# USB adapter: likely /dev/cu.usbmodem11401 (macOS) or /dev/ttyACM0 (Linux)
idf.py -p PORT flash monitor
```

> **Important: Plug into the correct USB port!** Most ESP32-S3 boards have two USB-C ports. You must use the one labeled **USB** (native USB Serial/JTAG), **not** the one labeled **COM** (external UART bridge). Plugging into the wrong port will cause flash/monitor failures.
>
> <details>
> <summary>Show reference photo</summary>
>
> <img src="assets/esp32s3-usb-port.jpg" alt="Plug into the USB port, not COM" width="480" />
>
> </details>

### CLI Commands (via UART/COM port)

Connect via serial to configure or debug. **Config commands** let you change settings without recompiling — just plug in a USB cable anywhere.

**Runtime config** (saved to NVS, overrides build-time defaults):

```
mimi> wifi_set MySSID MyPassword   # change WiFi network
mimi> set_tg_token 123456:ABC...   # change Telegram bot token
mimi> model_use openai gpt-6.3-astra
mimi> set_api_key <key>
mimi> llm_info
mimi> set_proxy 127.0.0.1 7897  # set HTTP proxy
mimi> clear_proxy                  # remove proxy
mimi> set_search_key BSA...        # set Brave Search API key
mimi> set_tavily_key tvly-...      # set Tavily API key (preferred)
mimi> config_show                  # show all config (masked)
mimi> config_reset                 # reset connections, keep Telegram owner and offline job
```

[Model setup](docs/MODEL_SETUP.md) covers Anthropic, Gemini and custom HTTPS gateways. Set the destination before entering its key in a private terminal.

**Debug & maintenance:**

```
mimi> wifi_status              # am I connected?
mimi> memory_read              # see what the bot remembers
mimi> memory_write "content"   # write to MEMORY.md
mimi> heap_info                # how much RAM is free?
mimi> session_list             # list all chat sessions
mimi> session_clear 12345      # wipe a conversation
mimi> heartbeat_trigger           # manually trigger a heartbeat check
mimi> cron_start                  # start cron scheduler now
mimi> restart                     # reboot
```

### USB (JTAG) vs UART: Which Port for What

Most ESP32-S3 dev boards expose **two USB-C ports**:

| Port | Use for |
|------|---------|
| **USB** (JTAG) | `idf.py flash`, JTAG debugging |
| **COM** (UART) | **REPL CLI**, serial console |

> **REPL requires the UART (COM) port.** The USB (JTAG) port does not support interactive REPL input.

<details>
<summary>Port details & recommended workflow</summary>

| Port | Label | Protocol |
|------|-------|----------|
| **USB** | USB / JTAG | Native USB Serial/JTAG |
| **COM** | UART / COM | External UART bridge (CP2102/CH340) |

The ESP-IDF console/REPL is configured to use UART by default (`CONFIG_ESP_CONSOLE_UART_DEFAULT=y`).

**If you have both ports connected simultaneously:**

- USB (JTAG) handles flash/download and provides secondary serial output
- UART (COM) provides the primary interactive console for the REPL
- macOS: both appear as `/dev/cu.usbmodem*` or `/dev/cu.usbserial-*` — run `ls /dev/cu.usb*` to identify
- Linux: USB (JTAG) → `/dev/ttyACM0`, UART → `/dev/ttyUSB0`

**Recommended workflow:**

```bash
# Flash via USB (JTAG) port
idf.py -p /dev/cu.usbmodem11401 flash

# Open REPL via UART (COM) port
idf.py -p /dev/cu.usbserial-110 monitor
# or use any serial terminal: screen, minicom, PuTTY at 115200 baud
```

</details>

## On the board

[Heuge](heuge/README.md) runs offline models from Lua skills and the serial harness. Try its MNIST drawing pad locally with `bash heuge/build.sh` followed by `python3 heuge/models/mnist/demo.py`.

[Heuge can learn a sensor rule](heuge/README.md#discover-rules-from-confirmed-events) from confirmed labels, check it against later readings and request owner approval before activation. After building the host runner, try `python3 experiments/heuge/discover.py experiments/heuge/example-history.csv`. The offline demo recommends `light` for review and flags `drift` after its predictions stop matching the labels.

[Heuge API and local gateway](docs/HEUGE_GATEWAY.md) covers offline board HTTP, native model tools and optional Codex, Claude Code and Ollama adapters.

Use a private USB console to run `doctor` for local diagnostics or `pair` for the setup Wi-Fi password and device token. Both credentials change on reboot. Use [settings and WebSocket](docs/WIFI_ONBOARDING_AP.md) only on trusted networks because traffic is unencrypted.

- Visit `http://BOARD_IP:18789/live` for [live activity](docs/LIVE_ACTIVITY.md). The read-only page exposes usage counts without authentication. Use a trusted network.
- Use the serial console to [run one local Lua skill on an interval](docs/OFFLINE_SKILLS.md). Use `offline start` for a temporary job or `offline save` for verified restart without a model or network.
- [Save or restore a Lua checkpoint](docs/SKILL_VERSION.md) with `skill_version`. Stop and disarm scheduled scripts before rolling back.
- [Limit inbound Telegram messages](docs/TELEGRAM_OWNER.md) to your own private chat with `tg_owner set <user_id>`. This optional setting survives `config_reset`.
- [Session rotation](docs/ARCHITECTURE.md#storage-layout-spiffs) is opt-in. It keeps the latest two file generations per chat.

## Memory

The default L3 memory configuration ranks profile records against the current query and packs them into a byte budget. The board also keeps recent events, editable Markdown notes and per-chat history. The serial commands `mem_level`, `mem_stat` and `mem_dump` inspect the active configuration and its state.

On the serial console, run `mem_explain "favorite book"` to preview which profile facts fit. Compare with `mem_explain "favorite book" 128` to try a smaller byte budget. Both commands leave the stored facts, recall counters and configured budget unchanged. The preview prints private profile contents to the serial terminal.

Each row covers a group of related facts. The highest-scoring key (`lead`) determines its rank. The score combines recency, key category, previous uses and, when query ranking is on, 100 points per matching query token (up to four). The current matcher uses alphanumeric tokens of at least two characters and can miss non-Latin text. `KEEP` means the group fits. `SKIP` means its conservative byte estimate (`need`) exceeds the remaining space (`left`), leaving room for smaller groups. The final lines show the selected text and actual bytes. This preview covers profile slots only. Events, Markdown notes and the overall prompt limit are separate.

| File | What it is |
|------|------------|
| `SOUL.md` | The bot's personality — edit this to change how it behaves |
| `USER.md` | Info about you — name, preferences, language |
| `MEMORY.md` | Long-term memory — things the bot should always remember |
| `profile.tsv`, `events.tsv` | Structured profile records and dated events |
| `HEARTBEAT.md` | Task list the bot checks periodically and acts on autonomously |
| `cron.json` | Scheduled jobs — recurring or one-shot tasks created by the AI |
| `2026-02-05.md` | Daily notes — what happened today |
| `tg_12345.jsonl` | Chat history — your conversation with the bot |

## Tools

The agent dispatches registered tools locally. File tools support paged reads. CSV operators scan data on flash and return bounded results. Lua skills package instructions and reusable scripts under `spiffs_data/skills/<name>/`. Enable guarded multi-step calls at the serial console with `exp plan=on guards=on`. A failed guard stops the remaining steps and returns the observed result for replanning. Earlier side effects remain applied.

| Tool | Description |
|------|-------------|
| `web_search` | Search the web via Tavily (preferred) or Brave for current information |
| `get_current_time` | Fetch current date/time via HTTP and set the system clock |
| `cron_add` | Schedule a recurring or one-shot task (the LLM creates cron jobs on its own) |
| `cron_list` | List all scheduled cron jobs |
| `cron_remove` | Remove a cron job by ID |

To enable web search, set a [Tavily API key](https://app.tavily.com/home) via `MIMI_SECRET_TAVILY_KEY` (preferred), or a [Brave Search API key](https://brave.com/search/api/) via `MIMI_SECRET_SEARCH_KEY` in `mimi_secrets.h`.

## Cron Tasks

MimiClaw has a built-in cron scheduler that lets the AI schedule its own tasks. The LLM can create recurring jobs ("every N seconds") or one-shot jobs ("at unix timestamp") via the `cron_add` tool. When a job fires, its message is injected into the agent loop — so the AI wakes up, processes the task, and responds.

Jobs are persisted to SPIFFS (`cron.json`) and survive reboots. Example use cases: daily summaries, periodic reminders, scheduled check-ins.

## Heartbeat

The heartbeat service periodically reads `HEARTBEAT.md` from SPIFFS and checks for actionable tasks. If uncompleted items are found (anything that isn't an empty line, a header, or a checked `- [x]` box), it sends a prompt to the agent loop so the AI can act on them autonomously.

This turns MimiClaw into a proactive assistant — write tasks to `HEARTBEAT.md` and the bot will pick them up on the next heartbeat cycle (default: every 30 minutes).

## Also Included

- **WebSocket gateway** on port 18789 requires `Authorization: Bearer <device-token>` during the handshake.
- **OTA updates** — flash new firmware over WiFi, no USB needed
- **Dual-core** — network I/O and AI processing run on separate CPU cores
- **HTTP proxy** — CONNECT tunnel support for restricted networks
- **Multi-provider** — Anthropic, OpenAI and Gemini, switchable at runtime
- **Cron scheduler** — the AI can schedule its own recurring and one-shot tasks, persisted across reboots
- **Heartbeat** — periodically checks a task file and prompts the AI to act autonomously
- **Tool use** — ReAct agent loop with provider-specific tool-call translation

## For Developers

Technical details live in the `docs/` folder:

- **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** — system design, module map, task layout, memory budget, protocols, flash partitions
- **[docs/TODO.md](docs/TODO.md)** — feature gap tracker and roadmap
- **[docs/WIFI_ONBOARDING_AP.md](docs/WIFI_ONBOARDING_AP.md)** — how the local `MimiClaw-XXXX` onboarding/admin AP flow works
- **[docs/tool-setup/](docs/tool-setup/README.md)** — configuration guides for external service integrations (Tavily, etc.)

## Contributing

Please read **[CONTRIBUTING.md](CONTRIBUTING.md)** before opening issues or pull requests.

## Contributors

Thanks to everyone who has contributed to MimiClaw.

<a href="https://github.com/memovai/mimiclaw/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=memovai/mimiclaw" alt="MimiClaw contributors" />
</a>

## License

MIT

## Acknowledgments

Inspired by [OpenClaw](https://github.com/openclaw/openclaw) and [Nanobot](https://github.com/HKUDS/nanobot). MimiClaw reimplements the core AI agent architecture for embedded hardware — no Linux, no server, just a $5 chip.

## Star History

<a href="https://www.star-history.com/?repos=memovai%2Fmimiclaw&type=date&legend=top-left">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/image?repos=memovai/mimiclaw&type=date&theme=dark&legend=top-left" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/image?repos=memovai/mimiclaw&type=date&legend=top-left" />
   <img alt="Star History Chart" src="https://api.star-history.com/image?repos=memovai/mimiclaw&type=date&legend=top-left" />
 </picture>
</a>
