# Products

A spec advertises entry points as `PRODUCTS`, a name→value map; consumers ask for the
name instead of an identity, so a manifest can swap providers without editing specs.
For a cache-managed package the value is a path relative to the installed package; for a
user-managed one it is an arbitrary string (typically a command the SETUP pairs put on
`PATH`). `envy product` queries the resolved graph.

## Declaring

```lua
PRODUCTS = {                        -- or function(options) returning the same table
  jf = "bin/jf" .. envy.EXE_EXT,    -- string shorthand for { value = ..., script = true }
  clangd = { value = "bin/clangd", script = false, platforms = { "linux-x86_64" } },
}
```

Keys are printable ASCII minus whitespace, quotes, `$ % \ !` and braces. A scripted key is a
file in every OS's bin dir, so it holds no `/ : < > | ? *`, names no Windows device (`nul`,
`com1.txt`), doesn't start with `-` (an option to `envy bin`), ends in neither `.`, `.exe` (another key's Windows shim) nor `.bat` (the script it
replaced, which install prunes), isn't `envy`, `envy.lua` or `bash` in any case (which POSIX scripts find on
`PATH`), doesn't start with `.envy-tmp-` (envy's temp files), and differs from no other entry
by case alone. Values are non-empty, and for a cache-managed spec must be a
relative path with no `..` component. `platforms` narrows one product; the effective
constraint is its intersection with the spec's resolved platforms (spec `PLATFORMS` and
the manifest entry's `platforms`). An OS covers its arches, so granularity may differ:
`{ "linux" }` and `{ "linux-x86_64" }` meet at `linux-x86_64`; disjoint lists deploy no
script. A name has one provider per platform: a darwin-only and a windows-only package may
both provide `python`. Off its platforms a product is refused here—by `envy product`,
`envy bin`, `{{name}}` and phases—though a `{ product = … }` dependency still wires its
package. `script = false`
suppresses the bin-dir wrapper: no bare name in a shell or a phase (see `docs/commands.md`
for `install`).

A fresh cache-managed payload is checked before `envy-complete`: each path product the
host admits must exist exactly as named — on Windows with its extension (`envy.EXE_EXT`).
Every miss is reported; the package fails, its entry incomplete. Cache hits and imports
(depot `pkg/`, `envy import`) are trusted.

```
error: local.s@r0: product 'cmd' runs <pkg>/typo.sh, which INSTALL did not produce
local.s@r0: product 'tool' names bin/typo, which INSTALL did not produce
```

## Commands

A product may be an argv instead of a path — a script run by another product's
interpreter, or a tool that needs fixed flags. Every `{{name}}` is a product:

```lua
DEPENDENCIES = { { product = "node" }, { product = "java" } }
PRODUCTS = {
  yarn = { command = function(pkg_dir, pkg_state_dir, options)   -- its own files
    return { "{{node}}", pkg_dir .. "lib/yarn.cjs",
             "--cache-folder=" .. envy.path.trim(pkg_state_dir) }
  end },
  ["gradle.jar"] = { value = "lib/gradle.jar", script = false },  -- public: others may name it
  gradle = { command = { "{{java}}", "-Xmx2g", "-jar", "{{gradle.jar}}" } },
  ci     = { command = { "{{yarn}}", "install", "--frozen-lockfile" } },  -- splices
}
```

- `command` excludes `value`; `script` and `platforms` apply as before. A list with holes
  or non-string entries is an error.
