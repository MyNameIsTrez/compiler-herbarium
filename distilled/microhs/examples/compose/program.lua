local function compose(f, g)
  return function(x)
    return f(g(x))
  end
end

local function inc(x)
  return x + 1
end

local function double(x)
  return x * 2
end

local function make_adder(n)
  local m = n + 10
  local k = 3
  return function(x)
    return inc(x) + m + k
  end
end

local function const(x, y)
  return x
end

local h = compose(inc, double)
print(const(h(h(1)), make_adder(0)(2)))
