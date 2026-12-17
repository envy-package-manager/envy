# Project Commands

A root manifest's `COMMANDS` decides what its bin dir's names run. Every product is a
command that runs itself; `COMMANDS` adds names, or overrides a product's—in the bin dir
alone. A command takes the forms envy already runs—an argv as a command product's
(`docs/products.md`, Commands) or a script as a phase string's—and names products as
`{{name}}`, through the same renderer and checks.

```lua
-- src/firmware-common/envy.lua
local gntools = envy.path.join(envy.PROJECT_ROOT, "gntools")
COMMANDS = {
  ninja = { install = true,                      -- argv; the caller's args appended
            run = { "{{python3}}", gntools .. "/run_ninja.py", "--ninja={{ninja}}", "--" } },
  siso  = { install = true,
            run = { "{{python3}}", gntools .. "/run_ninja.py", "--ninja={{siso}}", "--" } },
  gn    = { install = true, run = function(args)  -- chosen per call; run_gn.py goes away
            if args[1] == "help" then return { "{{gn}}" } end
            return { "{{gn}}", "--script-executable={{python3}}", "--ninja-executable={{ninja}}" }
          end },
  fmt   = [[{{clang-format}} -i $(git ls-files '*.c' '*.h' '*.cpp')]],  -- the manifest's shell
}

-- envy.lua (root): takes all, some or none, and adds its own
COMMANDS = fwc.COMMANDS                                  -- or { gn = fwc.COMMANDS.gn }
COMMANDS.siso.install = { "fi.armgcc", "local.node-modules" }  -- what a build runs, not all
COMMANDS.cmake = { install = true }                      -- no run: the product itself
```

## Forms

| `run` | Runs | For |
|---|---|---|
| list | one process—POSIX execs, Windows waits—rendered as a command product, args appended | wrappers on hot names |
| function `(args)` | the list it returns for these args, args appended; `args` is a copy | wrappers that branch |
| string | the manifest's `DEFAULT_SHELL`; args are the shell's own (`"$@"`, `$args`, a custom shell's trailing argv) | tasks |
| absent | the product of the same name | install policy alone |

- A bare list, function or string is `{ run = … }`. Fields: `run`, `install`, `env`
  (`ENVY_*` reserved; values expand `{{x}}` as a list element's text), `cwd` (relative:
  the project root; default: the caller's), `platforms`. Unknown fields are errors.
- **`platforms`** says where a command runs; elsewhere its entry exits 0 having done
  nothing—no install, not even a product of its name—so one hook serves every OS:
  `fmt = { run = …, platforms = { "linux", "darwin" } }` skips clang-format on Windows.
  A name that should fall back to its product on some OS is declared conditionally in
  Lua.
- A list's relative program anchors at the project root; a bare one is searched on the
  command's `PATH`, past the bin dir when it names the command itself.
- A string is one shell's language: pick per platform in Lua, or write once under a
  portable `DEFAULT_SHELL`. sh/bash get `-c script name args…`; PowerShell reads script
  and args from `ENVY_COMMAND_SCRIPT`/`ENVY_COMMAND_ARGS`, drops both, and splats `$args`,
  so no command line re-parses them; a custom file shell runs a copy at
  `<cache>/commands/<hash><ext>`. cmd is refused—it mangles `% ^ !` and asks "Terminate
  batch job?", which the shim exists to avoid.

## install

What installs before the command runs. The closure of each product it names always
does—scanned from a list, string or `env`, or a function's result once it returns; the
product's own when `run` is absent.

- **absent**: that closure alone.
- **`true`**: all of `envy install` first.
- **list of queries**: `envy install <query…>` first—each package and its transitive
  dependencies, selected SETUP pairs included. For what the command runs but never names:
  the toolchains a build finds on `PATH`, a pair that keeps `node_modules`. Queries match
  as `install`'s do (`armgcc`, `fi.armgcc`, `fi.armgcc@r1`). One whose package's
  `platforms` exclude the host is dropped quietly, so one flat list serves every OS—no
  `if` cascade—where a typed `envy install fi.apt` off Linux still errors; a list emptied
  so runs no pass. A query matching nothing is an error on every host, at load.

`true` and a list are passes of the `install` entry point, parsed as `envy install` would
be there (`ENVY_IGNORE_DEPOT` included). The manifest's install lock is tried, never
waited on: held, an install is under way—perhaps the caller, a SETUP pair or spec
fetch—so the run installs its closure alone. `ENVY_RUN_INSTALLED`
(`{"manifest","digest","installed": true|[queries]}`) then rides the command's env: a
nested command skips what it covers while the manifest's bytes are unchanged. A failed
pass ends the run.

## Rules

- **Phases never see commands.** Under `ENVY_PHASE` a bin entry runs what the phase may,
  as for any product, so a project's wrapper never reaches a cache entry.
- **A running name runs its product.** `ENVY_RUN_COMMANDS` (`{"<manifest>": [names]}`)
  carries a command's name to its process tree, where that name runs the product: a
  wrapper calling itself runs the real tool once. A repeated name with no product is an
  error.
- **`{{x}}` is a package's product.** So is `envy product x`, which prints it. Running is
  `envy bin x`—what `bin/x` calls: the command, else the product; `--product` or
  `--command` asks for one alone, failing where `--command` would get a product (none
  declared, one running above, a phase).
- **Root only.** A subproject's `COMMANDS` is inert until the root assigns from it.
- **Checked at load:** names follow product keys (`docs/products.md`); a list's, string's
  or `env`'s placeholders parse. A whole `envy install` then errors if a run-less name or
  a `{{x}}` names a product no package provides, on any platform. A function's result is
  checked when it runs.
- **Bin dir:** a command's entry is a product's—the Windows shim, the POSIX script—written
  and pruned with them, for every `@envy platforms` OS whatever its `platforms`. stdout
  and the exit code are the command's (a string's: its shell's); envy writes to stderr.
- **Out of scope:** `envy product` lists products, not commands; per-platform strings are
  Lua conditionals.
