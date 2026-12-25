-- Tells `env` and `file` each name os.getenv, io.open and io.lines are asked for, until the
-- function it returns is called. A module may keep a wrapper past that: it only reads then.
return function(env, file)
  local getenv, open, lines = os.getenv, io.open, io.lines
  os.getenv = function(name)
    if env then env(tostring(name)) end
    return getenv(name)
  end
  io.open = function(path, ...)
    if file then file(tostring(path)) end
    return open(path, ...)
  end
  io.lines = function(path, ...)
    if file and path then file(tostring(path)) end
    return lines(path, ...)
  end
  return function()
    env, file = nil, nil
    os.getenv, io.open, io.lines = getenv, open, lines
  end
end
