-- envy.extend(target, ...): appends each list's items to target; returns target.
return function(target, ...)
  if type(target) ~= "table" then
    error("envy.extend: first argument must be a table", 2)
  end
  for i = 1, select("#", ...) do
    local list = select(i, ...)
    if type(list) ~= "table" then
      error("envy.extend: argument " .. (i + 1) .. " must be a table", 2)
    end
    local n = 0
    for _ in pairs(list) do n = n + 1 end
    for j = 1, n do -- n keys, so one missing from 1..n means a hole or a named key
      if list[j] == nil then
        local what = "envy.extend: argument " .. (i + 1)
        error(what .. " must not have holes: [" .. j .. "] is nil", 2)
      end
    end
    table.move(list, 1, n, #target + 1, target)
  end
  return target
end
