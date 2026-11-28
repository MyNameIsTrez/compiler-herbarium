local function classify(x)
  if x < 10 then
    return (x + 1) * 2
  else
    return x - 1
  end
end

print(classify(3))
print(classify(12.5))
print(classify(3))
print(3 < 4)
print(4 < 3)
