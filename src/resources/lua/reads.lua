-- Tells `env` and `file` each name os.getenv, io.open and io.lines are asked for, until the
-- function it returns is called.
return function(env, file)
  local getenv, open, lines = os.getenv, io.open, io.lines
  os.getenv = function(name)
    env(tostring(name))
    return getenv(name)
  end
  io.open = function(path, ...)
    file(tostring(path))
    return open(path, ...)
  end
  io.lines = function(path, ...)
    if path then file(tostring(path)) end
    return lines(path, ...)
  end
  return function() os.getenv, io.open, io.lines = getenv, open, lines end
end
