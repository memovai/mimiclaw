local lo, hi = tonumber(input:sub(1,2),16), tonumber(input:sub(3,4),16)
local invert, x = tonumber(input:sub(5,6),16), tonumber(input:sub(7,8),16)
assert(lo > 0 and lo < hi and invert <= 1)
return (x >= lo and x < hi and 1 or 0) ~ invert,
       math.min(math.abs(x-lo+0.5), math.abs(x-hi+0.5))
