-- A command product is a script unless it says otherwise: its key is a bin-dir name
IDENTITY = "local.bin_name_command@v1"
USER_MANAGED = true
SETUP = { main = { CHECK = function() return true end, INSTALL = function() end } }
PRODUCTS = { ["lint:fix"] = { command = { "lint", "--fix" } } }
