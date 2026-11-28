local a = 1
local b = 2
local i = 0
while i < 3 do
  local t = a
  a = b
  b = t
  i = i + 1
end
print(a * 10 + b)