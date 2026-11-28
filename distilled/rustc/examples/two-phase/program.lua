local v = {}
function v:push(x)
  self[#self + 1] = x
end
v:push(#v)
print(#v)