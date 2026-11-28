factor = 2
offset = 1
local function scale(x)
  return x + offset * factor
end
print(scale(5))
print(scale(7))
factor = 3
print(scale(5))
factor = 4
print(scale(5))
