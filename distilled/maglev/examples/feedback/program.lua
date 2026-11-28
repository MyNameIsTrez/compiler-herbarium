local function cat(a, b)
  return a .. b
end
local function calc(a)
  return (a + 2.5 - 1.0) * 2
end
local u
if 1 < 2 then
  u = 7
end
print(u)
print(cat("cd", "cd"))
print(cat("ab", 1.5))
local a = 1
local b = 2
local p = 1.5
local q = 3.5
print("ab" .. "ab")
print(a - b)
print(a * b)
print(p + q)
print(p + q - a)
print(a * b)
print(a + b)
print(b - a)
print(a + p)
print(a - p)
print(a * p)
print(a)
print(cat(1.5, "ab"))
print(calc(1.5))
print(nil)
