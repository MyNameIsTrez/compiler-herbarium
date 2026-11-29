-- A ring of functions that only an untaken branch calls. The constraint graph still holds the
-- whole ring, and the run never enters it.
local z, g, h

z = function(n)
  return h(n)
end

g = function(n)
  return z(n)
end

h = function(n)
  local first = g(n)
  local second = z(n)
  return second
end

if 1 < 0 then
  z(0)
end

print(42)
