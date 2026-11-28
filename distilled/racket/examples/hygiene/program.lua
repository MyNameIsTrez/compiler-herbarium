-- (let ([tmp 7]) (my-or 0 tmp)) with a hygienic my-or. The macro binds its
-- own tmp, so the second argument still means the user's tmp, 7. Then the
-- user's tmp is printed again to show that it was not captured.
local tmp = 7

local function my_or(a, b)
  local tmp = a
  if tmp ~= 0 then
    return tmp
  end
  return b
end

print(my_or(0, tmp))
print(tmp)
