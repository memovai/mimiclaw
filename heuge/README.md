# Heuge

Heuge is MimiClaw's offline model runtime. Each model is a reviewed Lua program
and a versioned manifest. Firmware and the host harness compile the same model
sources and run the same C entry point with the repository's Lua 5.4.8.
MNIST is the first example. Training, drawing and dataset scoring live under
[models/mnist](models/mnist) and are optional.

## Discover rules from confirmed events

Try the synthetic history locally. No board, model account or network is needed.

```sh
bash heuge/build.sh
python3 experiments/heuge/discover.py experiments/heuge/example-history.csv
```

The CSV header is `seq,task,reading,label`. Use increasing integer sequence
numbers per task, decimal uint8 readings and confirmed labels 0 or 1. Give
each sensor and label meaning a separate stable task name, up to 16 lowercase
ASCII letters, digits, underscores or hyphens, starting with a letter.
Replay at most four tasks per file. Preserve chronological order.

The host freezes the first successful proposal per task and uses the bundled
Lua model to check every later event. The example's `light` passes all eight
later checks. The `drift` task fails all eight despite passing initial checks.
A review recommendation requires at least two later events per class and
75% correct in each class. These are screening defaults for small samples.
The command has no board access, leaves no pending state and prints aggregate
evidence. The nested proposal captures the simulated pending result.

### Collect on the device

Enable Lua tools. Send each confirmed event once, using any one interface.

- Use `heuge observe light 8d01` on USB for reading 141 with label 1.
- Call `local ok, json = heuge.observe("light", "8d01")` from a Lua skill.
- Send `{"op":"observe","task":"light","sample":"8d01"}` to the JSONL harness.
- Call `heuge_observe` through the model or POST the same task and sample
  fields to the [paired API](../docs/HEUGE_GATEWAY.md).

Only log a known outcome. Predictions, GPIO reads without labels and chat
history are never harvested automatically. Live events lack sequence numbers,
so retransmitting a successful request counts twice. On `review_pending` or
`busy` the event was not accepted. Retry after resolving the conflict.

| Events per task | Action |
|---|---|
| 1–8 | Collect training data |
| 9–12 | Validate both families and freeze the winner |
| 13–20 | Score the frozen rule on later labels without changing live behavior |

Each stage requires at least two examples of each class. Shadow evaluation
requires 75% correct per class and no loss in balanced accuracy against the
active slot. On failure, the latest eight events become the next training
set. Four new validation events and eight new shadow events are needed.
On success, the device discards that stream and requests review. Check
`heuge status` and supply a fresh private holdout as described below.
There is one global active slot and one pending slot across tasks. Approval
affects every skill calling `active`. Check that the task matches those skills.

Run `heuge history` on USB to see counts and phases. Clear a stream with
`heuge forget light`. Reject an existing proposal separately. Four streams
fit in RAM. No observations are evicted to make room for a fifth task.
A restart clears streams and pending proposals. Approved parameters persist.

## Search and approve a sensor rule

Use one uint8 reading and a binary label per example. Encode both bytes as
hex, for example `8001` for reading 128 with label 1. Supply 2–256 examples
with both classes in each split. Keep the owner's test set out of chat.

Run these synthetic examples on a trusted serial console or in one session
of `build/heuge/host`. Enable Lua tools on the board first.

```
heuge build 00008001ff00 10007001ef00
heuge status
heuge run interval 40c00080
heuge approve 40c000 20009001df00
heuge run active 80
heuge rollback
```

The training search tests midpoints between distinct readings, considering
both label directions for each threshold and bounded interval. It scores
at most 65,280 alternatives, breaking training ties by wider minimum gap.
Validation compares the two finalists by mean per-class accuracy. Each class
must have more than half correct. A tie favors the two-byte threshold.
The three-byte interval stores lower bound (inclusive), upper bound
(exclusive) and inversion flag. Here `40c000` predicts 1 from 64 through 191.
The report gives validation totals in `classes` and correct counts per
finalist in label order [0, 1]. An unavailable finalist gets [0, 0].

A single pending request lives in RAM. Repeat the same build to inspect it
or use `heuge reject 40c000` to clear it. Approval requires the exact displayed
parameters and a separate holdout. It enforces the same majority gate and
rejects a drop in mean per-class accuracy against the active rule. A failed
score discards the candidate. Histogram fingerprints catch identical splits
even after shuffling. They cannot detect partial overlap or prove independence.
The tiny example demonstrates the workflow. Use representative data for deployment.

