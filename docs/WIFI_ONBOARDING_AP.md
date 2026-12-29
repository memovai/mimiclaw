# Wi-Fi AP Onboarding Guide

This guide documents the Wi-Fi onboarding flow for firmware builds that include the MimiClaw onboarding portal.

## What It Does

When onboarding is enabled, MimiClaw can expose a local Wi-Fi access point such as `MimiClaw-XXXX` and serve a configuration page at `http://192.168.4.1`.

Typical uses:

- first-time Wi-Fi setup without editing firmware
- updating saved Wi-Fi, model, proxy, or bot credentials later

## Router startup and outages

Only a board with no configured SSID enters captive setup automatically.
A configured board waits for its first IP address, logging a warning after
30 seconds. It keeps retrying with a 1, 2, 4, 8, 16, then 30 second delay
until connected. The same recovery applies after disconnection. The console
and approved offline jobs remain available while the router boots.
Network services start once after the first IP address.

For a changed SSID or invalid password, use the trusted serial console:

```text
set_wifi "New network" "New password"
restart
```

Test recovery by starting the board with its configured router off. Start the
router two minutes later and check that the board acquires an address without
manual setup. Repeat after initial connection and verify services are not started twice.


## First-time setup

1. Boot a board without a configured SSID. On a private USB serial console, run `pair`.
2. Join `MimiClaw-XXXX` using the **Setup WiFi password** (WPA2).
3. Open `http://192.168.4.1/` and enter the separate **Device token**. Choose **Unlock settings**.
4. Select your network, enter its password and add any model or bot credentials.
5. Choose **Save & Restart**. Check the new address with `wifi_status` over USB.

The password and token change on every reboot. Keep the output of `pair` out of
logs, issue reports and chat. Use `doctor` to inspect connectivity, clock and
the last model result locally.

## Updating settings later

Once connected, the board serves settings at `http://BOARD_IP/` on the LAN
without a separate setup hotspot. Run `pair` again to unlock the page.
Use a trusted isolated network. HTTP and WebSocket traffic is unencrypted.
The HTML shell and read-only activity view are public. The `/config`, `/scan`
and `/save` endpoints and WebSocket handshake require the header
`Authorization: Bearer <device-token>`.

For [model setup](MODEL_SETUP.md), check the OpenAI destination before
entering the key. Leave the gateway URL blank to keep it or explicitly
clear it to restore OpenAI. When submitting a new `oai_url` via JSON,
include `"provider":"openai"` in the same update.

The page prefills public fields. The Wi-Fi password, model API key, bot token,
Feishu app secret and both search keys are write-only. Leave them blank to
preserve existing settings. When switching Wi-Fi networks, provide the new
password or explicitly clear the old password for an open network.

## Config Priority

The onboarding page follows the same config priority as the firmware:

1. saved NVS values
2. build-time defaults from `main/mimi_secrets.h`

That means:

- if a field exists in NVS, it overrides the build-time default
- if you clear a saved field and reboot, the device falls back to `main/mimi_secrets.h`
- if both NVS and build-time values are empty, the field stays empty

## Clearing Saved Values

Select **Clear saved value** below a credential to remove its NVS override.
For other fields, delete a previously populated value. Save and restart.
A compiled-in default may still apply. For JSON clients, omitted fields and
empty strings preserve settings. Send JSON `null` to reset a field.
Save requests must contain at least one change. Invalid fields are rejected
before writes. If storage fails, some fields may have changed. Recheck
settings and retry before restarting.

To reset connection settings from a private serial terminal, use:

```text
mimi> config_reset
```

This leaves compiled defaults, Telegram ownership and offline jobs intact.

## Troubleshooting

- **No hotspot** — Check `wifi_status`. A configured SSID triggers retries even when the router is offline. Use the serial recovery steps above.
- **Unlock failed** — Check the board address, reload the page and use the current device token from `pair`.
- **Unexpected model or provider** — Clear the saved override and restart to use the compiled default.
