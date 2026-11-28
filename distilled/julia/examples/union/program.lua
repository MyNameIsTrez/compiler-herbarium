-- value is 2 for the first two iterations and 2.75 after that, so its type is the
-- union of Int and Float, and bump is specialized once for each arm.
local function value(i)
    if i < 3 then
        return 2
    end
    local x = 1
    local c = 0.25
    local sum = x + c
    local product = x * c
    local rest = sum - product
    local diff = x - c
    local twice = product * 4
    return (rest + twice) + diff
end

local function bump(x)
    return x + 1
end

local total = 0.0
for i = 1, 4 do
    total = total + bump(value(i))
end
print(total)
