local function pick3(v, n)
  if n < 5 then
    print(v)
    return v
  elseif n < 8 then
    print(v)
    return v
  end
  print(v)
  return v
end

local function dup(x)
  if x < 100 then
    print(x)
  else
    print(x)
  end
  return x
end

print(pick3(0 + 2, 0 + 1))
print(dup(0 + 2))
