local function inc(n, k)
  return n + k
end

local function pick(a)
  local r = 10
  if 2 <= 3 then
    r = r + 1
  else
    if a then
      r = r + 100
    else
      r = r + 200
    end
  end
  if 3 < 2 then
    r = r + 1000
  end
  local m = 1
  if a then
    m = "many"
  end
  if m then
    r = 0 + r
  end
  local u
  local t = 0
  if a then
    u = r
    t = inc(4, 1)
  else
    u = r - 2
  end
  local z = nil
  if z then
    u = 99
  end
  if t then
    u = u + t
  end
  return u
end

print(pick(true))
print(pick(nil))
print(true)
print(false)
print(nil)
