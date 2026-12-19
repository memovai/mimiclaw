# GPIO Control

Read, set, or confirm a GPIO pin in one script: read the pin, optionally set
it, read it back, and report whether the readback matches.

## Script
- entry: scripts/main.lua
- args: {"pin": {"type": "integer", "required": true},
         "set": {"type": "integer", "description": "1 or 0 to drive the pin; omit to only read"},
         "confirm": {"type": "boolean", "default": true}}
- run with: lua_run_script path=/spiffs/skills/gpio-control/scripts/main.lua args={"pin":5,"set":1}
- returns: {pin, before, set, after, confirmed}. A pin outside the firmware
  allowlist makes the script fail with a policy error; suggest an allowed pin.

## When to use
Turning LEDs or relays on or off, checking a switch or sensor, confirming a
digital output took effect.

## Origin
packaged

## MimiHome
Use only rgb_set_color for the lamp (orange, biru, merah, mati, auto).
Use home_control with status, fan_on, fan_off, fan_auto for the fan.
Never access raw pins. Report errors and distinguish requested state from feedback.
