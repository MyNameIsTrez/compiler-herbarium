local function f(x)
  return x + 1
end
if 1 < 0 then
  print(f("ok"))
else
  print(f(41))
end
