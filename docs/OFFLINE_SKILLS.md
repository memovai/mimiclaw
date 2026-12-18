# Run a local skill on an interval

Use the serial console on the standard firmware. The worker runs independently of Wi-Fi, the model and the agent queue. It is disabled at boot and unavailable in benchmark firmware.

Review the script on the board before starting it. For example, the bundled `led-blink` script drives GPIO 38 by default. Only use this example if that pin is allowed and connected to a suitable LED circuit on your board.

```text
lua_tools on
offline start led-blink 60
offline status
offline stop
```

The first run starts immediately. The worker waits 60 seconds after each successful completion. Status shows the worker state and successful run count. A script error ends the job. Stop lets a running invocation finish. Disabling Lua prevents new runs while disabled. Use `offline stop` before editing a job. Only one job can run at a time, and reboot clears it.

The command accepts a skill directory name containing ASCII letters, digits, hyphens or underscores and an interval of 10–86400 seconds. It snapshots up to 16 KiB of `/spiffs/skills/<name>/scripts/main.lua` into RAM. Start again to pick up changes. Each invocation uses a fresh sandbox with an empty args table, the normal Lua deadline and the existing GPIO policy. The tool bridge, file storage and skill imports are unavailable. Scripts should use defaults and leave outputs in a safe state. GPIO changes are not undone on failure. Avoid competing controllers on the same pins.

Run the scheduler and Lua host regression with `bash test/host/run_offline.sh` after activating ESP-IDF.
