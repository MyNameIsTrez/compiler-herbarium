local function id(x)
  return x
end

local x = id(7)
print(x + 5)
print(1 + x)
print((x + 2) + 3)
print(x << 3)
print(x * 8)
print((2 + 3) * 4)
print(x * 1)
print(x + 0)
print(x - x)
print(x * 2)
print(x * 3)
print(x - 0)
print(5 - 2)
print((x * 3) + 5)
print((x + x) + 5)
print((x + (x * 2)) + 5)
print(5 - x)
print(x * 0)
local chain = x
for i = 1, 7 do
  chain = chain + 1
end
print(chain)
