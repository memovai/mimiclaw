# Attribution Stats

Trend tests and driver attribution for short yearly series, in pure Lua:
CSV parsing, Mann-Kendall trend with Sen's slope, OLS by Gaussian elimination,
and grouped variance-explained attribution.

## Library
- `local S = skill.load("attribution-stats")`
- `S.parse_csv(text)` → `{header, rows}`; `S.join(a, b, "Year")`; `S.column(tbl, "Col")`
- `S.mann_kendall(y)` → `{slope, p_value, z, s, trend}` (Sen's slope, two-sided p)
- `S.linreg(x, y)` → `{slope, intercept, t, p_value, r2}`
- `S.ols(X, y)` → `{beta, r2}` with intercept, X rows = observations
- `S.group_attribution(tbl, ycol, groups)` → `{full_r2, loss, share, dominant, dominant_share}`
  where `groups = { Heat = {"AirTempLake","NetRadiation"}, Flow = {...}, ... }`.
  Predictors are z-scored; a group's contribution is the R^2 lost when it is
  dropped, as a percentage of the total loss over all groups.

## One call for the whole task
```lua
local S = skill.load("attribution-stats")
local r = S.attribution_report({
  files = { "/spiffs/data/water_temperature.csv", "/spiffs/data/climate.csv",
            "/spiffs/data/land_cover.csv", "/spiffs/data/hydrology.csv" },
  key = "Year", target = "WaterTemperature",
  derived = { NetRadiation = {"Longwave", "Shortwave"} },
  groups = { Heat = {"AirTempLake", "NetRadiation"}, Flow = {"Outflow", "Inflow", "Precip"},
             Wind = {"WindSpeedLake"}, Human = {"DevelopedArea", "AgricultureArea"} },
})
storage.write("/spiffs/output/trend_result.csv", r.trend_csv)
storage.write("/spiffs/output/dominant_factor.csv", r.dominant_csv)
return { trend = r.trend, dominant = r.attribution.dominant, share = r.attribution.share }
```
Column names must match the CSV headers; call `S.parse_csv` on one file and
read `.header` if unsure. Group names are the categories the task asks for.

## Origin
packaged
