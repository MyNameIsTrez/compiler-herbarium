local a = (1 + 2) * (3 + 4)
local f = 2.0
local s = 10
local b = 3
print(a)
print(1.5 + 2)
print(1.5 * 2.0)
print(-5)
print(-100000)
print(-2.5)
print(100000.0)
print(1e300)
print(-1e300)
print(f + 1)
print(9223372036854775807 + 1)
print(s - 5)
print(s - 200000)
print(s - (-1000))
print(s + 200000)
print(s - 128)
print(1 + 2.5)
print(1 + f)
print(a < f)
print(s - b)
print(1.5 - 1.5)
print(s + 1)
print(1.25 * f)
print(f < 1.0)
print(-s)
print(-f)
local z
local w = nil
local t = true
local fa = false
print(z, w, t, fa)
print(b and 9)
local function pair(x, y)
  return x, y
end
local n = pair(s, 2)
print(n)
print(pair(3, 4))
local p1, p2, p3 = pair(1, 2)
print(p1, p2, p3)
local function wrap(x)
  return pair(x, x + 1)
end
print(wrap(2))
local function spread(x)
  return x, pair(x, x + 1)
end
print(spread(2))
local base = 100
local function add(x)
  if x > 100 then
    return
  end
  return x + base
end
print(add(5))
print(add(200))
local function bump()
  return base + 1
end
print(bump())
local function mid()
  local function inner()
    return base
  end
  return inner()
end
print(mid())
local function capture()
  local n = 7
  local function get()
    return n
  end
  if get() > 100 then
    return
  end
  return get()
end
print(capture())
local k = "slot"
_ENV[k] = 9
print(_ENV[k])
_ENV["mark"] = 9
print(_ENV["mark"])
_ENV["pi"] = 3.5
_ENV["name"] = "lua"
_ENV["v"] = b
_ENV[k] = b
_ENV["mark"] = 10
print(_ENV["pi"], _ENV["name"], _ENV["v"])
print(_ENV["nope"])
local nk = "absent"
print(_ENV[nk])
