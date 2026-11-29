-- The same bounds check twice. The first one already failed, so the second can only fail too: its
-- true arm is dead, and only the unsigned range of the index proves it.
local function main(n)
  local i = n - 1
  if i >= 0 and i < 1 then
    error("index out of range")
  elseif i >= 0 and i < 1 then
    error("index out of range")
  else
    print(7)
  end
end
main(0)
