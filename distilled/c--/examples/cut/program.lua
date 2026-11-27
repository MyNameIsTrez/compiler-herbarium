local function add1(x)
  return x + 1
end

local function thrower()
  error(7, 0)
end

local function middle()
  thrower()
  print("unreachable")
end

local function outer()
  middle()
  print("unreachable")
end

local ok, value = pcall(function()
  print(add1(41))
  outer()
  print("unreachable")
end)

if not ok then
  print("unwound")
  print(value)
end
