local function id(x)
  return x
end
print((function(x) return x(x) end)(id)(42))
