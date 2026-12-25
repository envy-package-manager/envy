# envy.* Lua API Reference

Complete reference for the `envy.*` namespace available to spec scripts.

## Platform Constants

```lua
envy.PLATFORM      -- "darwin" | "linux" | "windows"
envy.ARCH          -- "arm64" | "x86_64"
envy.PLATFORM_ARCH -- e.g., "darwin-arm64", "linux-x86_64"
envy.EXE_EXT       -- "" on Unix, ".exe" on Windows
envy.PROJECT_ROOT  -- this project's dir, symlinks resolved; nil under `envy lua`
envy.IS_SUBPROJECT -- manifest scope: true when loaded by envy.subproject; false in the root,
                   -- --subproject included (that manifest is the root)
```

`PROJECT_ROOT` is the root of the project the code is written for. A manifest writes for its
own: a subproject's sees its own directory however the run was anchored, and so does the Lua
it defines—functions, modules it loads, a `source.fetch` or depot `FETCH` envy runs later.
A spec writes for the project being installed: spec top level, every phase and bundle
validation see the root manifest's directory—the cwd SETUP verbs and `DEFAULT_SHELL` run
in. Keep it out of `options` and cache-managed payloads: cache entries are shared across
projects.

## Shell Constants

```lua
ENVY_SHELL.BASH       -- Unix only; error on Windows
ENVY_SHELL.SH         -- Unix only; error on Windows
ENVY_SHELL.CMD        -- Windows only; error on Unix
ENVY_SHELL.POWERSHELL -- Windows only; error on Unix
```

Platform-incompatible shells throw at runtime; all constants exist on all platforms.

`CMD` runs a script as the batch file it reads like: `%%i` in `for`, delayed expansion only
after `setlocal enabledelayedexpansion`. With `check`, the first line to fail ends it with
that errorlevel—inside blocks too, though not a line that only closes one (`)`), continues
(`^`), leaves a quote open or ends in an `exit`. Give that a code: `tool || exit /b` ends with 0.

A manifest `DEFAULT_SHELL` overrides which shell every string verb and bare `envy.run`
uses (see `docs/architecture.md`). Bootstrap code always gets the platform built-in
instead: a package in any bootstrap closure (`DEFAULT_SHELL`/`PACKAGE_DEPOTS` `DEPENDS`,
`source.dependencies`), and manifest-state Lua — a manifest bundle's `source.fetch`, a
depot `FETCH`, the `SHELL` function itself. All of it runs before the manifest shell can
exist. Pass `shell = ENVY_SHELL.*` to `envy.run` to override per call.

---

## Logging

```lua
envy.debug(msg)  -- Decision narrative (shown with --verbose)
envy.info(msg)   -- Informational
envy.warn(msg)   -- Warning
envy.error(msg)  -- Error (does not throw)
envy.stdout(msg) -- Stdout, in order with the log lines; a failed write fails the command
```

`bin`, `activate`, `package`, `product` and `export` keep stdout for the tool or the value
they print: `envy.stdout`, `print` and `io.write` go to stderr there.

### DISPLAY (spec global)

Names what this instance of the spec is working on. Printed as the first thing in column
two of the package's progress rows and its outcome line — after the `[identity]` column,
before the bar or status. It never replaces the identity. A string, or a function of the
validated options, which is what a spec many packages share needs to tell its rows apart:

```lua
OPTIONS = { repo = { type = "string", required = true } }
DISPLAY = function(options) return options.repo end
-- [fi.github@r0] libusb/hidapi  42% [========>           ] 4.10MB/9.77MB
```

Resolved once, after `OPTIONS` validates. Returning `nil` is the same as omitting it. Must
be a single line of printable text: any control character — newline, tab, NUL, ESC — is an
error, because a row is one line whose width the live region counts. Padded to a column of
its own, so keep it short; a run with no work to do prints nothing at all on a TTY.

It also labels the package's cache directory, slugged to path-safe ASCII:
`packages/envy.github~nanoprintf-v0.5.4@r1/`. Never hashed, but part of the path—editing it
moves the entry, so the next run refetches (see `docs/cache.md`, "Keys").

---

## Command Execution

### envy.run(script, [opts]) → table

