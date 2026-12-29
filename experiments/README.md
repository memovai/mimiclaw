# Thesis benchmarks

The [README results](../README.md#benchmarks) follow Ziboyan Wang's *Personal Agents on Resource-Constrained Edge Devices*, final manuscript revision `319aab4`. The archived [τ-bench breakdown](reference/tau-by-domain.csv) gives episode counts, per-trial success and all-trial consistency by domain. For the matched data and memory studies, the audit summaries and source hashes are in [data-mechanism.json](reference/data-mechanism.json) and [memory-mechanism.json](reference/memory-mechanism.json).

| Chapter | Implementation integrated here | Measurement boundary |
|---|---|---|
| 3, system | Streaming CSV tools, paged reads, resource probes and a WebSocket episode bridge | Full τ-bench keeps the policy on the board and the simulated environment on the host. The measured setup overhead was about 0.6 s per model call. The benchmark opens a fresh connection per action; ordinary chat can reuse a direct connection within a turn. |
| 4, memory | Profile store, event log, budgeted prompt rendering, experiment selectors | The 144-question comparison replays reconstructed historical stores. It measures selection given those stores, separately from ingestion. |
| 5, plans | Ordered tool calls with optional postconditions and a bounded step count | The [frozen task split](reference/ch5-pinch-split.json) separates development from held-out tasks. The batching-only arm provides a separate comparison for the prompt change. |
| 6, skills | Restricted Lua runtime, bounded storage operations and packaged libraries | The 20/24 result counts verifier successes on eight admitted tasks. A separate [matched-interface study](reference/skills-interface-mechanism.json) checks supplied methods against independent constraints. |

The integration combines the SpecClaw guarded-plan line (`a2a4c1d`), the tier-B libraries (`0e09883`), the episode bridge (`500bbe8`), agent-loop optimizations (`01aba55`) and the thesis worktree changes for memory selection, coverage, resource measurements and Lua deadlines. The thesis measured several firmware configurations.

## Firmware

Run `bash test/host/run_tests.sh` from the repository root for the offline memory tests. Existing ESP-IDF configurations keep their saved settings when defaults change. For upgrades, check that `CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=8192` in the active sdkconfig. To build a dedicated experiment image in an activated ESP-IDF 5.5.2 environment:

```sh
IDF_TARGET=esp32s3 idf.py -B build/bench -D SDKCONFIG=build/bench/sdkconfig \
  -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.benchmark' build
```

Use a dedicated board with its own SPIFFS image. The benchmark preset uses 128-byte SPIFFS object names, and the normal preset retains 64-byte names for compatibility. Changing that setting changes the on-flash format. The runners stage files, clear experimental state and change provider settings on the selected board. Benchmark mode enables the episode bridge, memory measurement commands and resource sampling, and suspends Telegram, Feishu, cron and heartbeat while collecting measurements.

## Running trials

Run the commands below from the repository root. Generating the τ-bench schedule uses only the Python standard library. Live trials need the original τ-bench checkout at `59a200c` installed in the Python environment, its dependencies, `httpx`, `pyserial` and `GOOGLE_API_KEY`. Set `MIMI_PORT_A` to the serial device for board A. The host must be able to reach the board's WebSocket port. For device runs,
use the serial `pair` command and set `MIMI_DEVICE_TOKEN` privately in the
runner environment to the current boot's device token. After a reboot, obtain
a fresh token and restart the runner. Use a trusted network, since the
[WebSocket transport](../docs/ARCHITECTURE.md#websocket-protocol) is unencrypted.

```sh
python3 experiments/tau-full/tau_run.py --make-schedule
python3 experiments/tau-full/tau_run.py --config device --board A --smoke
python3 experiments/tau-full/tau_run.py --config laptop --smoke
```

Omit `--smoke` to run all 495 episodes for one host. After both full runs, `python3 experiments/tau-full/tau_full_analysis.py` analyzes the recorded trajectories under `experiments/tau-full/results/`. Smoke runs write to a separate directory.

For SkillsBench, set `SKILLSBENCH_DIR` to the benchmark checkout, `MIMI_PORT` to the test board and the provider key for the selected model. Install the task's verifier dependencies in the host Python environment. `python3 experiments/scripts/skillsbench_run.py list` lists supported adaptations. For guarded plans, set `PINCHBENCH_DIR` to the PinchBench checkout and supply both the agent and grader keys. The runner and analysis options are in [pinch_spec_run.py](scripts/pinch_spec_run.py) and [pinch_spec_report.py](scripts/pinch_spec_report.py).
