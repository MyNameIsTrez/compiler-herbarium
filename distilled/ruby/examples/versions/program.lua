local function twice(x)
  return x .. x
end
print(twice("ab"))
print(twice(2))

local function pair(a, b)
  print(a)
  print(b)
end
pair(1, 2)
pair(3, "x")
pair("y", "z")
print("done")
