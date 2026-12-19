-- A plain string value is a script: its key is a bin-dir name
IDENTITY = "local.bin_name_bash@v1"
USER_MANAGED = true
SETUP = { main = { CHECK = function() return true end, INSTALL = function() end } }
PRODUCTS = { bash = "/bin/bash" }
