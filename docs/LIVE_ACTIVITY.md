# Live activity

Open `http://BOARD_IP:18789/live` on a trusted local network. Replace BOARD_IP with the address printed by the board. This page runs from firmware and needs no SPIFFS update or internet connection.

The normal firmware exposes a read-only, unauthenticated snapshot at `/live.json` on the existing WebSocket server. Anyone with network access can see timing and usage counts. Keep the service on a trusted network. Neither endpoint includes prompts, replies, identifiers, tool arguments or credentials. The benchmark build omits both routes.

- Turns count dequeued agent messages. Model calls include retries. Tool calls count top-level dispatch attempts, including failures. Totals reset on reboot.
- Local automation shows the [offline worker](OFFLINE_SKILLS.md) state and successful runs since its last start. No script name or content is exposed. These runs do not count as agent turns.
- The stage is a sample. Short transitions can occur between polls. A reply stage does not imply delivery.
- The chart shows free byte-addressable internal heap, scaled to the highest of the last 60 browser samples. PSRAM is shown separately. The browser retries after connection loss, retaining the most recent readings.
- Each open page shares server socket capacity with WebSocket clients. Close idle pages if connection slots run out.

For a smoke test, send a normal message, then ask for the time. Verify that turns and model calls increase, and that tool calls increase if the agent dispatches a tool. Disconnect the board and check that the status goes offline, then reconnect and check that the page resumes.
