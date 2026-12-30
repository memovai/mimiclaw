# Heuge on MimiClaw and through a local gateway

| Path | Where inference runs | Model account needed |
|---|---|---|
| Device model API + tools | ESP32 executes Heuge, configured provider handles chat | Provider dependent |
| Paired device HTTP | ESP32, no chat request | No |
| Desktop HTTP | Local C/Lua runner, or a USB board with `--usb PORT` | No |
| Desktop chat bridge | CLI or local model proposes a call, MimiClaw executes it | Backend dependent |

## 1. Keep the existing model connection

Standard firmware advertises `heuge_observe`, `heuge_build`, `heuge_fit` and `heuge_run` to the existing
[model adapter](MODEL_SETUP.md) when `lua_tools on` is active. Use any configured
Anthropic, Gemini or OpenAI-compatible model that supports function calls.
No desktop bridge is needed. The benchmark tool list remains unchanged.

Try this with synthetic examples in chat.

> Fit a threshold with heuge_fit using train=0000ff01 and valid=1200ee01.
> Then use heuge_run on reading c8 with the fitted parameters. What class is it?

The expected parameters are 8000. The combined input 8000c8 predicts 1.
The threshold is 128 and the reading is 200. This example checks plumbing,
not generalization. A provider decides whether to call tools. Chat sends
context and tool results to the selected provider. For deterministic use or
private samples, use the direct endpoints instead.

## 2. Call the board without a language model

On a connected standard board run `lua_tools on`, `wifi_status` and `pair` on
a private USB console. Set BASE to http://BOARD_IP and TOKEN to the device
token in a private shell. The token changes at reboot. This is the existing
plaintext admin server, only for a trusted isolated LAN. Do not expose it
to the internet. No cloud key, gateway or external connection is required.
The routes are absent from the captive setup hotspot and benchmark image.

```sh
curl -fsS "$BASE/v1/heuge/fit" -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' -d '{"train":"0000ff01","valid":"1200ee01"}'
curl -fsS "$BASE/v1/heuge/run" -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' -d '{"model":"threshold","input":"8000c8"}'
```

Each training record is one uint8 followed by a label byte (00 or 01), both
hex encoded. Use separate training and validation splits of 2–256 readings
each. The two-byte parameter string is returned to the caller. Nothing is
persisted or actuated. To recognize a digit send model `mnist` and 784
row-major hex pixels. See [input formats](../heuge/README.md). These endpoints
accept only bundled models. There is no HTTP package upload or code execution.

### Learn from confirmed observations

```sh
curl -fsS "$BASE/v1/heuge/observe" -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' -d '{"task":"light","sample":"8d01"}'
```

Each successful call appends one confirmed event. Use a stable task ID.
See [chronological discovery](../heuge/README.md#discover-rules-from-confirmed-events)
for the evidence required before local review. Use direct calls for private
events. Models can see data included in chat.

### Request a rule comparison

```sh
curl -fsS "$BASE/v1/heuge/build" -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' -d '{"train":"00008001ff00","valid":"10007001ef00"}'
```

The equivalent chat request is “Use heuge_build with train=00008001ff00
and valid=10007001ef00. Compare both rules and report the pending params.”
Expect interval `40c000`. Test it with `/v1/heuge/run` using
`{"model":"interval","input":"40c00080"}`. After [local approval](../heuge/README.md#search-and-approve-a-sensor-rule)
use `{"model":"active","input":"80"}`. There is no remote approval route.
Use the board endpoint alongside a USB console for deployment. Desktop
HTTP proposals belong to the running process and expire when it exits.

## 3. Run a desktop gateway

Run from the repository root with Python 3.10+ and a C compiler. On Linux
install OpenSSL development headers or export ESP-IDF 5.5.2. A separate
gateway token is required, including on loopback. Keep it distinct from the
device token and any provider credentials.

```sh
bash heuge/build.sh
export MIMI_GATEWAY_TOKEN="$(python3 -c 'import secrets; print(secrets.token_urlsafe(32))')"
python3 experiments/heuge/gateway.py
```

The default is offline on 127.0.0.1:8787. Reuse the curl examples with
`BASE=http://127.0.0.1:8787` and `TOKEN=$MIMI_GATEWAY_TOKEN`. The desktop
server also accepts POST /v1/heuge/list with an empty JSON object. Optionally
install pyserial and add `--usb PORT` to use the board for these direct
requests. Leave the serial monitor closed. Restart the gateway after a USB
disconnect. It processes one request at a time.

## 4. Enable an optional chat backend

Choose one command instead of the offline server. The client requests only
the alias. Backend selection and any model override are set by the operator.

| Command | Chat model alias | Requirements |
|---|---|---|
| `python3 experiments/heuge/gateway.py --backend codex` | codex-local | Signed-in Codex CLI with the exec flags used in gateway.py. Tested with 0.180.0. |
| `python3 experiments/heuge/gateway.py --backend claude` | claude-local | Claude Code with bare mode, structured outputs and its own credentials |
| `python3 experiments/heuge/gateway.py --backend ollama --model MODEL` | ollama-local | Local daemon at 127.0.0.1:11434 and a model supporting structured output |

Codex and Claude can send the supplied chat to their provider and consume
account usage. Running their CLI on a laptop does not make inference offline.
The daemon path uses a local HTTP connection. Use a locally installed model
for offline operation. The provider never receives the gateway bearer header.
Keep the listener private and use a dedicated low-privilege account.

The bridge implements non-streaming POST /v1/chat/completions. Its allowed
actions are text replies and the Heuge functions offered by the caller.
It returns a tool request, never automatically dispatches it to the board.
The incoming chat body is limited to 256 KiB, with a 90-second backend timeout.
The adapter does not forward arbitrary device tools, sampling parameters,
streaming, or per-request model overrides. Other device tools remain available
through the native provider path.

For a live synthetic test, run the Codex gateway in the background, then
run this in a shell with the same gateway token. This makes three CLI calls.

```sh
python3 experiments/heuge/demo_gateway.py codex-local
```

The demo acts as the tool caller using the gateway's direct endpoints.
It checks the exact sample inputs before execution. For a network-free test
use `bash test/host/run_heuge.sh` and, with IDF_PATH set, `bash test/host/run_model.sh`.

### Connect an ESP32 to the desktop chat bridge

Use a private interface and a TLS certificate chain trusted by the board,
with a matching DNS name that resolves on the LAN. A non-loopback bind
requires both certificate and key. Another option is a trusted HTTPS reverse
proxy forwarding to loopback. Do not disable certificate checks.

```sh
python3 experiments/heuge/gateway.py --backend codex --bind 192.168.1.50 \
  --port 8787 --cert fullchain.pem --key privkey.pem
```

On the board's private serial console choose the destination first. The
device has one key slot, so entering a gateway token replaces the saved
provider key. Keep the original key available for switching back.

```text
model_use openai codex-local https://gateway.example.com:8787/v1
set_api_key <gateway-token>
llm_info
lua_tools on
```

The board executes tool calls locally. The computer does not need the board's
USB connection or pairing token to handle chat. Use `model_use openai <id>`
to return to the official OpenAI endpoint, then re-enter its key.