The board stores the active rule and one prior rule in NVS. Rollback consumes
the prior version or clears the active slot if none exists. The desktop runner
loses all state at exit. Use `heuge.run("active", "80")` in offline Lua after
approval. The trusted local JSONL harness also accepts build, status, approve,
reject and rollback operations. Keep that channel private. HTTP and chat can
propose and predict only. MNIST retains its separate trial workflow.

## Run locally

From the repository root, use Python 3.10+, Bash and a C compiler. Linux hosts need OpenSSL development headers or IDF_PATH set to ESP-IDF 5.5.2. The host
runner and drawing pad use the Python standard library. No account, hardware,
dataset download or Python ML package is needed for inference.

```sh
bash heuge/build.sh
echo '{"op":"list"}' | python3 experiments/heuge/harness.py
python3 heuge/models/mnist/demo.py
```

Open [the drawing pad](http://127.0.0.1:8765/) and draw one digit.
The browser crops the ink, scales the longer side to 20 pixels and centers
the result by intensity. It sends a compact 28×28 image to the loopback
server, which calls the harness. Click clear between digits. Stop with Ctrl+C.

## Use MimiClaw

Build and flash the complete standard or benchmark firmware. On the serial
console run `lua_tools on` if Lua is disabled, then `heuge list`.
Close the monitor before connecting the harness. Install pyserial in your
Python environment. Replace PORT with the board's serial device.

```sh
python3 heuge/models/mnist/demo.py --port PORT
echo '{"op":"list"}' | python3 experiments/heuge/harness.py --port PORT
```

The harness uses the project's `mimi_serial.Device` for USB and accepts one
JSON object per line. Use one client and one outstanding request at a time.
An optional `id` is echoed by the JSONL adapter. A raw console response has
the prefix `HEUGE `. The data format is identical on both backends.

| JSONL request | Console command |
|---|---|
| `{"op":"list"}` | `heuge list` |
| `{"op":"run","model":"NAME","input":"HEX"}` | `heuge run NAME HEX` |

A successful run returns `model`, `version`, `value`, `margin`, `elapsed_us`
and `peak_lua_bytes`. Time includes VM setup, source compilation, inference
and teardown. It excludes the transport. Peak memory counts allocations
requested by the Lua state only. Failures return `error` instead of a prediction.
A transport timeout stops the stream to avoid attributing a stale result to
another input.

Use the same model from an existing Lua skill, including a local offline job
that constructs its own input.

```lua
local digit, gap = heuge.run("mnist", args.pixels)
return {digit = digit, margin = gap}
```

Offline jobs receive empty args. The snippet expects a caller to supply pixels.
The serial and local skill paths require no Wi-Fi or LLM. Data supplied via
chat may still go to the configured provider. A failed Lua call raises an error.
The firmware Lua switch gates both entry points.

## Fit a threshold without a cloud model

The host runner, USB console and Lua skills can fit a binary classifier from
two labeled splits. Each observation is four hex characters, a uint8 reading
followed by label 00 or 01. Provide 2–256 observations per split, including
both classes. Collect independent examples for validation. The runtime cannot
tell whether a reading was collected twice.

```sh
printf '%s\n' '{"op":"fit","train":"0000ff01","valid":"1200ee01"}' \
  '{"op":"run","model":"threshold","input":"8000c8"}' | python3 experiments/heuge/harness.py
```

On USB the equivalent commands are `heuge fit 0000ff01 1200ee01` and
`heuge run threshold 8000c8`. In Lua use the returned parameters directly.

```lua
local params, correct, total = heuge.fit_threshold("0000ff01", "1200ee01")
if not params then return {error=correct} end
local value, gap = heuge.run("threshold", params .. "c8")
return {value=value, gap=gap, correct=correct, total=total}
```

The example returns 8000 (cut 128, normal direction) and predicts 1 for
200. These synthetic samples illustrate the API. The fitter counts each
uint8 value per class and scans cuts in both directions, maximizing balanced
training accuracy. It breaks ties by separation from the nearest training
observation. It rejects training results no better than chance and requires
more than half of each validation class to be correct. A failed fit returns
`nil, reason` in Lua. The caller retains the two parameter bytes. Nothing is
automatically saved, published or wired to an actuator.

## Replay a compact candidate in RAM

With the MNIST archive and Python dependencies described below, run

```sh
python3 experiments/heuge/search_budget.py build/mnist.npz --export build/mnist.hge --replay
python3 heuge/models/mnist/evaluate.py build/mnist.npz --package build/mnist.hge
```

The first command picks the best validation result in the supported format
and checks all 10,000 validation predictions against Lua. The second scores
the frozen candidate on the separate official test split. Add `--port PORT`
to run inference on USB. The search itself runs on the host.

The console accepts one volatile HGE0 candidate via `heuge stage HEX`.
Use `heuge trial mnist HEX` to run it and `heuge discard` to clear it.
JSONL uses `stage` with a `package` hex field, `trial` with the same fields
as `run`, and `discard`. Keep the same host process open across requests.
A failed stage leaves the prior candidate intact. The fixed 982-byte format
contains 900 bytes of signed 4-bit weights, nine signed little-endian Q8
offsets and 64 bytes of metadata and checksum. The checksum detects corruption.
Use only a trusted local connection. No Lua source is accepted. Staging never
changes the bundled model or the predictions of normal skills.

The [host trial](models/mnist/host-trial.json) scored **9,651/10,000**.
It uses the same Lua feature extractor and an extra 918-byte RAM slot.
Package size excludes shared code and the firmware still contains the original
weights. The two training procedures and training set sizes differ.

## Add a model

1. Add `heuge/models/<name>/manifest.json`. Use lowercase identifiers, a
   positive version and a fixed input size of 1–1024 bytes.
2. Add `model.lua` in that directory. Read the global `input` as two hex
   characters per byte. Return a finite numeric prediction and a finite,
   nonnegative score gap. Return zero for the gap if it has no meaning.
3. Bump the version whenever behavior changes. Rebuild the host or firmware
   to update the compiled registry. Run `bash test/host/run_heuge.sh` and
   add a model-specific evaluation before shipping.

A test-only scalar example takes a single byte. The regression suite also
exercises model discovery, malformed input, isolation and failure recovery.

```json
{"version":1,"input_bytes":1,"encoding":"uint8","output":"scalar"}
```

```lua
return tonumber(input, 16) * 2, 0
```

The packer supports up to 16 models and 32 KiB of Lua source each. Each call
gets a fresh VM with a 128 KiB allocation cap and a 500,000-instruction hook.
It has restricted base, math and string functions and no tool bridge, GPIO,
filesystem, imports or network access. Only trusted, build-time models are
supported. The instruction hook cannot bound time inside C library calls.
Only fixed-format data can be staged over the local console. Recheck saved offline
jobs after firmware upgrades because their script digest does not pin the
firmware's models.

## Reproduce the MNIST measurement

Download the canonical Keras MNIST archive outside the source tree. Install
NumPy for evaluation and SciPy only for retraining. The evaluator verifies
the archive digest. The checked-in model was fitted using NumPy 2.6.0 and
SciPy 1.18.1 on the 60,000 training images. Retraining rewrites the parameter
block in model.lua. Numerical libraries may produce different weights.

```sh
mkdir -p build
curl -fL https://storage.googleapis.com/tensorflow/tf-keras-datasets/mnist.npz -o build/mnist.npz
# Optional retraining before building the runner
# python3 heuge/models/mnist/train.py build/mnist.npz
bash heuge/build.sh
python3 heuge/models/mnist/evaluate.py build/mnist.npz
# For a short USB smoke test
# python3 heuge/models/mnist/evaluate.py build/mnist.npz --port PORT --limit 20
```

MNIST v1 consumes 392 bytes as 784 grayscale nibbles in row-major order.
Use bright ink on black and take the high nibble of each 8-bit pixel.
The model computes signed gradient votes in 5×5 cells with eight orientations,
normalizes 200 features and scores ten linear classifiers. The 2,000 quantized
coefficients occupy 2,000 printable bytes, plus ten biases and Lua code.
The score gap is the difference between the two highest scores. It is not a
probability. Flat images are rejected. Other out-of-distribution inputs can
still produce a digit.

The [host result](models/mnist/host-result.json) records **9,882/10,000**
correct on the untouched test split, including a confusion matrix with true
labels as rows. The 4,596-byte source size excludes the runtime. Latency and
heap measurements are from an arm64 macOS host. USB hardware measurements
and accuracy on freehand drawings remain unverified.

See the [autonomous model building proposal](../docs/design/heuge-build.md) for the host parameter search experiment and planned deployment protocol.

The [Heuge HTTP and chat guide](../docs/HEUGE_GATEWAY.md) covers direct
board inference, the optional desktop bridge and a live Codex example.
