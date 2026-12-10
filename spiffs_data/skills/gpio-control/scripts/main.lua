-- Read-set-readback on one pin. The allowlist is enforced in C beneath
-- gpio.write, so a disallowed pin aborts here with a policy error.
local ctx = arg_schema.parse(args, {
  pin     = arg_schema.int{ required = true },
  set     = arg_schema.int{ min = 0, max = 1 },
  confirm = arg_schema.bool{ default = true },
})

local r = { pin = ctx.pin }
r.before = gpio.read(ctx.pin)
if ctx.set ~= nil then
  gpio.write(ctx.pin, ctx.set)
  r.set = ctx.set
  if ctx.confirm then
    timer.sleep_ms(20)
    r.after = gpio.read(ctx.pin)
    r.confirmed = (r.after == ctx.set)
  end
end
return r
