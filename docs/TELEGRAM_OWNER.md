# Restrict incoming Telegram messages

Use the trusted USB serial console. Set the filter before enabling the bot or connecting to Wi-Fi. Use your own numeric Telegram user ID, not a username, bot ID or group ID. Replace the example value.

```text
tg_owner set 5000000000
tg_owner status
```

The setting applies to the next inbound updates and persists in the dedicated mimi_tg_owner NVS namespace across reboots, config_reset and bot token changes. The ID must be a positive decimal integer up to 9007199254740991, the safe integer limit for the JSON parser. A successful set accepts only private messages whose sender ID and chat ID both match. Groups are ignored even when the owner mentions the bot. Ignored updates are acknowledged. An accepted update that cannot enter the queue stays pending.

Run `tg_owner clear` to restore the original unfiltered owner policy, including the usual group mention rules. New boards and boards with fully erased NVS have no owner restriction. A storage read or write error blocks Telegram intake until a successful reconfiguration or reload. Verify the setting after recovery, NVS resets or firmware changes.

This controls Telegram input only. It does not remove previously queued work or existing memories, restrict outgoing messages or scheduled tasks, or protect Feishu, WebSocket, the dashboard or the serial port. Keep other interfaces within a trusted environment.

For a smoke test, send a private message from your account and a second account, then mention the bot in a group. Only the first private message should reach the agent. Reboot and repeat. The host regression runs with `bash test/host/run_delivery.sh` in an activated ESP-IDF environment.
