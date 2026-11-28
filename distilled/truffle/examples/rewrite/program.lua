local function inc(x)
  return x + 1
end

local function twice(x)
  return inc(inc(x))
end

local function first_above(limit)
  local i = 1
  while i < 100 do
    if limit < i then
      return i
    end
    i = i + 1
  end
  return 0
end

local a = first_above(20)
print(a)
print(a + a)
print(a + a)
print(inc(1))
print(inc(2.5))
print(twice(1))
local s = "4.5"
if a < 100 then s = "3.5" end
local t = 0
if a < 0 then t = 1 end
print(t)
print(1 + a)
print(inc(s))
print(1 + 2.5)
print(1 + "3.5")
local i = 1
local v = 1
while i < 3 do
  if i < 2 then
    v = 2.5
  else
    v = 1
  end
  local w = v + 0
  local u = v + 0
  v = w + u
  i = i + 1
end
print(inc(v))
print(first_above(30))
