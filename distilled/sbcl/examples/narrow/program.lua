local function classify(v)
  if v < 100 then
    if v < 10 then
      if v == 4 then
        return v * 10
      end
      return 0
    end
    return 0
  end
  return 0
end
print(classify(2 + 2))
