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
