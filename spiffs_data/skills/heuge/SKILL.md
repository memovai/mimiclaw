# Heuge

Run a firmware-bundled offline numeric model from a Lua skill.

Use the global function `local value, margin = heuge.run(model, hex)` inside
a Lua script. No imports, weights or network calls are required. Inputs must
already be encoded. Never invent pixels from a description. For private
inputs use the local USB harness instead of sending them through chat.

For `mnist`, pass 784 hex characters in row-major order for a centered 28×28
digit, black background (0) and bright strokes (f). The result is a digit
from 0 to 9 and the gap between the two highest scores. This gap is not a
probability. A blank image raises an error.

    local value, margin = heuge.run("mnist", args.pixels)
    return {digit=value, margin=margin}

Use the serial console command `heuge list` for installed models and versions.

For a binary sensor classifier, call `heuge.fit_threshold(train, valid)`
locally on two independent labeled splits. Each sample is two hex digits
for a uint8 reading and 00 or 01 for its label. Require both classes per
split. Never invent labels or silently reuse training data for validation.

    local params, correct, total = heuge.fit_threshold(args.train, args.valid)
    if not params then return {error=correct} end
    local value, gap = heuge.run("threshold", params .. args.reading)
    return {params=params, correct=correct, total=total, value=value, margin=gap}

Parameters are returned to the caller. Fitting does not install a model.

On standard firmware, prefer the direct tools heuge_fit and heuge_run
when available. Pass the returned params concatenated with a two-digit
reading as the threshold input. Do not invent labels or readings.

For automatic sensor rule selection, use heuge_build with the supplied
train and valid splits. Report model, params and per-class validation
counts. Pending requires owner review. Keep holdout samples on the trusted
console. Never claim deployment from a build result. Preview via heuge_run
with the returned model and params followed by the reading. After approval
use heuge.run("active", args.reading) with just the two hex digits.

Only when the owner asks to learn from confirmed observations, call
heuge_observe once per new labeled event. Use one stable task ID per sensor
and label meaning. Pass sample as two hex reading digits and 00 or 01.
In Lua use local ok, result_json = heuge.observe(task, sample).
Never feed inferred labels back or replay old events. Collecting needs
more labels. Shadow checks a frozen rule against eight later observations.
Pending requires private review. Approval replaces the single global rule.
