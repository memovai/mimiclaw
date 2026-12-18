# Preserve MimiClaw data during upgrades

Use a full flash for a blank board. Both `idf.py flash` and the merged release image replace the entire SPIFFS partition. It holds memory, conversations, custom skills, schedules and bundled assets.

## Back up first

Close the serial monitor, activate ESP-IDF 5.5 and use a new directory outside the repository. Replace PORT with the serial device. The tool reads the board's partition table and checks the size against the shipped 16 MiB layout. Connecting over USB can restart the board.

```bash
python scripts/backup_spiffs.py PORT "$HOME/mimi-backup-01"
(cd "$HOME/mimi-backup-01" && shasum -a 256 -c SHA256SUMS)
```

Keep the directory private. This raw backup includes personal data. It excludes firmware and all NVS settings, including credentials, the Telegram owner and offline restart approvals. Save the matching firmware version and sdkconfig separately. A checksum detects changes to the file, but does not establish filesystem health.

Before replacing or restoring scripts, run `offline stop` and verify `saved=none` with `offline status`. An existing NVS approval can match a restored script. After upgrading, check `tg_owner status` before enabling Telegram. A full NVS erase removes owner restrictions. If NVS fails to initialize, startup stops without erasing it. Preserve the partition and check that the firmware and partition layout match before attempting recovery.

## Update a compatible board

For a board booting from the first app slot (`ota_0`) with unchanged partition layout and SPIFFS settings, run `idf.py -p PORT app-flash`. This leaves bundled skills and other files at their existing versions. The command writes the first app slot even if the device currently boots from another slot. Check the boot log before use. For OTA-managed boards, use the configured application OTA flow.

The default and benchmark builds use different SPIFFS object name lengths (64 and 128). Use separate boards or back up before switching and install the matching full image. If mounting fails, startup stops to protect the partition. Check the firmware variant and back up the partition before attempting recovery.

## Restore only when needed

Restoring **erases the current SPIFFS contents**. Save a separate copy of the current partition first. Use the original board, matching partition layout and compatible firmware. Verify the checksum before writing. On Linux, `sha256sum -c SHA256SUMS` also works.

```bash
cd "$HOME/mimi-backup-01" &&
shasum -a 256 -c SHA256SUMS &&
python "$IDF_PATH/components/partition_table/parttool.py" --port PORT write_partition --partition-name spiffs --input spiffs.bin
```

Restart and check the serial log for a successful mount. Confirm a known session and scheduled task are present.
