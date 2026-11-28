local base = 10
local later = 0

local function readbase()
  return base
end

local function add(n, m)
  later = later + n + m
  return later + base
end

print(readbase())
print(add(5, 0))
print(later)
if base == later then
  print(11)
end
if later <= 5 then
  print(12)
end
