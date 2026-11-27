local i = 0
while true do
  i = i + 1
  if i == 2 then goto continue end
  if i == 4 then break end
  print(i)
  ::continue::
end

local function run(x)
  print(1)
  if x == 2 then
    print(9)
    return 0
  end
  print(2)
  print(9)
  print(3)
  print(8)
  return 1
end

local function note(v)
  print(v)
end

print(run(3))
print(run(2))
note(4)
