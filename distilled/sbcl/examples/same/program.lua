local function pair(a, b)
  local c = a
  if a == b then
    if a == c then
      print(a)
      return a
    end
    print(b)
    return b
  end
  if b >= 3 and b <= 9 then
    print(b)
    return b
  end
  print(a)
  return a
end

local function two()
  return 0 + 2
end

print(pair(two(), two()))
