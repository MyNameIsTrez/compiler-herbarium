local n = 10
local limit = 100
local stop = 1000
local i = 0
local sum = 0
while i < n do
  local t = i + 1
  if t < limit then
    sum = sum + t
  end
  local u = stop + 1
  if u < 1000 then
    sum = sum + 0
  end
  local w = i + 1000
  if w < 1005 then
    sum = sum + 0
  end
  local q = i + t
  if q < 1000 then
    sum = sum + 0
  end
  if i < stop then
    sum = sum + 0
  end
  i = i + 1
end
print(sum)
