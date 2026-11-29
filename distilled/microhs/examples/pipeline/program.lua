local function sq(x) return x * x end
local function inc(x) return x + 1 end
local function dbl(x) return x * 2 end
local function neg(x) return 0 - x end
local function dec(x) return x - 1 end

local function pipe(x)
  x = sq(x)
  x = inc(x)
  x = dbl(x)
  x = neg(x)
  x = dec(x)
  x = sq(x)
  x = inc(x)
  x = dbl(x)
  x = neg(x)
  x = dec(x)
  x = sq(x)
  x = inc(x)
  x = dbl(x)
  x = neg(x)
  x = dec(x)
  return x
end

print(pipe(3) + pipe(4) + pipe(5))
