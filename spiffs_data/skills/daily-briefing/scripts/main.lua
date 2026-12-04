-- Gather the raw material for a daily briefing in one pass, so the model
-- makes one tool call instead of five and the radio carries one result.
local ctx = arg_schema.parse(args, {
  city      = arg_schema.str{ default = "" },
  interests = arg_schema.str{ default = "" },
})

local out = { errors = {} }

-- A step that fails (no search key, no network) must not lose the steps
-- that succeeded: the model gets everything gathered plus what failed.
local function try(label, name, a)
  local ok, res = pcall(tool.invoke, name, a)
  if ok and type(res) == "string" and not res:match("^Error") then return res end
  out.errors[#out.errors + 1] = label .. ": " .. tostring(res)
  return nil
end

out.date = try("time", "get_current_time", {}) or ""

if ctx.city ~= "" then
  out.weather = try("weather", "web_search", { query = "weather " .. ctx.city .. " today" })
end

out.news = {}
for raw in string.gmatch(ctx.interests, "[^,]+") do
  local topic = raw:gsub("^%s+", ""):gsub("%s+$", "")
  if topic ~= "" then
    out.news[topic] = try("news " .. topic, "web_search", { query = topic .. " news today" })
  end
end

out.jobs = try("jobs", "cron_list", {})

-- Today's note, if the model wrote one.
local d = out.date:match("(%d%d%d%d%-%d%d%-%d%d)")
if d then
  local note = storage.read("/spiffs/memory/daily/" .. d .. ".md")
  if note then out.today_note = note:sub(1, 1500) end
end

return out
