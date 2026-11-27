local unused = 6 * 7

local function inc(x, ignored)
  return x + 1
end

local function pick(x)
  if x == 1 then
    return 20
  end
  return 2
end

local function a(x)
  return inc(x, 0)
end

local function b(x)
  return a(x)
end

local function c(x)
  return b(x)
end

print(inc(41, 0) + inc(pick(4), 1) + c(1))
