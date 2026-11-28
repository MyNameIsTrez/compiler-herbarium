local tag = "B"
local list = {0}

if #list == 0 then
  print("empty")
elseif list[1] == 0 and tag == "A" then
  print("a-zero")
elseif list[1] == 0 and tag == "B" then
  print("b-zero")
elseif tag == "C" then
  print("c-other")
else
  print("other")
end
