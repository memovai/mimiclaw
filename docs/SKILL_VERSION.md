# Local Lua checkpoints

On standard firmware, use a trusted serial console. Stop scheduled work and
wait for the skill and any file edits to finish before changing a script.

```text
skill_version save led-blink
skill_version status led-blink
```

Edit the skill separately. To put the saved script back, run
`skill_version restore led-blink`. This replaces the current script,
including any edits since the checkpoint. It also works when the current
script is missing. Restore keeps the saved checkpoint. Save again to
replace it.

- Each skill has one checkpoint of `/spiffs/skills/<skill>/scripts/main.lua`.
  Names accept 1–35 ASCII letters, digits, underscores and hyphens. The source
  must be 1–16384 bytes. Other files, including SKILL.md and lib.lua, stay unchanged.
- Before restoring, use `offline stop` and verify `saved=none` in `offline status`.
  Restoring previously approved bytes can make a saved job eligible to run
  on the next boot. See [offline restart](OFFLINE_SKILLS.md).
- These commands copy bytes. They do not validate Lua, run it, enable tools,
  change schedules or update an already running snapshot. Review restored
  code before using the skill.
- The reserved `/spiffs/.sv-<skill>.*` files share the same storage as
  the scripts. They provide local recovery from edits. They are visible
  to file tools and a full flash replaces them. Keep a separate
  [backup](FLASH_UPGRADE.md).
- The command stages and reads back a temporary copy before moving the
  destination. Allow an extra script's worth of free space. SPIFFS requires
  two renames. If interrupted between them, the old file can remain under
  a reserved name. The next save or restore attempts recovery first.
  Status only inspects the checkpoint file. Do not run concurrent writers.

Run `bash test/host/run_skill_version.sh` for the host regression tests.
