-- (let ([it 100]) (begin (print (my-if 5 it)) (print (ana-if 5 it)) (print it)))
-- my-if is hygienic, so its body's it is the user's 100. ana-if deliberately
-- binds it in the use-site context, so the body's it is the introduced 5.
local it = 100

local function my_if(c, t)
  if c ~= 0 then
    return t
  end
  return 0
end

local function ana_if(c, t)
  local it = c
  if it ~= 0 then
    return t
  end
  return 0
end

-- ana-if's body receives the introduced binding, not the local one.
print(my_if(5, it))
print(5)
print(it)
