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
local fwc = envy.subproject("src/firmware-common")
COMMANDS = fwc.COMMANDS                       -- some: COMMANDS = { gn = fwc.COMMANDS.gn }
COMMANDS.siso.install = { "fi.armgcc", "local.node-modules" }  -- what a build runs, not all
COMMANDS.cmake = { install = true }           -- no run: the product itself
```

## Forms

| `run` | Runs | For |
|---|---|---|
| list | one process—POSIX execs, Windows waits—rendered as a command product, args appended | wrappers on hot names |
| function `(args)` | the list it returns for these args—a prefix: args are appended, so it never includes them; `args` is a copy | wrappers that branch |
| string | the manifest's `DEFAULT_SHELL`; args are the shell's own (`"$@"`, `$args`, a custom shell's trailing argv) | tasks |
| absent | the product of the same name | install policy alone |

- A bare list, function or string is `{ run = … }`. Fields: `run`, `install`, `env`
  (`ENVY_*` reserved, in any case; values expand `{{x}}` path products only), `cwd`
  (relative: the project root; absolute: as written; default: the caller's), `platforms`. Unknown fields are errors.
- **`platforms`** says where a command runs—`darwin`, `linux`, `windows`, each optionally
  `-x86_64`/`-arm64`; anything else fails the load. Elsewhere its entry exits 0 having
  done nothing—no install, not even a product of its name—so one hook serves every OS:
  `fmt = { run = …, platforms = { "linux", "darwin" } }` skips clang-format on Windows.
  A name that should fall back to its product on some OS is declared conditionally in
  Lua.
- The program—a list's, or a product's in a string—anchors at the root project when
  relative, even for an entry a subproject declared (build its paths from that
  subproject's `envy.PROJECT_ROOT`); a bare one is searched on the command's `PATH`, past
  the bin-dir entries of its product and of the command. Other relative elements resolve
  against the tool's cwd.
- A string is one shell's language: pick per platform in Lua, or write once under a
  portable `DEFAULT_SHELL`. sh/bash get `-c script name args…`. PowerShell (System32's
  5.1) runs `<cache>/commands/<hash>.ps1`, which reads the args from
  `ENVY_COMMAND_ARGS0…n`—envy's alone: any already set, in any case, fails the command
  before it runs—drops them, splats `$args` and stops at the first failing
  statement with its exit code; no command line re-parses the args, but 5.1 passes them
  on to a native program lossily (empty ones dropped, embedded quotes stripped), so a
  wrapper is a list. A custom file shell runs a copy at `<cache>/commands/<hash><ext>`;
  an inline one gets the script then the args, so `sh -c` takes the first as `$0` and
  `-Command`/`-c` interpreters evaluate them as code—use a file shell. cmd is refused,
  built in or custom: it re-parses args as code (`%~1` included), mangles `% ^ !` and
  asks "Terminate batch job?", which the shim exists to avoid.

## install

What installs before the command runs. The closure of each product it names always
does—scanned from a list, string or `env`, or a function's result once it returns; the
product's own when `run` is absent.

- **absent**, `false` or `{}`: that closure alone.
- **`true`**: all of `envy install` first.
- **list of queries**: `envy install <query…>` first—each package and its transitive
  dependencies, selected SETUP pairs included. For what the command runs but never names:
  the toolchains a build finds on `PATH`, a pair that keeps `node_modules`. Queries match
  as `install`'s do (`armgcc`, `fi.armgcc`, `fi.armgcc@r1`). One whose package's
  `platforms` exclude the host is dropped quietly, so one flat list serves every OS—no
  `if` cascade—where a typed `envy install fi.apt` off Linux still errors; a list emptied
  so runs no pass. A query matching nothing, or more than one package, is an error on every host, at load.

`true` and a list are passes of the `install` entry point, parsed as `envy install` would
be there (`ENVY_IGNORE_DEPOT` included), and wait on the manifest's install lock as it
does: two runs at once both get their install. Only an install of this manifest above
the call—`ENVY_INSTALLING` names it, so a SETUP pair's command is never waited on—is
skipped, and the run installs its closure alone; a plain `envy install` there fails
rather than wait on itself. `ENVY_RUN_INSTALLED` (`{"<manifest>": {"digest",
"installed": true|[queries]}}`) then rides the command's env: a nested command skips what
it covers while the digest—root and subproject manifests' bytes, and the cache root—holds.
A failed pass ends the run. The tool runs in the project's activation with the `ENV` of
what it names, of its shell's `DEPENDS`, and of what its pass covered.

## Rules

- **Phases never see commands.** Under `ENVY_PHASE` a bin entry runs what the phase may,
  as for any product, so a project's wrapper never reaches a cache entry; a COMMANDS-only
  name is whatever `PATH` holds past the bin dir.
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
  or `env`'s placeholders parse; `platforms` are known. A whole `envy install` then
  refuses what every run would: a run-less name or a `{{x}}` no package provides on any
  platform, a command product short of a whole list element or in `env`, quoted or under
  a custom shell in a string, a string under cmd. A function's result is checked when it
  runs.
- **Bin dir:** under `@envy deploy "true"`, a command's entry is a product's—the Windows
  shim, the POSIX script—written and pruned with them, for every `@envy platforms` OS
  whatever its `platforms`; without it, `envy bin <name>` still runs it. An exact name
  overrides the product; names differing by case alone fail install. stdout and the
  exit code are the command's (a string's: its shell's); envy writes to stderr.
- **Out of scope:** `envy product` lists products, not commands (`envy product <command>`
  fails, saying how it runs); per-platform strings are Lua conditionals.
