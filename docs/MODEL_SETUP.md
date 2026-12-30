# Connect a model

Use a private USB terminal or the paired settings page on a trusted network.
Serial input can be echoed. Keep keys out of chat, captured logs and URLs.
The portal uses plain HTTP. Use USB for sensitive configurations.

## USB

Choose the provider and model first. Enter a real key only on the device.
The model ID below is an example. Use one available on your account.

```text
model_use openai gpt-6.3-astra
set_api_key <key>
llm_info
doctor
```

These commands do not make a billable test call. Settings persist in NVS and
apply to subsequent requests. Wait until the agent is idle before changing
models. If a write fails, check the settings before retrying because a
multi-field update can be partially saved.

| Command | Destination |
|---|---|
| `model_use openai <id>` | Official OpenAI Chat Completions. Clears any custom URL override by writing the default URL. |
| `model_use openai <id> https://gateway.example:8443/v1` | OpenAI-compatible Chat Completions endpoint |
| `model_use anthropic <id>` | Anthropic Messages |
| `model_use gemini <id>` | Gemini's OpenAI-compatible endpoint |
| `set_model <id>` | Keep current provider and endpoint |
| `set_model_provider <provider>` | Legacy command, retains the stored OpenAI endpoint |
| `set_openai_url <https-url>` | Legacy command, changes only the OpenAI endpoint |

A bare HTTPS origin gets `/v1/chat/completions`. A path ending in `/v1`
gets `/chat/completions`. Otherwise use the **complete** path. Trailing
slashes are removed. Hostnames and IPv4 with optional ports are supported.
Use a trusted TLS certificate. HTTP, inline credentials, queries, fragments,
redirects and IPv6 literals are unsupported. A compatible server must accept
tool calls and `max_completion_tokens`. This adapter does not speak the
Responses API or a native Ollama protocol.

## Keys and destination changes

There is one saved key slot. A new key replaces it. The slot is bound to
the provider and, for OpenAI, the complete normalized endpoint. A change of
model ID alone retains the key. Changing destinations leaves the old key
inactive until returning to that destination or replacing it. An existing
legacy NVS key is associated with its current destination on the first
route change. A compiled key only applies to the compiled provider and
its default endpoint. Use `llm_info` to check the host and active key state.
The model request client refuses automatic redirects.

## Paired settings page

Select the provider, enter a model ID and check the destination before
entering a key. For OpenAI-compatible gateways enter the HTTPS address.
Leaving the address blank preserves the saved endpoint. Clear the saved
URL to return to api.openai.com. The page shows only the configured
OpenAI host and optional port. Saving the page restarts the board.

## Local simulation

With ESP-IDF 5.5.2 exported, run `bash test/host/run_model.sh`. It compiles
the firmware's request conversion and response parsing code, the real
Heuge fitter and configuration handlers. HTTP responses, NVS and the clock
are simulated. It sends no requests and does not use any model credentials.
The fixture checks the two-turn tool exchange, provider changes, proxy routing,
credential isolation, failed updates and HTTP 401 classification.

With Lua enabled on standard firmware, the agent can call `heuge_fit` to
fit a uint8 threshold from supplied training and validation labels. This
tool returns parameters and validation counts. It never activates hardware.
Data included in chat or tool results may be sent to the selected model.
For private data use the [local Heuge harness](../heuge/README.md) directly.

For automatic selection, `heuge_build` compares threshold and interval rules
and submits one proposal for local review. Only the owner console can approve it.
The companion tool `heuge_run` performs local inference with bundled models.
See [Heuge gateway and direct device API](HEUGE_GATEWAY.md) for using these
tools through native providers, Codex, Claude Code, Ollama or offline HTTP.
