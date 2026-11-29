local function bump(n)
  if n >= 0 and n <= 9 then
    return n + 1
  end
  return 0
end
local function pick(y)
  if y < 3 then
    print(y + 1)
  else
    print(y + 2)
  end
  print(y)
end
print(bump(3))
print(bump(7))
pick(0 + 2)
