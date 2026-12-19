-- script = false: no bin-dir file, so none of these keys is held to the bin-dir name rules
IDENTITY = "local.bin_name_script_false@v1"
USER_MANAGED = true
SETUP = { main = { CHECK = function() return true end, INSTALL = function() end } }
PRODUCTS = {
  envy = { value = "/opt/envy", script = false },
  bash = { value = "/bin/bash", script = false },
  ["tool:variant"] = { value = "/opt/tool", script = false },
  ["tool.exe"] = { value = "/opt/tool.exe", script = false },
  nul = { value = "/dev/null", script = false },
}