- A function `command` gets `ENV`'s arguments — `pkg_dir` (separator-terminated; nil when
  user-managed), `pkg_state_dir` (the project's in a shell, scratch in a phase, none in a
  `DEFAULT_SHELL` function), a fresh copy of the options — and returns the list, held to a
  table's rules. It runs at each use, each resolution (validation, listing, activation)
  and the payload check — often before install: build strings from its arguments; never
  read the payload. The check wants each argument under `pkg_dir` that is one path (no
  `*?[` or path-list separator); a table command reaches the payload only through
  `{{x}}`, checked as x. Its files stay private — no product name to collide with or
  list. Trim a directory that ends an argument: PowerShell 5.1 cannot quote a trailing
  `\` beside a space.
- `{{name}}` is a product of the provider or its dependency closure; the registry admits
  one provider per name here, so it names exactly one. A product dependency pins the name to
  its provider, which must declare it (a weak fallback may provide it transitively). In the graph but outside the closure is
  an error, checked once resolution converges (`validate_product_commands`) for every
  command whose `platforms` admit the host. An edge that exists only for a command can
  say `needed_by = "install"`.
- A path product may sit inside an element (`--node={{node}}`); a command must fill a whole
  element, and its argv splices in. Cycles and NULs are errors. `{{{{x}}}}` is the text
  `{{x}}` (see below). Validation walks each command once, however often it is spliced.
- Rendered at each use, never at install: nothing lands in the provider's payload, and
  its cache root can move. A consumer that bakes a command's output into its own payload
  is keyed by every provider it reaches (see Cache key).
- The program: absolute as is; bare is searched on `PATH` (relative entries from where it
  will run) — one naming the product that supplied it, in any case, past every project's
  bin-dir wrappers. So user-managed products take arguments too, two projects naming one
  host tool both reach it, and a PowerShell alias (`curl`) never shadows the program. A literal
  relative program is refused in a cache-managed spec (join it to a function's `pkg_dir`);
  a user-managed relative value anchors at the project root under `envy bin`.

## In phase strings

STAGE/BUILD/INSTALL strings, strings a verb function returns, SETUP CHECK/INSTALL strings
and `envy.run` scripts name products too, expanded before the shell runs:

```lua
DEPENDENCIES = { { product = "yarn" }, { product = "ninja" } }
PRODUCTS = { gen = { value = "share/gen", script = false } }
BUILD = [[
{{yarn}} install --immutable
cmake -B out -G Ninja -DCMAKE_MAKE_PROGRAM={{ninja}} "-DGEN={{gen}}"
docker ps --format '{{{{.ID}}}}'
]]
```

- A name resolves as `envy.product` resolves it: the spec's own product — before INSTALL,
  where INSTALL will put it — or any provider in its closure, behind an edge whose
  `needed_by` the phase has reached. Outside the closure is refused, naming the
  `{ product = "x" }` to add.
- A path product is its text, unquoted, so it reads alike in a word, quotes or a heredoc;
  a trailing separator is dropped. A payload path may hold only letters, digits and
  `/ : . _ + @ ~ -`, plus `\` outside POSIX; non-ASCII only outside cmd, never a
  PowerShell curly quote, dash or odd space; no POSIX `:~`. Else it is an error naming the
  cache root (`--cache-root`, `ENVY_CACHE_ROOT`) or the product value at fault.
- A user-managed value goes in as written: `py -3` works, `C:\Program Files\…` splits —
  give such a tool `command = { "C:\\Program Files\\…" }`.
- A command product is its argv, quoted for the shell, filling whole words: `$({{yarn}})`
  works; `X={{yarn}}`, `" {{yarn}} "`, one in a heredoc or here-string, and any under a
  custom shell (quoting unknown) are errors. A bare program not on `PATH` stays bare, so a CHECK reads "not
  satisfied". The spec's own commands splice only what the phase may.
- `{{{{x}}}}` is the text `{{x}}`; braces nest within a line, so one escape holds a Go
  template that fits on it. Three braces bind the last two: `{{{x}}}` is `{`, `x`, `}`. A
  lone `{{` has no spelling — pass such text through `envy.run`'s `env`. envy reads the
  text before any shell, so every shell gets it expanded, custom ones and comments too.
- PowerShell runs a quoted path only behind `&`; cmd returns from a `.bat`/`.cmd` only
  after `call` — starting a command without it is an error.
- On a miss, a package's string verbs are checked before anything is fetched; selected
  SETUP strings before any pair runs; the rest as they run. Hits, activation and listings
  never check. A function `DEFAULT_SHELL`'s rules wait until it runs.
- Only text envy runs expands. A Makefile or script calling `yarn` finds it on `PATH`, the
  bin dir's script running what `{{yarn}}` would (`docs/architecture.md`, Environment); a
  build that records where it found a program records that dir, so hand it a path product
  (`PERL={{perl}}`). On Windows each is a native `yarn.exe` shim: cmd needs no `call`, and
  Ninja and `CreateProcess`, which skip `PATHEXT` but try `.exe`, find it by bare name.
- One scope everywhere: the closure — a provider's for `PRODUCTS.command`, a phase's (its
  edges `needed_by` has reached, and everything behind them) for phase text and `ENV`.

## Depending on a product

A dependency entry carries `product =`; the entry's `spec` (when present) pins which
provider is acceptable.

```lua
DEPENDENCIES = {
  { product = "jf", spec = "corp.jfrog@r1", source = "jfrog.lua" },  -- strong
  { product = "python3", weak = { spec = "corp.py@r3", source = "py.lua" } },  -- weak
  { product = "cmake" },                                             -- reference-only
}
```

- **Strong** (has a `source`): wired at parse like any other edge; the registry is never
  consulted, and `envy.product("jf")` resolves through that edge.
- **Weak**: resolved from the registry; if nobody provides the name, the fallback is
  interned and started. A fallback must provide the product itself or transitively —
  `validate_product_fallbacks` walks it after convergence and fails the run otherwise.
- **Reference-only** (no `source`, no `weak`): must be satisfied by some provider in the
  graph; still unresolved after convergence is an error naming the consumer.

Two entries may not name one product in a single spec (duplicate product dependency),
and a resolved provider must match the entry's `spec` if it gave one.

## Registry and collisions

`engine::register_products` publishes a package's names from its own worker as
spec_fetch completes — eager, not batched at the resolution barrier, so a consumer whose
edge already dragged the provider through export always sees the entry. Names are
snapshotted under `deps_mutex` and published under the engine `mutex_`, sequentially, so
the resolution loop's `mutex_` → `deps_mutex` order is never inverted. A second provider
for a registered name throws from that worker; the message sorts the two, options included,
because which one registered first is scheduling-dependent. Every read goes through the
engine lock.

## Resolution and access

`resolve_weak_references` takes the registry's answer, checks the identity constraint, then
wires the edge through
`engine::wire_dependency` like any other — cycles refused, `needed_by` min-merged. The
outcome is traced `product_resolved{product, provider, via}` with `via` = `registry` or
`fallback`.

`envy.product(name)` names the spec's own product, or a provider in its closure behind an
edge whose `needed_by` the current phase has reached; the grant's `needed_by` is the
earliest such edge's. Every dependency's hash is in the consumer's (see Cache key), so
reaching a provider through others is as keyed as depending on it. The value is the
provider's package path joined with the product value (cache-managed) or the raw string
(user-managed); a command product is refused —
phase text runs it as `{{name}}`, authorized the same way. Allowed or not, each attempt
is traced `lua_ctx_product_access{target, provider, current_phase, needed_by, allowed,
reason}`.

## Cache key

A package's hash folds in its dependencies' hashes, sorted:
`BLAKE3("identity{opts}|dep_hash1|dep_hash2|…|shell …")`. Whatever a weak or reference-only
edge resolved to, at any depth, reaches every dependent: `c → mid → { product = "word" }`
splits `c`'s entry when two projects pick different `word` providers. Strong edges count
too — their spec is fixed, their references are not — and check waits for each
dependency's check. A bundle is no input: its own dependencies stand in for it, so a
bundle bump moves no entry.

`shell …` is the `DEFAULT_SHELL` a `STAGE`, `BUILD` or `INSTALL`, or a function `FETCH`, may
run scripts in: absent for one that has none, and for the platform's own shell. A value
counts as written, a project file it names by its content; a function without `DEPENDS` runs
first, and counts as the value it returns. One with `DEPENDS` can't run before they install, so
it counts by its source lines, what it captured and their hashes. **What it reads as it runs is
in no hash**—a changed file or variable rebuilds nothing—so read it outside, to be captured;
envy warns of `os.getenv`, `io.open` and `io.lines`, not of what `envy.run` prints. Checkouts
share all three, unless a `DEPENDS` function names `envy.PROJECT_ROOT`: capture the file's path
outside it instead.

## `envy product`

`envy product <name>` resolves this host's packages, extends the provider's closure to completion,
and prints the rendered value to stdout — a command quoted for the platform's shell, for
`eval`/`Invoke-Expression`, its program resolved as `envy bin` resolves it; scripts wanting
an argv read `--json`, or run it with `envy bin --product x`. A cache hit logs at DEBUG, so
`$(envy product x)` stays quiet; a lazy install still reports. A name `COMMANDS`
also declares still answers with the product: naming the product asks for it. A name only
`COMMANDS` runs fails, saying how it runs, or that it doesn't on this host. Running is `envy bin`'s, what deployed scripts call (see
`docs/commands.md`). With no argument it lists every platform's products, each name once,
as this host provides it if it does:
aligned `name  value  provider (user-managed)` rows on stderr (a command as declared; a function's result, or `(function)` off its platforms), or
with `--json` a `{ name: resolved_value }` object on stdout, a command as its argv array
(`null` where this host has no such command, since nothing validated what it names) —
which needs no install, since paths are recomputed from the providers' cache keys.
