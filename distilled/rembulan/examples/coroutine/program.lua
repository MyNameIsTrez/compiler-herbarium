local function gen(n)
  local i = 1
  while i <= n do
    coroutine.yield(i)
    i = i + 1
  end
end

local f = coroutine.wrap(gen)
print(f(3))
print(f())
print(f())
