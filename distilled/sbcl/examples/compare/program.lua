local function classify(v)
  if v < 100 then
    if v < 10 then
      if v == 4 then
        print(v)
        if v == 4 then
          print(v)
        else
          print(v)
        end
        return v
      end
      print(v)
      if v == 4 then
        print(v)
      else
        print(v)
      end
      return v
    end
    print(v)
    return v
  end
  print(v)
  return v
end

local function many(n)
  local x = n
  if x == 1 then
    print(x)
    return x
  elseif x == 3 then
    print(x)
    return x
  elseif x == 5 then
    print(x)
    return x
  elseif x == 7 then
    print(x)
    return x
  end
  print(x)
  return x
end

print(classify(2 + 2))
print(many(2 + 3))
