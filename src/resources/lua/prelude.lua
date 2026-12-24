-- Every Lua state runs this first: error() and assert() that carry a stack trace. Only text
-- can; any other value reaches pcall as thrown, so `error({ code = 2 })` works as in Lua.
do
  local orig_error = error

  local function is_text(message)
    local kind = type(message)
    return kind == "string" or kind == "number"
  end

  _G.error = function(message, level)
    if not is_text(message) then return orig_error(message, 0) end
    return orig_error(debug.traceback(tostring(message), (level or 1) + 1), 0)
  end

  _G.assert = function(condition, message, ...)
    if condition then return condition, message, ... end
    message = message or "assertion failed"
    if not is_text(message) then return orig_error(message, 0) end
    return orig_error(debug.traceback(tostring(message), 2), 0)
  end
end
