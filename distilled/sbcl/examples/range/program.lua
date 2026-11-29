-- The IR asserts that x is in [0,3] or [7,9]; the tests below narrow it twice.
local function span(v)
  local x = v
  if x < 9 then
    if x < 8 then
      print(x)
      return x
    end
    print(x)
    return x
  end
  print(x)
  return x
end

-- zero tests two constants against [0,3] or [7,9]: 7 is in it, 5 is in neither piece.
local function zero()
  local a = 7
  local b = 5
  print(a)
  print(b)
  return b
end

print(span(0 + 2))
print(zero())