Execute shell script in phase context.

**Arguments:**
- `script` — string or array of strings (joined with newlines)
- `opts` — optional table:
  - `cwd` — working directory (default: phase's run_dir)
  - `env` — table of environment variable overrides
  - `shell` — `ENVY_SHELL.*` constant
  - `quiet` — suppress output (default: false)
  - `capture` — capture stdout/stderr (default: false)
  - `check` — throw on non-zero exit (default: true)
  - `interactive` — the script gets envy's stdin, and its output reaches stderr as written,
    so prompts work (default: false); one runs at a time. With `capture`, a prompt shows
    only once its line ends

**Returns:** `{ exit_code, stdout, stderr }`

**Failure** throws `envy.run: command failed (exit code N)` or `(terminated by signal N)`,
then the command and both streams—each cut to its first 50 and last 200 lines. Nothing is
printed unless the error goes uncaught.

**Products:** `{{name}}` in `script` is a product, rendered for this run's shell, `env` and
`cwd`; `{{{{x}}}}` is the text `{{x}}` (`docs/products.md`, "In phase strings"). Pass data
that may hold `{{` through `env`, never the script.

**Environment:** the pre-activation environment plus the `ENV` of every package the current phase's edges reach (see `docs/architecture.md`), then `env` on top. `env` drops non-string values and cannot unset. Lua's `os.getenv` reads the same pre-activation environment; `os.execute` and `io.popen` are unavailable, since they would spawn with the live one—use `envy.run` (`capture = true` replaces `io.popen`).

```lua
-- Simple command
envy.run("make -j$(nproc)")

-- With options
local result = envy.run("./configure --prefix=" .. install_dir, {
  cwd = "subdir",
  env = { CC = "clang" },
  capture = true
})
print(result.stdout)

-- Multi-line script
envy.run({
  "cmake -B build -G Ninja",
  "cmake --build build",
  "cmake --install build"
})

-- Probe system state without throwing
local res = envy.run("dpkg -l foo", { capture = true, check = false })
if res.exit_code ~= 0 then error("foo not installed") end
```

**Default cwd by phase:**
- FETCH: tmp_dir
- STAGE/BUILD/INSTALL: stage_dir (`work/stage/`), whatever the spec defines; string verbs
  too, and they find the fetched files at `../../fetch`
- SETUP pair CHECK/INSTALL: project_root

**Backgrounded processes:** `envy.run` returns when the shell exits, not when its
descendants do; output a backgrounded grandchild writes after that point is dropped.
Redirect it to a file to keep it — `cmd >log 2>&1 &` (bash/sh), `start /b cmd >log 2>&1`
(cmd), `Start-Process -RedirectStandardOutput log` (powershell).

**What a script leaves behind:** a phase script that fails takes everything it backgrounded
with it, bar what left its session (`setsid`); one that succeeds leaves it running. When a
signal ends envy (Ctrl-C, SIGTERM, SIGHUP, SIGQUIT), phase scripts and all they started are
killed outright; SETUP and `interactive` scripts get the signal and 2 s to clean up.
`kill -9` of envy runs no cleanup, but still ends every script and all it started, except:
- what a SETUP or `interactive` script put in other process groups, if the same kill hit that
  script too (`kill -9 -<group>`)
- on macOS, anything if every process named `envy` is killed at once (`killall -9 envy`)

**Terminal:** phase scripts have none — reading `/dev/tty` fails instead of waiting. SETUP
scripts keep envy's, so `sudo` can prompt; anything reading stdin needs `interactive`.

---

## File Operations

All relative paths resolve against phase's run_dir. An empty path (`nil` included) is an error, `envy.exists` too—never the run_dir itself; write `"."` for that.

### envy.copy(src, dst)
Copy file or directory recursively, as `cp -R` does; creates parent directories. A tree's symlinks stay links—even dangling, or pointing outside it—while a link named as `src` is followed. Merges into an existing directory, replacing files and links in the way. Copies are dated now: Python bytecode stays valid through `envy.move`, not a copy. A directory never copies into itself.

### envy.move(src, dst)
Move/rename file, link or directory; a file or link moves into an existing directory.

### envy.remove(path)
Delete file or directory recursively.

### envy.write(path, content, [opts])
Write `content` bytes untranslated, atomically—exec bit included; creates parent directories, closes the handle before returning. `opts.executable = true` adds the exec bits (a no-op on Windows); writing replaces the file, mode and all.

### envy.mkdir(path)
Create a directory and its parents; an existing directory is not an error.

### envy.exists(path) → bool
Check if path exists.

### envy.is_file(path) → bool
Check if path is regular file.

### envy.is_dir(path) → bool
Check if path is directory.

```lua
if not envy.exists("src") then
  envy.copy(fetch_dir .. "/upstream-src", "src")
end
envy.move("output/lib", install_dir .. "/lib")
envy.write(install_dir .. "/bin/tool", '#!/bin/sh\nexec "$(dirname "$0")/../lib/tool" "$@"\n',
           { executable = true })
```

---

## Vendoring

### VENDOR (spec global)

Which of the install directory a manifest copies out when it vendors this package. Absent
selects everything.

```lua
VENDOR = { "include/**", "LICENSE", "!include/internal/**" }
```

Same selector language as `envy.extract`'s `only`, down to the same code: an entry is
taken when the include list is empty or one pattern matches, and no `!` pattern does.
Validated when the spec loads, so a typo fails before anything is fetched.

Vendoring is requested by the *manifest* (`VENDOR_ROOT` and a `vendor` key on a `PACKAGES`
entry---`true`, a destination path, or `{ path, auto_sync }`), never by the spec; see
`docs/architecture.md`. Only cache-managed packages can be vendored.

---

## Archive Extraction

### envy.extract(archive_path, dest_dir, [opts]) → int

Extract single archive; returns file count.

**Options:**
- `strip` — components to strip from paths (default: 0)
- `only` — archive-relative paths or globs naming the entries to extract (omit for
  everything). A path takes that entry; a directory takes its whole subtree. A leading
  `!` excludes instead, and an exclusion always beats an inclusion. Matched *after*
  `strip`. Unselected entries are never decompressed to disk. An *inclusion* matching
  nothing is an error (it is a typo); an exclusion matching nothing is not. A malformed
  pattern, an empty list and a bare `"!"` are all errors; a selected hard link needs its
  target selected too.

Glob syntax: `*` (any run) and `?` (one char) stay inside one component, `**` spans
components, `[a-z]`/`[!a-z]` are classes (`[*]`, `[?]`, `[[]` for literals). Case-sensitive
everywhere, so one spec behaves the same on every platform. This is the one selector
language in envy — `only` here and a spec's `VENDOR` list are the same thing, parsed and
matched by the same code.

```lua
envy.extract(fetch_dir .. "/source.tar.gz", ".", { strip = 1 })
envy.extract(fetch_dir .. "/llvm.tar.xz", ".", { strip = 1, only = { "bin/clang-*" } })
envy.extract(fetch_dir .. "/sdk.tar.gz", ".", { only = { "**", "!docs/**", "!**/*.pdb" } })
```

### envy.extract_all(src_dir, dest_dir, [opts])

Extract all archives in directory; loose (non-archive) files are copied, directories left
(a default or table `STAGE` copies those too, whole; `only` matches their names). Files go
in name order, a later one overwriting an earlier one's paths. Archives are known by extension
(`.zip`, `.7z`, `.tar.*`, bare `.gz`, …), not content, so a `.jar` or `.whl` payload stays
whole. Same options as `envy.extract`, plus `archives`: filename globs that unpack whatever
the extension (`"*.pack"`), or with `!` keep an archive whole (`"!docs.zip"`); an inclusion
matching no file is an error. `only` spans the whole directory (matching loose files by
filename), so one entry per archive is enough to satisfy the list.

```lua
-- Take just the requested tools out of a 10 GB toolchain tarball; leave the rest packed.
local want = {}
for _, tool in ipairs(options.tools) do want[#want + 1] = "bin/" .. tool .. envy.EXE_EXT end
envy.extract_all(fetch_dir, stage_dir, { strip = 1, only = want })

-- A CMSIS-Pack is a zip by another name; a helper forwards archives from its options.
envy.extract_all(fetch_dir, stage_dir, { archives = { "*.pack" }, only = { "Include/**" } })
```

A misspelled tool name fails here, at stage, instead of surfacing later as a missing file
in `INSTALL`—which is why an assembled `only` list beats a broad glob for option-driven
selections.

---

## Fetch Operations

### envy.fetch(source, opts) → string|table

Download files to destination.

**source formats:**
- `"https://example.com/file.tar.gz"` — URL string
- `{ source = "...", sha256 = "...", post_data = "..." }` — single spec with optional hash and POST body
- `{ { source = "..." }, { source = "..." } }` — array of specs

**spec fields:**
- `source` — required URL, or a local path: relative to the phase's run_dir here (in `FETCH`, tmp_dir), beside the spec when `FETCH` declares or returns it. A `file://` URL is percent-decoded; a plain path is taken as written, `#`, `?` and `%` included. A local directory is copied whole, its symlinks as links
- `sha256` — optional hash for verification; empty is an error, as is one on a git source
- `ref` — required for git URLs: full commit sha, or an advertised branch/tag name
- `submodules` — git only: `true` for every submodule, `{ selectors }` by root-relative path (`!` excludes), or `function(sm)` returning a boolean per submodule found (`sm.name`, `.path`, `.url`, `.sha`); false prunes its subtree
- `post_data` — optional form-urlencoded body; triggers HTTP POST (HTTP/HTTPS only)
- `dest` — optional override for the saved filename, else the decoded last component of the URL's path. Names are compared without case on every platform: `FETCH` refuses a collision, `envy.fetch` saves the second as `name-2.ext`

**opts:**
- `dest` — required, destination directory; relative to the phase's run_dir. A git source's own directory in it must be new or empty

**Returns:** basename(s) of downloaded files.

```lua
-- Single file
local name = envy.fetch("https://example.com/file.tar.gz", { dest = tmp_dir })

-- With hash verification
envy.fetch({ source = url, sha256 = "abc123..." }, { dest = tmp_dir })

-- Multiple files (parallel download)
local files = envy.fetch({
  { source = url1, sha256 = hash1 },
  { source = url2, sha256 = hash2 }
}, { dest = tmp_dir })

-- POST request (for license-gated downloads)
envy.fetch({
  source = "https://example.com/download/file.pkg",
  sha256 = hash,
  post_data = "accept_license=yes"
}, { dest = tmp_dir })

-- Dest override (URL has no usable basename)
envy.fetch({
  source = "https://cipd.example.com/dl/pkg/+/git_revision:" .. ref,
  dest = "pkg.zip"
}, { dest = tmp_dir })
```

### envy.commit_fetch(files)

Move verified files from tmp_dir to fetch_dir. FETCH phase only. Names are relative to tmp_dir and may nest (`sub/a.txt`); an absolute one or one that leaves it is an error. On Windows each file must be released first (see architecture.md, fetch); one still open in this envy (an unclosed `io.open`) fails at once. Commit all a build needs: `envy export` of a package without `EXPORTABLE` archives fetch_dir alone.

**files formats:**
- `"filename"` — single file, no hash check
- `{ filename = "...", sha256 = "..." }` — single file with hash
- `{ "file1", "file2" }` — array of filenames
- `{ { filename = "...", sha256 = "..." }, ... }` — array with hashes

```lua
FETCH = function(tmp_dir, options)
  envy.fetch(url, { dest = tmp_dir })
  envy.commit_fetch({ filename = "file.tar.gz", sha256 = expected_hash })
end
```

### envy.verify_hash(file_path, expected_sha256) → bool

Verify file SHA256 hash; returns true if match, false otherwise. Relative paths resolve against the phase's run_dir.

```lua
if not envy.verify_hash(file, hash) then
  error("Hash mismatch!")
end
```

---

## Paths

Every path envy hands a spec — phase arguments, `envy.package`, `envy.product`,
`envy.path.*`, `envy.abspath`, depot `ctx.tmp_dir`/`ctx.deps` — uses the platform's
own separator throughout. envy assembles paths from a cache root, manifest text and
Lua fragments, any of which may be spelled either way, so joining alone would
otherwise yield `C:/cache/pkg\file`. Two APIs naming the same location always agree
on spelling: `envy.product("jf")` equals `envy.path.join(envy.package(provider), "jf")`
exactly. Phase directory arguments end in a separator; `envy.package` does not.

Archive entry paths (`envy.extract`'s `only` patterns) stay forward-slash on every
platform, matching the archive formats themselves.

---

## Dependency Access

### envy.package(identity) → string

Get the installed package path of a declared dependency. `identity` matches fuzzily:
exactly, or by name, `namespace.name`, or `name@revision`.

**Requirements:**
- Caller must declare `identity` in its own `DEPENDENCIES` — a *direct* edge. A provider
  reached only through a dependency of a dependency is refused.
- Access must occur at or after that edge's `needed_by` phase
- The dependency must be cache-managed: a user-managed package has no path, only host
  state, so asking for one is an error

```lua
DEPENDENCIES = { { spec = "arm.gcc@v2", source = "gcc.lua" } }   -- needed_by = build

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  local gcc = envy.package("arm.gcc@v2")
  envy.run("./configure --prefix=" .. install_dir .. " CC=" .. gcc .. "/bin/arm-none-eabi-gcc")
end
```

### envy.product(name) → string

Get a named product value from the spec's own `PRODUCTS` (before INSTALL, where INSTALL
will put it) or from a provider in its dependency closure. A provider's name resolves
from an explicit `product =` on a dependency entry or, failing that, from the
project-wide product registry; the provider must sit behind an edge whose `needed_by`
has been reached — the edge drove it through install, and its hash is in yours.

```lua
DEPENDENCIES = {
  { spec = "corp.python@v3", source = "python.lua", needed_by = "build" },
}
BUILD = function(...)
  local python = envy.product("python_path")  -- registry names the provider, edge allows it
  envy.run(python .. " setup.py build")
end
```

Works inside a `source.fetch` function too: `source.dependencies` entries are wired
with `needed_by = spec_fetch` before the fetch function runs, so their products are
readable there. A command product (`docs/products.md`) has no path; `envy.product` refuses
it, naming the `{{name}}` that runs it from phase text.

A `source.fetch` closure lives in the declaring file's interpreter but runs as the spec
it declares: that spec's `source.dependencies` are the edges `envy.package` and
`envy.product` authorize against, and `options` is the entry's own, not the declarer's.
Declaring file, identity and options together key the spec cache entry, so two option
variants of one entry fetch separately. Sibling fetches serialize on the declaring
state's lock.

Everything committed becomes the spec directory, not just `spec.lua` — name a directory
to bring a whole subtree — so `envy.loadenv` and `require` reach the siblings at load.

```lua
{ spec = "corp.tool@r1", options = { channel = "beta" }, source = {
    dependencies = { { spec = "tools.jfrog-cli@r1", source = "jfrog.lua" } },
    fetch = function(tmp_dir, options)                       -- options.channel = "beta"
      envy.run(envy.product("jf") .. " rt dl specs/" .. options.channel .. " " .. tmp_dir)
      envy.commit_fetch({ "spec.lua", "lib" })               -- both land in the spec dir
    end } }
```

A spec's `source` table is legal only where the closure can be found again when the spec
is fetched: a spec's `DEPENDENCIES`. A manifest `PACKAGES` entry rejects it (a manifest
package has no parent spec whose Lua state would hold the function), and so do a
`source.dependencies` entry (its declarer's state loads only once it is installed) and a
`weak = {...}` fallback (the lookup reads an entry's own `source`, never the tables nested
under it). All say so at parse rather than failing at fetch time. A *bundle's* custom
fetch is the looser case — legal in every declaration shape, including inline on a
`PACKAGES` entry, because a manifest-declared bundle runs its fetch in the manifest's own
state; see `docs/bundles.md`.

Every `source.dependencies` entry must be a strong reference (`spec` + `source`). The
weak pass runs only at a resolution barrier, after every spec_fetch — including that of
the consumer whose fetch function is waiting — so nothing weak can be ordered in time.
The same applies to the whole closure: a fetch dependency and its own dependencies run
their phase ladders during resolution, so none of them may hold a weak reference
either.

### envy.loadenv_spec(identity, module) → table

Load Lua file from declared dependency into sandboxed environment.

**Arguments:**
- `identity` — dependency identity (supports fuzzy matching: `"helpers"` matches `"acme.helpers@v1"`)
- `module` — module path using Lua dot syntax (e.g., `"lib.common"` → `lib/common.lua`)

**Returns:** What the module returned, if it returned a table — as `require` gives it. A
module that returns nothing hands back the globals it assigned; anything else is an error
naming the module. A module out of a bundle sees `ENVY_BUNDLE`, its `alias` `nil`.

**Requirements:**
- Must be called within phase function (not global scope)
- Caller must declare `identity` directly, same rule as `envy.package`
- Access must occur at or after that edge's `needed_by` phase
- `module` is dot syntax naming a file inside the dependency: no leading or trailing
  `.`, no `..`, no `/` or `\`

```lua
DEPENDENCIES = {                       -- the bundle itself: `bundle` plus its own source
  { bundle = "acme.toolchain@v1", source = "git://github.com/acme/specs",
    ref = "a1b2c3d4...", needed_by = "fetch" },   -- build (the default) would be too late
}

FETCH = function(tmp_dir, options)
  -- Fuzzy match: "toolchain" matches "acme.toolchain@v1"
  local helpers = envy.loadenv_spec("toolchain", "lib.common")
  local url = helpers.build_url(options.version)
  return { source = url }
end
```

**Error conditions:**
- Called at global scope → error (must be in phase function)
- Undeclared (or only transitively reachable) dependency → error
- `needed_by` phase not reached → error
- Module path that is not plain dot syntax → error naming the module and the dependency
- File not found → error
- Lua parse/execution error → error

### envy.loadenv_bundle(alias, module) → table

Load Lua from a bundle at manifest scope, materializing the bundle first. Manifest scope
only — a spec reaches a bundle it declared with `envy.loadenv_spec`.

**Arguments:**
- `alias` — key of the `BUNDLES` table of the calling file; a subproject resolves its own
- `module` — module path using Lua dot syntax, same rules as `envy.loadenv_spec`

**Returns:** the module, same rule as `envy.loadenv_spec`. The module sees `ENVY_BUNDLE`,
`alias` included, and reads the globals of the file that loaded it — a subproject's
`VENDOR_ROOT` and `envy` included, not only `_G`'s.

The bundle is fetched during the manifest's own global scope, earlier than the engine
fetches bundles, so a helper's entries can go straight into `PACKAGES`. Declare the alias
above the call: a manifest is read top to bottom. A bundle directory is read where it
stands, whatever its namespace; an archive or a remote lands in the cache, where the
bundle's own package finds it already complete.

```lua
BUNDLES = { tools = { identity = "acme.specs@r1",
                      source = "https://github.com/acme/specs.git", ref = "a1b2c3d4..." } }

local gh = envy.loadenv_bundle("tools", "lib.github")

PACKAGES = {                             -- an entry parses exactly as a literal one does,
  gh.repo("libb64", "libb64/libb64"),    -- so its `bundle` names an alias of this manifest
  gh.repo("hidapi", "libusb/hidapi"),
}
```

**Error conditions:**
- Called anywhere but manifest scope → error pointing at `envy.loadenv_spec`
- Alias absent from the calling file's `BUNDLES` → error naming the alias and the file
- Custom-fetch bundle → error: its fetch needs a phase to run in
- Module path, missing file, parse/execution error → as `envy.loadenv_spec`

### ENVY_BUNDLE

Set in a module loaded out of a bundle, so it can name the bundle it came from without
being told twice. `nil` otherwise — in a manifest, a spec, and anything `envy.loadenv`
reached, a sibling beside a bundled module included: it is always the bundle the loader
resolved, never one inherited from the file that loaded it. A bundled spec names a
sibling spec with `bundle = true` instead (`docs/bundles.md`).

| Field | |
|---|---|
| `identity` | the bundle's identity |
| `alias` | what the calling file called it; `nil` under `envy.loadenv_spec`, which resolves by identity |
| `root` | the bundle's materialized root |

```lua
-- lib/github.lua, inside bundle acme.specs@r1
local M = {}
function M.repo(name, repo, ref)
  return { spec = "acme.github@r0", bundle = ENVY_BUNDLE.alias,
           options = { repo = repo, ref = ref } }
end
return M
```

### envy.loadenv(module) → table

Load Lua file relative to current file into sandboxed environment.

**Arguments:**
- `module` — module path using Lua dot syntax (e.g., `"lib.utils"` → `lib/utils.lua`)

**Returns:** the module, same rule as `envy.loadenv_spec`.

**Differences from `require()`:**
- Path is relative to current file (not cwd)
- Always reloads (no caching)

```lua
-- helpers.lua (same directory as spec)
local helpers = envy.loadenv("helpers")
local version = helpers.DEFAULT_VERSION

-- lib/utils.lua (subdirectory)
local utils = envy.loadenv("lib.utils")
```

### envy.subproject(dir) → table

Load a subproject's `envy.lua` into a sandboxed environment. Manifest scope only.

**Arguments:**
- `dir` — the directory holding the subproject's `envy.lua`, relative to the calling manifest

**Returns:** Table of all globals the subproject assigned, `PACKAGES` and `BUNDLES` included.
`sub.PROJECT_ROOT` reads the subproject's directory without being one of them, so copying the
table with `pairs` takes only what the subproject wrote.

Unlike `envy.loadenv`, a subproject's declarations stay tied to the file that wrote them:
relative `source` paths resolve against its directory, and a `bundle = "alias"` resolves
against *its* `BUNDLES` — so re-exporting `BUNDLES` is unnecessary. Inside, `envy.PROJECT_ROOT`
is the subproject's own directory and `envy.IS_SUBPROJECT` is true; functions it defines keep
both when the superproject calls them. Its `envy` is its own: writes to it stay in the
subproject. A spec it hosts but never declares is reached through `sub.PROJECT_ROOT`. Entries
a helper returns belong to whoever splices them in—relative paths and bundle aliases resolve
there—so a helper builds its paths from `envy.PROJECT_ROOT`.

```lua
-- superproject envy.lua
local sub = envy.subproject("src/firmware-common")
PACKAGE_DEPOTS = sub.PACKAGE_DEPOTS                  -- other globals are yours to merge
PACKAGES = envy.extend(sub.PACKAGES, {
  sub.nodejs{ version = "24.22.3" },                 -- a helper the subproject offers
  { spec = "fi.armgcc@r1", source = sub.PROJECT_ROOT .. "/envy/fi.armgcc.lua",
    options = { version = "15.2.rel1" } },
})

-- src/firmware-common/envy.lua
function nodejs(options)                             -- PROJECT_ROOT: this file's, always
  return { spec = "fi.nodejs@r0", source = envy.PROJECT_ROOT .. "/envy/fi.nodejs.lua",
           options = options }
end
if not envy.IS_SUBPROJECT then                       -- the superproject pins its own
  envy.extend(PACKAGES, { { spec = "fi.armgcc@r1", source = "envy/fi.armgcc.lua" } })
end
```

The subproject's header is inert but for one check: pinning a newer `@envy version` than the
root manifest is an error (bootstrap already chose the binary), any other mismatch warns. See
the bootstrap boundary in `docs/commands.md`. Cycles error; nesting is fine. Splitting one
project across files is `envy.loadenv`'s job.

**Error conditions:**
- Called from a spec (not a manifest) → error (`envy.subproject` is not installed there)
- `dir` is a file → error; no `envy.lua` in it → error naming both the argument and the resolved path
- Subproject cycle → error listing the chain
- Subproject requires a newer envy than the root pin → error
- Subproject assigns a global `PROJECT_ROOT` → error; envy sets it on the returned table

**When to use which:**
- `envy.subproject(dir)` — Compose a manifest from a subproject's (paths and aliases follow the subproject)
- `envy.loadenv(module)` — Load helpers from same project/bundle (relative to current file)
- `envy.loadenv_spec(identity, module)` — Load from declared dependency bundle (validates dependency graph)
- `envy.loadenv_bundle(alias, module)` — Manifest scope: load from a `BUNDLES` alias, materializing it first
- `require(module)` — Standard Lua module loading (uses package.path, cwd-relative)

---

## Path Utilities

### envy.path.join(...) → string
Join path components. A lone component comes back trimmed, like `trim`.

### envy.path.trim(path) → string
Drop trailing separators, keeping a root (`/`, `C:\`). envy's directories end in a
separator for `..`; env values usually want the bare path.

### envy.path.basename(path) → string
Extract filename with extension.

### envy.path.dirname(path) → string
Extract parent directory.

### envy.path.stem(path) → string
Extract filename without extension.

### envy.path.extension(path) → string
Extract file extension (with dot).

```lua
local p = envy.path.join(stage_dir, "bin", "tool" .. envy.EXE_EXT)
local ext = envy.path.extension("archive.tar.gz")  -- ".gz"
ENV = function(pkg_dir, pkg_state_dir)  -- go prints these back; "/src" appends cleanly
  return { GOROOT = envy.path.trim(pkg_dir), GOPATH = envy.path.join(pkg_state_dir) }
end
```

---

## Structured Data

### envy.json.decode(text) → any · envy.toml.decode(text) → table
### envy.json.read(path) → any · envy.toml.read(path) → table
### envy.json.encode(value, [opts]) → string · envy.toml.encode(table) → string
### envy.json.write(path, value, [opts]) · envy.toml.write(path, table)
### envy.json.array([t]) → t · envy.toml.array([t]) → t

Documents decode to plain Lua: objects/tables → tables, arrays → sequences tagged with a shared metatable, integers stay integers, floats stay floats. JSON `null` → `nil`—interior nulls re-encode as `null`, trailing ones and null members vanish. TOML date-times → RFC 3339 strings (`"1979-05-27T07:32:00Z"`), and encode back as strings. Decoding is strict—RFC 8259 numbers and UTF-8 (BOM skipped), TOML 1.1 via tomlc17—and errors name the function, file, and line: `envy.toml.read: cfg.toml: (line 3) missing value`.

Encoding is deterministic: keys sorted bytewise, floats in shortest round-trip form (`1.0` stays a float), strings checked as UTF-8. A table is an array when tagged (decoded, or `array(t)`) or keyed exactly `1..n`; an empty untagged table is an object, so `array()` spells an empty array. TOML puts a table's own keys first, then `[tables]` and `[[arrays of tables]]`; JSON pretty-prints with `opts.indent` (0–10). Cycles, functions, mixed or sparse keys, and JSON inf/nan raise errors naming the path (`at deps.zlib[2]`). `write` adds JSON's trailing newline, creates parent directories, and replaces the file atomically; relative paths resolve like `envy.copy`'s. Every walk uses a heap stack, never C recursion: JSON nests until Lua's stack limit (~1M arrays); tomlc17 caps TOML input at 30 brackets or braces and 10-part keys, ≤16384 entries per table or array.

```lua
local e = envy.toml.read(channel_toml).pkg["rust-std"].target[target]  -- .xz_url, .xz_hash
INSTALL = function(install_dir)
  envy.json.write(envy.path.join(install_dir, "settings.json"),
                  { ["editor.tabSize"] = 2, ["files.exclude"] = {} }, { indent = 2 })
  envy.toml.write(envy.path.join(install_dir, ".cargo", "config.toml"),
                  { build = { jobs = 8, rustflags = envy.toml.array() } })
end
```

---

## Phase Context

There is no `ctx` object: directories arrive as phase-function parameters, and everything
else is on `envy.*`. The functions that need to know *who* is running read a thread-local
context C++ installs for the phase's duration:

```cpp
phase_context_guard ctx_guard{ &eng, p, L, run_dir, lock };
// Lua called from here can use envy.run(), envy.package(), envy.product(), ...
```

It carries the package (dependency-edge validation for `envy.package`/`envy.product`/
`envy.loadenv_spec`), the engine, the run directory (default cwd), the cache entry lock
(`envy.commit_fetch`), and whether this is bootstrap Lua that must use the built-in shell.
A custom fetch runs with the *child's* package and the *declaring* file's `lua_State`, so
its edges are the child's `source.dependencies`.

Functions requiring context throw if called outside phase execution.

```lua
BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.run("./configure --prefix=" .. install_dir)   -- cwd defaults to stage_dir
  envy.run("make -j")
end
```
