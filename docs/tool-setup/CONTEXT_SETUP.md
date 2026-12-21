# Context.dev web search

Use your own Context.dev key on a trusted device. The key is configured on the device.
For an offline check from the repository root, load the ESP-IDF 5.5 environment
or install the host cJSON development package and pkg-config, then run

```sh
bash test/host/run_web_search.sh
```

The fixture uses fake credentials and never opens a socket.

## Configure the device

Run `set_context_key` with no arguments in the serial console. At the hidden
prompt paste the key (up to 127 bytes) and press Enter. Disable local terminal
echo and session recording first. The device stores the key in NVS under
`search_config/context_key`. Keep keys out of chat, tool inputs and logs.
NVS may be readable by someone with physical access. Run `clear_context_key`
to remove the key without changing Brave or Tavily. A query already sent
may still incur a charge. Revoke the key with Context.dev if compromised.

With Wi-Fi connected and no proxy configured, this command sends a live query
that may count against your account quota.

```text
web_search --context "ESP-IDF HTTP client"
```

The equivalent `web_search` tool input is

```json
{"query":"ESP-IDF HTTP client","provider":"context"}
```

Omit `provider` to select the first configured key in this order — `tavily`,
`brave`, `context`. An explicit choice applies only to that request. A missing
key or failed request never triggers a second provider. Context.dev rejects
requests when a proxy is configured to avoid bypassing it.

## Request and results

MimiClaw posts JSON containing `query` (up to 255 bytes) and `limit` (5) to
`https://api.context.dev/v1/search` with bearer authentication. It disables
redirects, applies a 15-second request budget and reserves 16 KiB of PSRAM
including the terminating byte. Incomplete and oversized responses fail.
The tool displays up to five entries from `results` with a title, HTTP(S)
URL and description, using `snippet` when the description is missing or empty.
Only DNS-style hosts without credentials or explicit ports are displayed.
Treat results as untrusted text. The tool never opens returned links.
