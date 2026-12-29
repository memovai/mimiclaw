# Clock and scheduling

The standard firmware starts ESP-IDF SNTP against `pool.ntp.org` after the first Wi-Fi connection. DNS and UDP access may be required. Startup never waits for the server. Benchmark firmware skips SNTP. Both variants initialize the existing POSIX `MIMI_TIMEZONE` setting at boot.

- `get_current_time` formats local time from the system clock. If the date is outside 2024–2099, the existing Telegram HTTP Date lookup acts as a fallback. Plausibility does not prove freshness or successful synchronization.
- One-shot jobs use Unix timestamps. New one-shots require a plausible clock. Pending one-shots remain queued while the clock is invalid, then fire on the first due cron poll. An overdue enabled one-shot can therefore run late.
- Recurring jobs use elapsed time within a boot. Wall-clock corrections change the displayed next epoch without moving the interval deadline. A zero epoch means the clock is pending. On reboot, the first plausible clock reconciles a persisted next epoch, with at most one interval of waiting. If synchronization never arrives, the job still runs after one interval from cron service startup. Missed intervals are coalesced.
- Cron polls once a minute and delivers work through the agent queue. It starts after Wi-Fi connects. For independent local execution use [offline skills](OFFLINE_SKILLS.md).

Run `bash test/host/run_delivery.sh` with ESP-IDF active for clock jump, boot restore, unsynchronized scheduling and queue retry checks. On a development board, cold boot with UDP blocked, confirm pending absolute jobs are held, then allow SNTP or call `get_current_time`. Check that overdue jobs run only once after successful enqueue.
