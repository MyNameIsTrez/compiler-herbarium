local function probe(p)
  local xa = 3
  if xa < p then
    print(p)
    return p
  end
  print(p)
  return p
end

local function probe2(q)
  local xb = 3
  if q < xb then
    if q < 100 then
      if 3 < q then
        print(q)
        return q
      end
      print(q)
      return q
    end
    print(q)
    return q
  end
  print(q)
  return q
end

print(probe(0 + 5))
print(probe(0 + 1))
print(probe2(0 + 2))
print(probe2(0 + 5))
