# skill module

Load another skill's library from flash. This is the sandbox's replacement
for `require`: there is no search path, only one fixed place per skill.

## Functions
- `skill.load(name)` — load `/spiffs/skills/<name>/scripts/lib.lua` and return
  what it returns (a table of functions). Cached for the rest of the script.
  A missing skill or a compile error raises an error with the line number.
- `skill.exists(name)` — `true` if the skill ships a library.

## Example
```lua
local geo = skill.load("geo-routing")       -- another skill's lib.lua
local d = geo.haversine_miles(lat1, lon1, lat2, lon2)
```

## Writing a library
`scripts/lib.lua` must end with `return M` where `M` is a table of functions.
It runs inside the same sandbox as the caller (same heap budget, same timeout).
