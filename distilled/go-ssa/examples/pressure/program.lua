local a = 1
local b = 2
while b < 30 do
  local p = a + 1
  local q = a + 2
  local r = a + 3
  local s = a + 4
  if b < 15 then
    a = p + q
    b = b + q
  else
    a = r + s
    b = b + s
  end
end
print(a + b)
