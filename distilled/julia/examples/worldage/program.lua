-- area has one method over Any and is called, then a method for Int is added, which
-- replaces the answer for an Int call while a Float call keeps the old one.
local area = function(x)
    return 10
end
print(area(3))
local old = area
area = function(x)
    if math.type(x) == "integer" then
        return 100
    end
    return old(x)
end
print(area(3))
print(area(2.5))
