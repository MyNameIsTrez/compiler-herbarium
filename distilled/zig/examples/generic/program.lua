-- One function, instantiated at i64 and at u8. The third call repeats the
-- first instantiation and does not analyze the body again.
local function scale(x, k)
  return x * k
end
local a = 3
local b = 20
print(scale(a, 4))
print(scale(a, 4))
if b == 20 then
  print(scale(b, 2))
else
  print(0)
end