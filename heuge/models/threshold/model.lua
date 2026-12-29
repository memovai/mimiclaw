-- Two parameter bytes followed by the sample. No mutable model slot.
local cut = tonumber(input:sub(1,2), 16)
local invert = tonumber(input:sub(3,4), 16)
local x = tonumber(input:sub(5,6), 16)
assert(cut > 0 and invert <= 1)
return (x >= cut and 1 or 0) ~ invert, math.abs(x - (cut - 0.5))
