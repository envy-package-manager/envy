# Envy Architecture

## Project Manifests

All script-global variables are uppercase: manifests export `PACKAGES`, plus optional `BUNDLES`, `DEFAULT_SHELL`, `PACKAGE_DEPOTS` and `COMMANDS`; specs declare `IDENTITY`, `FETCH`, `STAGE`, `BUILD`, `INSTALL`, `SETUP`, `DEPENDENCIES`, `BUNDLES`, `PRODUCTS`, `OPTIONS`, `PLATFORMS`, `DISPLAY`, `USER_MANAGED`, `EXPORTABLE`, `ENV` and `VENDOR`. Any other all-caps global a spec defines is an error—`EVN = {…}` must not silently drop its environment; keep upper-case helpers `local` (`local HASHES = {…}`).

**Syntax:** every `PACKAGES` entry is a table—there is no bare-string shorthand—naming a `spec` plus exactly one of `source` or `bundle`, and any of `sha256`, `ref`, `submodules`, `options`, `platforms`, `needed_by`, `product`, `setup`, `vendor`. Every other key is an error: a key envy does not read is a key that silently does nothing, and a misspelled `sha256` must not quietly disable verification.

**Platform-specific packages:** Manifests are Lua scripts—use conditionals and `envy.extend()` to combine common and OS-specific package lists.

**Composition:** `envy.subproject(dir)` runs a subproject's `envy.lua` in a sandbox and returns its globals plus `PROJECT_ROOT`; its entries keep anchoring relative paths and bundle aliases on the subproject's directory, and inside it `envy.PROJECT_ROOT` is that directory and `envy.IS_SUBPROJECT` is true, so a standalone-only branch can gate on it. Subproject headers are inert—see the bootstrap boundary in `docs/commands.md`.

```lua
-- project/envy.lua
local common = {
    {  -- Declarative remote with verification and options
        spec = "arm.gcc@v2",
        source = "https://github.com/arm/specs/gcc-v2.lua",
        sha256 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        options = { version = "13.2.0", target = "arm-none-eabi" },
    },
    {  -- Git repository
        spec = "vendor.openocd@v3",
        source = "git://github.com/vendor/openocd-specs.git",
        ref = "a1b2c3d4e5f6...",  -- Commit SHA
        options = { target = "arm" },
    },
    {  -- A spec whose SETUP pair this host opts into; a custom fetch is declared by
       -- the spec that needs it, never here: a manifest entry has no Lua state anything
       -- could find the closure in again, so `source = { fetch = ... }` is rejected.
        spec = "corporate.toolchain@v1",
        source = "https://corp.example/specs/toolchain.lua",
        sha256 = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08",
        setup = { "license" },
    },
    {  -- Project-local (development): read in place, never cached
        spec = "local.wrapper@v1",
        source = "./envy/specs/wrapper.lua",
        options = { base = "arm.gcc@v2" },
    },
}

local darwin_packages = {
    { spec = "envy.homebrew@v4", source = "specs/homebrew.lua" },
}

local linux_packages = {
    { spec = "system.apt@v1", source = "specs/apt.lua", platforms = { "linux" } },
}

PACKAGES = envy.PLATFORM == "darwin" and envy.extend(common, darwin_packages)
        or envy.PLATFORM == "linux" and envy.extend(common, linux_packages)
        or common
```

**Field semantics:**
- `spec` — the identity this entry declares; the spec file's own `IDENTITY` must match it
- `source` — URL (http/https/s3/ftp/git/file) or a path relative to the declaring file; a
  local path is loaded in place and never enters the cache. `ssh://…` and `user@host:path` are
  git, with or without `.git`
- `ref` — required for git sources: a full commit sha (the pin; `envy git-resolve` makes one) or an
  advertised branch/tag name. Short shas and expressions (`HEAD~1`) are errors—neither fetches shallow
- `submodules` — git sources only: `true` takes every submodule, `{ selectors }` picks by
  root-relative path (`!` excludes, envy's one selector language). Recursive; part of the cache
  key, so the predicate form is `FETCH`'s and `envy.fetch`'s alone
- `sha256` — expected hash (**optional**, permissive by default; a future strict mode will
  require it for non-`local.*`). On a local path it makes the entry verified *and* cached
- `options` — spec configuration, passed to every phase function and hashed into the
  package key; two option sets of one identity are two packages
- `platforms` — the hosts this entry applies to (`"linux"`, `"darwin-arm64"`); a
  non-matching entry is dropped before anything is interned. Names are checked, in
  bundles too: `darwin`, `linux` or `windows`, optionally `-x86_64`/`-arm64`; anything
  else (`posix`, `all`, `macos`) fails the load
- `setup` — names of the spec's `SETUP` pairs to run on this host (never hashed)
- `bundle` — a `BUNDLES` alias or an inline declaration; excludes `source`. In a bundled
  spec's `DEPENDENCIES`, `true` names its own bundle (`docs/bundles.md`)
- `product` — treat this entry as the provider of a named product (`docs/products.md`)
- `needed_by` — the phase of the *dependent* an edge blocks; meaningful on a spec's
  `DEPENDENCIES` entries, where the dependent exists

Dependencies are declared by specs, in `DEPENDENCIES`; a manifest entry names direct
needs only:
- **Strong:** `spec` plus a `source` (or `bundle`) — interned and started immediately
- **Weak:** a query plus a `weak = { ... }` fallback, spawned only if nothing matches
- **Reference-only:** a query with neither `source` nor `weak`; some other package must
  provide it, or resolution fails after convergence
- **Fetch prerequisites:** `source.dependencies` of a custom fetch. Strong only, and
  always needed by the declarer's `spec_fetch`, so they may not carry `needed_by`

**One package per (identity, options):** the key holds no source, so every declaration of
one key must agree on what to fetch. A provable disagreement—different URL, `sha256`,
path, `ref`, or bundle—is an error naming both declaring files. Two custom fetch closures
are undecidable: the first wins and warns, unless both are copies of one declaration (an
alias named twice), which is silent. Different options are different packages, always.

### Package Depots

`PACKAGE_DEPOTS` lists sources of prebuilt `.tar.zst` artifacts consulted during the import phase; hits skip fetch/build. Entries are URI strings (Lua-computable) or `{ DEPENDS, FETCH }` tables whose `FETCH(ctx)` returns depot manifest text, a path to it, or an entries table (`{ url=, sha256= }`); `DEPENDS` names manifest packages needed to run `FETCH` (Artifactory CLI, internal tooling). A relative path—to an index, or to an archive an index or entry names—is the project's; one `FETCH` returns is in `ctx.tmp_dir`.

```lua
PACKAGE_DEPOTS = {
  "https://cdn.example.com/depot-" .. envy.PLATFORM_ARCH .. ".txt",
  {
    DEPENDS = { "tools.jfrog@v2" },
    FETCH = function(ctx)
      local out = ctx.tmp_dir .. "/depot.txt"
      envy.run(ctx.deps["tools.jfrog@v2"].pkg_path .. "/bin/jf rt dl depots/prod.txt " .. out)
      return out
    end,
  },
}
```

Semantics: all depot manifests merge into one flat index before any import proceeds (order irrelevant—cache keys are hash-unique; duplicate keys keep the first, differing SHA256 warns). Fetching is lazy: a single-step `#depot` engine task starts on the first cache miss, which waits for it before taking its entry's lock—two envys needing each other's tools would else wait on each other. `DEPENDS` closures join the graph, flagged depot-bootstrap, as that task starts—they always source-build (breaks circularity), may hold no weak reference the project's own graph has not resolved, and answer no other package's. URI download failures warn and degrade to source builds; a failed `DEPENDS` build or throwing `FETCH` is fatal. An import is whole or nothing: extracted into `work/import/`, its `pkg/` or `fetch/` renamed into place only once complete; a SHA256 mismatch (`depot_check` traces `sha_mismatch`) or a corrupt or truncated archive (`import_failed`) leaves nothing and builds from source—but a symlink the host cannot create fails the package, since a source build makes the same link. `--ignore-depot`/`ENVY_IGNORE_DEPOT` skips the task entirely (no deps spawn). Depot config is never hashed.

**Archive trailer:** every `.tar.zst` envy writes (`envy export`) ends in a 32-byte zstd skippable frame stating its regular files and their bytes—little-endian magic `0x184D2A55`, payload size 24, files, bytes, tag `envytot1`. zstd decoders step over it; trailing, so magic sniffers (GNU tar) still see zstd. Extraction reads it to count against known totals without decompressing.

**Archive dates:** one key's archive is the same bytes whoever built it—entries sorted by name, no owner, no build date, modes 0755 or 0644 by the owner's exec bit, all a tree hash sees of one: the rest is the builder's umask or a read-only cache's, so a file made 0600 on purpose leaves as 0644. A file no newer than the newest entry envy extracted (`STAGE`, `envy.extract`, `envy.extract_all`) keeps upstream's date, so the bytecode a Python distribution ships stays valid; later files, directories and links take that newest date, never older than what they came from. A package envy extracted nothing for has no dates. Zip dates name no zone and are read as UTC. Bytecode a build compiles from sources it also wrote (`pip install`) records build dates: compile with `SOURCE_DATE_EPOCH` set, or `--invalidation-mode checked-hash`.

Root manifest only, but never an error: a subproject's `PACKAGE_DEPOTS` is inert—never fetched, its `DEPENDS` never built—until the root adopts it. Adopting trusts the depot's artifacts; merge freely (`PACKAGE_DEPOTS = envy.extend({}, a.PACKAGE_DEPOTS, b.PACKAGE_DEPOTS)`).

## Shell Configuration

Manifests can specify a `DEFAULT_SHELL` global to control how `envy.run()` executes scripts across all specs. This enables portable build scripts in custom languages without requiring pre-installed interpreters.

**Built-in shells (constants):**
- `ENVY_SHELL.BASH` — POSIX bash (default on macOS/Linux)
- `ENVY_SHELL.SH` — POSIX sh
- `ENVY_SHELL.CMD` — Windows cmd.exe
- `ENVY_SHELL.POWERSHELL` — Windows PowerShell (default on Windows)

**Custom shells (table):**
- **File mode:** `{file = "/path/to/interpreter", ext = ".ext"}` or `{file = {"/path/to/exe", "--arg"}, ext = ".tcl"}`
  - Script written to temp file with extension, path passed as final argument
  - Shorthand: `file = "/path"` expands to `file = {"/path"}`
- **Inline mode:** `{inline = {"/path/to/exe", "-c"}}`
  - Script content passed as final argument (no temp file)

**Dynamic shell selection (function):** takes no arguments; returns a constant or custom-shell table. Wrap it in `{DEPENDS, SHELL}`—mirroring `PACKAGE_DEPOTS`—to name an envy-managed interpreter. `DEPENDS` lists identities from `PACKAGES`, installed before the first verb that might need the shell; `SHELL` must then be a function, since only a function is evaluated late enough to name a package.

```lua
DEFAULT_SHELL = {
  DEPENDS = { "py.python@v3.11" },
  SHELL = function() return {inline = {envy.product("python3"), "-c"}} end,
}
```

**Use case:** Express all build scripts in a custom language (Python, Tcl, Ruby) without assuming it's pre-installed. `{{name}}` expands before any shell runs, a custom one included; there only path products and escapes do, its quoting being unknown.

**Semantics:**
- Value forms (constant, custom table) resolve at manifest load; a function is evaluated once, by a single-step `#default_shell` engine task mirroring `#depot`—it starts on the first request that needs it, its edges hold it until `DEPENDS` is installed, and it publishes the result for the run. Evaluating at load is impossible—no package exists yet to own the interpreter dependency.
- **Bootstrap-shell rule:** the platform built-in is used wherever the manifest shell cannot exist yet—no package context at all, a package in *any* bootstrap closure (`DEFAULT_SHELL` `DEPENDS`, `PACKAGE_DEPOTS` `DEPENDS`, `source.dependencies`), and any Lua running in the manifest state (a manifest bundle's `source.fetch`, a depot `FETCH`, the `SHELL` function itself). One rule, not three carve-outs: bootstrap work runs before the shell exists, and evaluating the shell needs the manifest's single non-recursive Lua lock, so it can never nest inside itself. Bootstrap specs need no annotation—membership is enough. A value form exists from the start, so every package gets it.
- **In the hash:** a package that may run scripts is keyed by its shell (`docs/products.md`, Cache key). A function without `DEPENDS` therefore runs for any command that needs such a hash, cache hits included, and fails it by throwing; a phase's or SETUP pair's scripts hand the shell and its key to any envy they run (`ENVY_RUN_SHELL`), whatever the form, since their `ENV` may change what `DEFAULT_SHELL` reads. An envy the function runs that needs the shell too fails instead of asking it again. Membership decides which one that is, so a function `DEFAULT_SHELL` marks `PACKAGE_DEPOTS`' `DEPENDS` up front, depot consulted or not, and loads the whole manifest's specs whatever was asked for.
- Lazy: `DEPENDS` starts on the first request for a shell. Whatever might run one waits for it before taking a lock, as for the depot: a cache miss with a string or function verb or a selected SETUP pair among its dependencies (unless an `EXPORTABLE` depot archive is its payload), a SETUP pair about to install. When that archive proves to be no payload—unusable, or only a `fetch/`—the package gives up its lock, waits for the shell, and looks its entry up again: another envy may have built it. One with a `needed_by = "import"` edge waits first: that dependency's pairs run while it holds the lock. Its failure fails only what then uses it. All cache hits, `envy install --sync-only` or a bare `envy product` listing never fetch the interpreter, unless a custom fetch runs a script. `DEPENDS`' specs load during resolution regardless, so a bad identity still fails early.
- `DEPENDS` is a strong-only closure, like `source.dependencies`; a weak reference in it is an error. `DEPENDS` without a function `SHELL` is rejected.
- Root manifest only: a subproject that declares `DEFAULT_SHELL` is an error unless the root adopts the value—see the bootstrap boundary in `docs/commands.md`.
- The function authorizes against a synthetic consumer, `envy.DEFAULT_SHELL@v1`, holding one edge per `DEPENDS` entry—wired through the same `wire_dependency` path as every other edge, so it appears in the access traces and in errors.
- Traced as `default_shell_resolving{depends}` then `default_shell_resolved{shell}`; a package's block on the depot is `depot_wait{duration_ms, result}`.

## Specs

### Organization

**Identity:** Specs are namespaced with version: `arm.gcc@v2`, `gnu.binutils@v3`. The `@` symbol denotes **spec version**, not asset version. Asset versions come from `options` in manifest. Multiple spec versions coexist; `local.*` namespace reserved for project-local specs.

**Sources:**
- **Declarative:** `source` field with a URL (http/https/s3/ftp) or git repo; verified via `sha256` (URL) or `ref` (git); cached
- **Custom fetch:** `source = { fetch = ..., dependencies = ... }` on the entry that depends on the spec, with verification enforced at the API boundary (`envy.fetch`, `envy.commit_fetch`); cached, keyed on declaring file (project-relative, so checkouts share it) + identity + options
- **Project-local:** a `source` path in the project tree; loaded in place and never cached. Any namespace may do this; what `local.*` controls is who may depend on it (see **Security** below)
- **Fetch prerequisites (nested):** `source.dependencies` declares specs that must reach completion before this spec's fetch runs. Strong only — weak resolution happens at a barrier that waits for every spec_fetch, including that of the consumer whose fetch function is waiting, so nothing weak can be ordered in time.

**Formats:**
- **Single-file:** `.lua` file (declarative sources only)
- **Multi-file:** directory with a `spec.lua` entry point (custom fetch, archives, git repos). A custom fetch commits whatever it likes; the whole committed tree becomes the spec directory, so siblings are reachable via `envy.loadenv` and `require`

**Integrity:** Two orthogonal checks:

1. **Identity validation** (ALL specs, always required):
   - Spec must declare `IDENTITY = "..."` matching referrer's expectation
   - Catches typos, stale references, copy-paste errors
   - No namespace exemptions

2. **SHA256 verification** (optional, namespace-specific):
  - Declarative sources accept SHA256 (URL) or commit SHA (git)
  - Custom fetch accepts SHA256 per-file via `envy.fetch()` API
  - If SHA256 provided, verification happens at fetch time; mismatch causes hard failure
  - Never re-verified from cache
  - **Permissive by default**: SHA256 optional for all specs
  - **Future strict mode**: will require SHA256 for all non-`local.*` specs

### Dependency Semantics (strong, weak, reference-only)

- **Strong dependencies** provide a complete spec (manifest or explicit `source`). They are instantiated immediately and run toward their target phase.
- **Weak dependencies** specify a query (`spec = "name"` or partial identity) plus a fallback spec in `weak = { ... }`. The engine tries to satisfy the query from the graph and the rest of the manifest; if no match, it spawns the fallback, which later references may share (`docs/spec_resolution.md`). Ambiguity is an error listing every candidate, sorted. Which package a weak reference resolved to is hashed into the consumer's cache key—different provider, different package.
- **Reference-only dependencies** provide only a query (no `source`/`weak`). They must be satisfied by some other spec in the graph; otherwise resolution fails after convergence.
- **Nested fetch prerequisites** live in `source.dependencies` and follow the same rules, except that they must be strong. They must complete before the parent's `spec_fetch` runs — and because the whole closure therefore runs during resolution, nothing in it may hold a weak reference either.
- Resolution is iterative: the engine waits for every in-flight `spec_fetch`, runs one weak-resolution pass (matching or spawning fallbacks), and repeats while progress is made. Progress accounts for newly spawned fallbacks even when unresolved counts stay flat.

### Verbs

Specs define verbs describing how to acquire, validate, and install packages:

- **`fetch`** — Acquire source materials. Can be:
  - String: `FETCH = "https://..."` (no verification)
  - Single file: `FETCH = {source="...", sha256="..."}` (optional verification); entries take `source`, `sha256`, `ref`, `submodules`, `post_data`, `dest`—any other key is an error, as in `envy.fetch`, and so is `ref` or `submodules` without a git source, `post_data` without an http one, `sha256` with a git one (a full commit id in `ref` pins it) or left empty; a relative local `source`, in any declared or returned form, is beside the spec
  - Multiple files: `FETCH = {{source="..."}, {source="..."}}` (concurrent, optional verification per-file)
  - Custom function: `FETCH = function(tmp_dir, options) envy.fetch(...) end` (imperative with `envy.fetch()` API)
  - Function returning declarative: `FETCH = function(tmp_dir, options) return "https://..." end` (enables templating with options; return value can be any declarative form: string, table, array; can mix with imperative `envy.fetch()` calls)
  - **Git sources:** each repository fetches its commit at depth 1 when an advertised ref points at it (any server) or the server takes unadvertised wants (`allow-reachable-sha1-in-want`: GitHub, GitLab, googlesource); a server refusing one gets a full fetch. Local paths fetch full—libgit2's local transport cannot go shallow. No tags beyond a named one, so `git describe` needs the spec's help. `submodules` checks each selected submodule out at the commit its parent records, recursively, ≤8 fetching at once, in git's layout (`.git/modules/<name>`, relative gitfiles, `submodule.<name>.url`) so `git submodule status` reads clean. Relative urls resolve against the parent's; `update = none` is skipped; a gitlink without a `.gitmodules` url, a path through a symlink, and a local url under a remote parent are errors. An include selector matching nothing is a typo, so an error. `submodules = function(sm)` asks of each submodule found—`name`, root-relative `path`, resolved `url`, recorded `sha`—and must return a boolean; false prunes the subtree, and an `update = none` one is never asked. Calls run one at a time with FETCH's `envy.*` context (`envy.package` reads a `needed_by = "fetch"` dependency); fetches stay parallel. The row shows the superproject's fetch—objects, deltas, then `checkout N/M files` as the working tree is written—then `X/Y submodules` over the whole tree's bytes—Y grows as nested ones turn up, so the bar may dip—with an indented row per submodule in flight. The `git_fetch` trace names each repository's strategy and depth.
  - **Git over ssh:** envy runs the host's `ssh`, so `~/.ssh/config`, agents, jump hosts and hardware keys work as they do for git. First of: `GIT_SSH_COMMAND`, `core.sshCommand` (command lines, for `sh`; Windows only unquotes them, expanding nothing), `GIT_SSH`, `ssh` on `PATH`; Windows then tries its own OpenSSH and Git for Windows'. It never prompts—no password, passphrase or host-key question—so load keys into an agent, and connect once by hand to trust a new host unless `StrictHostKeyChecking` in `~/.ssh/config` already says what to do. A refusal (key, host key, missing repository) is final and quoted in `ssh`'s words; an unreachable host or a dropped connection is retried. It dies with envy, and with the fetch it serves
  - **Transport retry:** http, ftp and git retry transient transport failures under a wall-clock budget running from the first failure—90s, or 5s for connect failures, a host that will not finish a handshake being down rather than busy. Backoff doubles from 1s (±50% jitter, 30s per-wait cap): dense early, where transient faults live, and jittered to keep a batch of threads off a single bad mirror. `Retry-After` on a 429 or 503 is a floor rather than an override, jittered upward only; one exceeding what the budget has left ends the fetch instead of earning the same refusal early. Retryable: connect/DNS failure, mid-body read failure, stall timeout, 5xx, 429. Not retryable: 4xx except 429, a git url libgit2 cannot serve, an ssh refusal, a local repository that is not there, sha256 mismatch, callback abort—including during a backoff wait, which surfaces as an abort rather than as the failure that preceded it. The wait gets a progress row of its own (`retry 2 in 6s (http_status)`), counting down, since a minute of a frozen byte count reads as a stall. Git retries per repository, so one blip never restarts a submodule tree. `https_proxy`, `http_proxy` and `no_proxy` carry http, git and s3 alike—save http on Windows, which takes the system proxy, and git over plain `http://` elsewhere, which libgit2 cannot proxy. Safe because fetches are idempotent GETs and payloads are verified after transport. `ENVY_FETCH_BUDGET_MS` (default 90000, 0 disables), `ENVY_FETCH_ATTEMPTS` (default 10, a backstop the budget normally beats; 1 disables) and `ENVY_FETCH_RETRY_BASE_MS` (default 1000) tune it; s3 joins only for 429/502/504: aws-c-s3 retries 500/503/SlowDown itself (`AWS_MAX_ATTEMPTS`, default 6 tries), connects within 3s, and fails a transfer that stays under 1 B/s for 30s; credential HTTP gets 10s to answer. Transports are bounded on both platforms—curl by `LOW_SPEED_LIMIT`/`LOW_SPEED_TIME`, WinINet by connect/send/receive timeouts, libgit2 by a 30s connect and 60s silence timeout (`ENVY_GIT_TIMEOUT_MS`)—so a mirror that accepts and then stops sending fails in ~60s instead of hanging. What only another platform's graph needs gets one attempt, 5s to connect and 10s of silence (`docs/spec_resolution.md`); s3 keeps its own limits.
  - **Release (Windows):** FETCH (on a retry), STAGE and INSTALL each start by probing every regular file under `fetch/`, whatever put it there (fetch, `envy.commit_fetch`, a depot import, an earlier run); `envy.commit_fetch` probes each file before its move. Probe: open for read data + `DELETE`, sharing read—fails against a handle with write or delete access or one sharing less than read and delete (the holders that break 7-Zip, `CreateProcess`, a rename); a share-everything reader passes. Held: the row spins `awaiting release 3s from MsMpEng.exe (pid 4321) <file>` (holder via Restart Manager, first asked after 1s) until release. Fails naming the holder past `ENVY_FETCH_RELEASE_BUDGET_MS` (default 120000; 0 fails at the first held probe), or at once when the holder is envy itself (an unclosed `io.open`). `fetch_release_wait` traces every wait, `released` false on failure. POSIX: no probe.
- **`stage`** — Prepare staging area from fetched content. Default extracts archives and copies loose files and directories; custom functions can manipulate source tree. Declarative form takes `strip`, `only` and `archives`—`STAGE = {strip = 1, only = {"bin/clang-*", "lib/**/include/*.h"}}` extracts only matching paths (a directory takes its subtree), matched post-`strip`; the rest of the archive is never decompressed. Globs: `*`/`?` within a component, `**` across, `[a-z]` classes. An `only` entry nothing in the fetch dir provides is a hard error. Fetched files unpack in name order, later over earlier, whatever order `FETCH` lists them. Archives are known by extension; `archives = {"*.pack", "!docs.zip"}` unpacks or keeps whole a fetched file by name. A git source is checked out whole beside them: `only` errors with one present, `strip` with one and no archive; prune in a function. Every form stages in `work/stage/`, where BUILD and INSTALL run too; a script finds `fetch/` at `../../fetch`.
  - **Symlinks:** an archive's or a git checkout's links land as links on every platform, whatever the host's git config (`core.symlinks` pinned true per repository)—never a file holding the target, never dropped, so one key is one tree everywhere. On Windows, where a link is a file or a directory link and opens only as that, each is typed by what its target resolves to once the whole tree is out—an extraction, a checkout with its submodules, a vendored copy—never by its text or by whether the target existed yet; a dangling link is a file link, as Git for Windows makes it. Where links cannot be made—a Windows account neither under Developer Mode nor elevated, or a volume without them (FAT, exFAT, some network shares)—the package fails before writing the link, naming the package, the link, the cause and its fix. Probed once per volume, with a dangling link in a private directory where the tree lands. `ENVY_TEST_NO_SYMLINKS` makes any host answer as such an account (`=volume`: such a volume).
  - **Line endings:** a git checkout holds what the commit and its own `.gitattributes` say, on every host: `core.autocrlf` false, `core.eol` lf and an empty `core.attributesFile` are pinned per repository. The rest of the host's git config—`insteadOf`, `http.proxy`—stands, as does a system-wide gitattributes file.
- **`build`** — Compile or process staged content. Specs access staging directory, dependency artifacts, and install directory.
- **`install`** — Write final artifacts into the entry's `pkg/` directory; omitted, or a script (a string, or one a function returned) that left `pkg/` empty, promotes the staged tree. Omitted, it takes a populated `pkg/` as the payload only from a BUILD; anything else there the staged tree replaces, never completes. Omitted with nothing staged or built is an error; `INSTALL = function() end` declares an empty payload. Then each `pkg/` path a host product names must exist (`docs/products.md`); a miss fails the package, entry incomplete. On a clean return the lock destructor drops the ephemeral dirs—opening read-only directories to their owner first, warning about anything left—and touches `envy-complete`, which is what makes the entry a cache hit ever after. A `pkg/` or `work/` an earlier attempt left that will not clear fails the next attempt: its bytes would ride into the payload (`work/stage/` is renamed into `pkg/`).
- **`setup`** — Named host-side CHECK/INSTALL pairs (`SETUP = { name = { CHECK, INSTALL, PLATFORMS?, DEPENDS? } }`). Run after install, check-gated every invocation, never cached or hashed. Explicit-only selection; selected pairs run as parallel tasks. See below.

### SETUP Pairs: Host State Beside (or Instead of) the Cache

Payload bytes live in the cache and are keyed by `(identity, options, platform)`. Host state (udev rules, system package managers, credentials) is per-machine, per-intent, and idempotent-checkable — it must never influence the package hash. `SETUP` pairs express it:

- Pair verbs: `CHECK(pkg_dir, options) -> bool|string` (string runs as shell, `{{name}}` a product; true/exit 0 = satisfied) and `INSTALL(pkg_dir, options) -> nil|string` (string runs as shell). `pkg_dir` is the installed payload path for cache-managed packages, `nil` for user-managed. cwd = `project_root`. String scripts (and strings returned by function verbs) execute outside the package's Lua lock, so pairs of one package parallelize on shell time; function bodies themselves serialize on the shared Lua state.
- Selection is **explicit-only**: `setup = { "name", ... }` on a manifest package entry or a dependency entry (spec authors may demand host state from their dependencies: a weak or reference-only entry selects on whatever it resolves to; a pure-bundle dep may not). Effective set = union across all referrers, closed transitively over `DEPENDS`; a host package entry's selection counts however a query reaches the package. No selection = nothing runs, any package type; `setup = {}` ≡ absent. Unknown explicit names are hard errors.
- A bootstrap-closure member (`source.dependencies`, `PACKAGE_DEPOTS`, `DEFAULT_SHELL` DEPENDS, transitively) takes selections from the manifest only: its setup can run before every spec is read, so a spec's selection could land after it. Refused in either order—at the merge, or when the package joins the closure—with one message naming the selecting spec, the pairs, and the chain that pulled it in.
- Per-pair `DEPENDS = { "sibling", ... }` sequences pairs within one spec (validated at parse: unknown targets, cycles). Selecting a pair auto-selects its `DEPENDS` closure. A `PLATFORMS`-filtered `DEPENDS` target skips silently but still satisfies dependents.
- Per-pair `PLATFORMS` filters against the host (mismatches skip silently). Here as in every platform list an entry is `darwin`, `linux` or `windows`, optionally `-x86_64` or `-arm64`; any other is an error. Pair names are `[A-Za-z0-9_.-]+`.
- Selection is **never** part of `format_key()`/BLAKE3 — one depot artifact serves every selection. Different projects sharing a user-wide cache get their own selections honored on every run because pairs are CHECK-gated, not marker-gated.
- Execution: each selected pair becomes a first-class single-step `task_engine` task (keyed `<canonical>#setup:<name>`) spawned by the parent's `setup` phase (after `install`, before `export`). Unrelated pairs run in parallel on their own worker threads; `DEPENDS` become ordinary task edges. The parent waits for all its pair tasks and aggregates failures; a failing pair blocks its dependent pairs, unrelated pairs complete. Dependents of the package wait for its setup phase, so host state is ready before they proceed.

**Double-check lock per pair:** pre-lock CHECK (skip if satisfied) → take a lock keyed `BLAKE3(format_key() + "|setup:" + name)`—no cache entry → re-CHECK (skip if another process finished) → INSTALL → CHECK again (still unsatisfied: a warning, not an error) → release. Concurrent envy processes run each pair's INSTALL at most once.

### User-Managed vs Cache-Managed Packages

Specs declare their mode via top-level `USER_MANAGED` (boolean or function-returning-boolean; defaults to `false`). The value is resolved once at spec load and determines `p->type` for the rest of the pipeline.

**Cache-Managed Packages** (`USER_MANAGED = false` or absent):
- Artifacts stored in cache—hash-based lookup via `cache::ensure_pkg()`
- Install writes into the entry's `pkg/` directory (the `install_dir` phase argument)
- Lock destructor drops `work/` (and `fetch/` unless preserved), then touches `envy-complete`
- Subsequent runs: cache hit skips payload phases; selected SETUP pairs still evaluate
- Full pipeline: FETCH → STAGE → BUILD → INSTALL (+ optional SETUP pairs)
- Example: toolchains, libraries, build tools

**User-Managed Packages** (`USER_MANAGED = true`):
- The package **is** its SETUP pairs — host state only, no payload, no persistent cache entry
- Must define at least one SETUP pair; must NOT define FETCH/STAGE/BUILD/INSTALL
- Selection is explicit like everything else — an unselected user-managed package participates in the graph (loadenv/products) but mutates nothing
- Example: brew/apt wrappers, environment setup, credential files

Top-level `CHECK` is invalid everywhere — CHECK/INSTALL pairs live only inside `SETUP`.

**Implementation mechanics:**
- Resolution: `resolve_user_managed()` reads `USER_MANAGED` once during `phase_spec_fetch`; sets `p->type`. Function form is called with no args and must return a boolean.
- `phase_setup.cpp` computes the selection closure and calls `engine::run_setup_pairs_for()`, which spawns one single-step task per pair and waits for all of them — pairs never masquerade as packages. `phase_check.cpp` does hash lookup for cache-managed only (user-managed acquires no package lock, so payload phases no-op).
- A selection merging in after a package's setup phase snapshots it (only reachable via exotic fetch-dependency ordering) is a hard error, not a silent drop.
- Lock destructor: completed → mark `envy-complete`; user-managed → purge the whole entry; otherwise → drop the partial install. Pair locks always take the user-managed branch, so host state leaves no entry behind.
- Validation: `phase_spec_fetch.cpp::validate_phases()` + `parse_setup_table()` enforce the rules above at spec load.

**Example: System Package Wrapper**
```lua
-- python.interpreter@v3 (user-managed)
IDENTITY = "python.interpreter@v3"
USER_MANAGED = true

SETUP = {
  python = {
    CHECK = function(pkg_dir, options)
      local result = envy.run("python3 --version", {quiet = true, check = false})
      return result.exit_code == 0
    end,
    INSTALL = function(pkg_dir, options)
      if envy.PLATFORM == "darwin" then
        envy.run("brew install python3")
      elseif envy.PLATFORM == "linux" then
        envy.run("sudo apt-get install -y python3")
      end
    end,
  },
}
```

**Example: Cache-Managed Toolchain with Optional Host Setup**
```lua
-- segger.jlink@r0 (cache-managed payload + opt-in host mutation)
IDENTITY = "segger.jlink@r0"

FETCH = {source = "https://segger.com/JLink.tgz", sha256 = "abc..."}

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.extract(fetch_dir .. "JLink.tgz", install_dir, { strip = 1 })
end

SETUP = {
  udev_rules = {
    PLATFORMS = { "linux" },
    DEPENDS = { "plugdev_group" },  -- selecting udev_rules pulls this in, runs it first
    CHECK = function(pkg_dir, options)
      local r = envy.run("cmp -s " .. pkg_dir .. "99-jlink.rules /etc/udev/rules.d/99-jlink.rules",
                         { quiet = true, check = false })
      return r.exit_code == 0
    end,
    INSTALL = function(pkg_dir, options)
      envy.run({
        "sudo cp " .. pkg_dir .. "99-jlink.rules /etc/udev/rules.d/",
        "sudo udevadm control -R",
      }, { interactive = true })
    end,
  },
  plugdev_group = {
    PLATFORMS = { "linux" },
    CHECK = "groups | grep -q plugdev",
    INSTALL = "sudo usermod -aG plugdev $USER",
  },
}

-- Manifest (bench machines opt in; CI never selects the pair). Selecting
-- udev_rules transitively selects plugdev_group and runs it first:
-- { spec = "segger.jlink@r0", source = "...", options = { version = "9.30" },
--   setup = not os.getenv("CI") and { "udev_rules" } or nil }
-- Spec authors can also demand a dependency's pairs:
-- DEPENDENCIES = { { spec = "local.brew@r0", source = "...", setup = { "brew" } } }
```

### Dependencies

Specs declare dependencies; transitive resolution is automatic. Manifest authors specify only direct needs.

```lua
-- vendor.openocd@v3
DEPENDENCIES = {
  {
    spec = "arm.gcc@v2",
    source = "https://github.com/arm/specs/gcc-v2.lua",
    sha256 = "a1b2c3d4...",
    options = { version = "13.2.0" },
    needed_by = "build",  -- the default; "check".."install" are the choices
  },
}

BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  local gcc_root = envy.package("arm.gcc@v2")
  envy.run("./configure --prefix=" .. install_dir .. " CC=" .. gcc_root .. "/bin/arm-none-eabi-gcc")
  envy.run("make -j$(nproc)")
end

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  envy.run("make install", { cwd = stage_dir })
end
```

**Resolution:** an edge holds the dependent's `needed_by` phase until the dependency finishes `setup`, so host state is in place before anyone builds against it. Cycles are refused where the edge would be added, with the path printed. Dependencies name exact spec revisions—one revision always resolves the same way.

**Security:** a non-`local.*` spec cannot depend on a `local.*` spec—a published spec must not reach into someone's working tree. Enforced while parsing `DEPENDENCIES`, naming both identities.

### Environment (`ENV`)

A spec publishes variables; a string sets, `false` unsets, an edit wraps the current value (`sep` defaults to the platform path separator), `nil` leaves a name alone. `ENVY_*` names are reserved. Table form for constants; the function form gets the payload, the package's `pkg_state_dir`, and options. `pkg_state_dir` is `<root>/.envy/state/<namespace.name>/`, keyed sans revision—a spec rev or version bump keeps the tool's caches, option variants share it; the tool creates it. `envy state` lists them; `envy state clean` deletes them whatever their permissions.

```lua
ENV = function(pkg_dir, pkg_state_dir, options)    -- pkg_dir is nil when user-managed
  return {
    RUSTUP_HOME = envy.path.join(pkg_dir, "rustup"),  -- toolchain: one per cache entry
    CARGO_HOME  = pkg_state_dir,                      -- mutable state: per consumer
    PATH        = { prepend = { envy.path.join(pkg_dir, "bin"),
                                envy.path.join(pkg_state_dir, "bin") } },  -- `cargo install`s
  }
end
```

Two consumers, one syntax:

- **Shell:** `envy activate` applies every installed package's `ENV` with `<root>` = the project root (depth-first from `PACKAGES`, a package before its dependencies, earlier wins), then the bin dir on `PATH` and `ENVY_PROJECT_ROOT`. See `docs/shell-integration.md`.
- **Wrappers:** `envy bin` (every deployed bin-dir script) runs the tool in that activation, built from the engine that installed the provider. A caller already in it keeps its env, plus any closure `ENV` it lacks. `./tools/go` sees `GOTOOLCHAIN` in CI as in an activated shell. A `COMMANDS` name runs its command instead (`docs/project-commands.md`); one whose `install` asks runs `envy install` first and hands its tool `ENVY_RUN_INSTALLED`, `ENVY_PHASE`'s sibling: a nested command skips what that pass covered while the digest of the root and subproject manifests and the cache root holds. The pass takes the manifest's install lock (`locks/install.<path hash>.lock`) as `envy install` does, waiting on another envy's; `ENVY_INSTALLING`, which an install holding it hands its phases' children, names the installs above a call, and one of this manifest is never waited on—the run installs its closure alone, a plain `envy install` there fails. `ENVY_RUN_COMMANDS` names the commands running above, which run their products. All three live in `src/run_chain.h`, one JSON record per manifest; `env_pristine` drops the run markers, so neither reaches an activation or a phase.
- **Phases:** a package's verbs (string forms, `envy.run`, SETUP pairs) name products as `{{name}}` (`docs/products.md`) and see the `ENV` of everything reached through the edges their phase waits on, with `<root>` = that package's tmp dir (a SETUP pair's: a scratch dir gone when it returns); deepest applies first, so nearer dependencies win, ties by key. A's INSTALL running B's tool that runs C's cargo gets C's `CARGO_HOME`, sandboxed under A's build. Run by the envy `@envy version` pins, with readable `@envy platforms`, payload phases (fetch through install) also get the bin dir behind that `ENV`'s `PATH`, so a Makefile's bare `yarn` runs the pinned one—unless its launcher's walk finds no `envy.lua` (a lone `--manifest ci.lua`), when every script there would fail. `ENVY_PHASE` names the manifest, package, phase, `<root>`, the run's resolved roots, the package's hash and its shell's key; a script's `envy bin` re-resolves exactly those roots, refuses a different hash, and execs what `{{name}}` would render there, in the caller's env—no activation, no install. A name the phase may not run, or the package's own product before INSTALL lands it, is whatever `PATH` holds past the bin dir, as if no script were there. Spec fetches, bootstrap closure members and SETUP pairs get neither: the first two build mid-resolution, which a script's resolve would wait on; a pair probes the host. A bin dir already on the caller's `PATH`—`envy run`, CI—is dropped too, any project's: an entry whose `envy` launcher is an envy-written file, not a link. A script these three run by path installs what its tool needs first, as from a shell. `ENVY_RUNS_ABOVE` names the pair, build or spec fetch above a call. A call that needs it waits 10s, then fails: the two await each other, so name the tool `{{name}}` instead. One left in the background waits its turn (Windows can't tell the two apart). A CHECK that runs itself fails the second time. Every command that runs phases first creates the scripts missing for its graph; `install`, or a command's `install = true` pass, reconciles the rest.

**Same hash, same bytes:** nothing project- or shell-specific reaches a phase but `DEFAULT_SHELL`, which is in the hash, the bin dir on `PATH` and what its scripts read (`ENVY_PHASE`, `ENVY_RUN_SHELL`; `ENVY_CACHE_ROOT` under `--cache-root`), which run the phase's own argv; a build that records where it found a tool records that dir—pass a path product instead (`PERL={{perl}}`). Phases and Lua `os.getenv` see the environment outside any project—activation undone, inherited bin dirs off `PATH`, no `ENVY_PROJECT_ROOT`—and `pkg_state_dir` in a phase is never the project's. A dependency's `ENV` derives only from its own path, options and spec, all already behind the dependent's key. Project layout (e.g. `CARGO_HOME` under `out/`) belongs in no package's `options`.

## Unified DAG Execution Model

### Overview

Envy builds a dependency graph and executes packages in parallel via worker threads. No separation between "resolution" and "installation"—spec fetching and asset building interleave as dependencies require. Graph expands dynamically: spec_fetch discovers dependencies and spawns new package threads during execution.

### Phase Model

One task per `(identity, options)`, whose steps are a fixed ladder. A phase with no verb
to run costs one no-op step, so there is nothing to declare or infer:

- **`spec_fetch`** — acquire and load the spec; parse `DEPENDENCIES`, `PRODUCTS`, `SETUP`; wire edges and spawn the packages they name
- **`check`** — compute the package key and test the cache; a hit skips the payload phases, a miss checks its string verbs' `{{ }}` (`docs/products.md`)
- **`import`** — take a prebuilt artifact from a package depot, if one matches the key, whole or not at all
- **`fetch`** — download source materials into `fetch/`
- **`stage`** — prepare the staging area from fetched content
- **`build`** — compile or process staged content
- **`install`** — write final artifacts; on success the entry is marked complete
- **`setup`** — run the selected `SETUP` pairs as their own tasks (host state, never cached)
- **`export`** — write the package's export artifact when one was asked for
- **`vendor`** — copy the payload into the project's vendor tree, when the manifest asked
- **`completion`** — report the outcome row

A dependency edge is satisfied once the dependency finishes `setup`; the edge still
ratchets it through `export`, so export overlaps dependents' builds.

### Vendoring

A manifest can ask for a package's payload to be copied out of the cache and into the
project tree, for an IDE or a non-envy build that cannot consult the cache. `envy install`
does it as part of the ladder; `envy vendor` is the same ladder run for the
sake of that one step, and the only way to override `auto_sync` or to ask what would
happen without it happening.

```lua
VENDOR_ROOT = "third_party"                        -- project-relative; root manifest only

PACKAGES = {
  { spec = "local.nanocobs@r3", source = "cobs.lua", vendor = true },       -- third_party/nanocobs
  { spec = "local.nanocobs@r3", source = "cobs.lua",
    options = { build = "debug" }, vendor = true },                          -- auto-disambiguated
  { spec = "fi.armgcc@r1", source = "gcc.lua", vendor = "tools/armgcc" },   -- exact leaf dir
  { spec = "local.patched@r1", source = "p.lua",
    vendor = { auto_sync = false } },                                       -- report, do not repair
}
```

`vendor = true` derives a leaf name under `VENDOR_ROOT`, spelling out only as much of the
identity as it must to stay unique: `name`, then `namespace.name`, then
`namespace.name@revision`, then that plus a hash of the options. Escalation runs per
colliding group and to a fixpoint, so two option variants of one spec both vendor. A
string is the final directory itself, project-relative, and is a fixed point in that
ladder—a derived name that wanted it steps aside. A table spells both out: `path` is that
same override, `auto_sync` is below; `vendor = {}` is `vendor = true` written longhand.
Only manifest `PACKAGES` entries may carry `vendor` — an entry naming a `bundle` as
readily as one naming a `source`, since a spec whose job is to put a source tree in the
work tree is exactly the kind worth sharing. Only cache-managed packages can be vendored
(a bundle has no payload, and
`USER_MANAGED` writes to the host, which `spec_fetch` refuses before any build work).

A spec chooses what of its install directory is worth copying:

```lua
VENDOR = { "include/**", "LICENSE", "!include/internal/**" }   -- absent = everything
```

Every destination is resolved and checked—for duplicates, for nesting, where the outer
package's wipe-and-recopy would erase the inner one, and for holding the bin dir, the
manifest or `.git`—**before any file is written**, so a bad manifest fails with nothing
half-copied. Names differing by case alone count as one on every host, as they are on
macOS and Windows.

**The swap.** The old copy moves to `.envy-tmp-<leaf>` beside the destination and is wiped
there; the new one is built there and renamed into place. Interrupted anywhere, the
destination is absent or whole—never half a copy the next run takes for an edit—and that
run clears the leftover. Two runs take turns by `.envy-lock-<leaf>`, held only to replace the
destination or clear a leftover: the manifest's install lock is its cache's, and runs may use
two caches, or one they can't write.

**The copy.** Directories first, on the calling thread, in the sorted order `tree_list`
already guarantees; then every file and symlink across a pool sized like the hasher's
(performance cores, divided by the vendor phases in flight). A selection carries the
ancestors of its entries, so every parent exists before the pool starts and no worker
creates one. Each file is tried as a copy-on-write clone first—`clonefile` on APFS,
`FICLONE` on btrfs/XFS—and falls back to a byte copy when the filesystem or the pair of
volumes has no such thing; the clone carries the mode, and neither the mode's carrier nor
the file's timestamps are in the digest, so a cloned tree and a copied one compare equal.
Measured with `tools/bench_vendor.py`: 512 MiB of large files went 112 ms → under 1 ms
(the clone), a 6,251-file tree 672 ms → 279 ms (the pool), and a realistic mixed payload
379 ms → 133 ms. Both levers are needed—clone does almost nothing for many small files,
and threads do almost nothing for a few big ones.

**The wipe.** The drift check hands back the listing it just hashed, so the wipe walks
nothing: files unlink across a pool, directories `rmdir` deepest-first from the same
sorted list (`tree_remove_listed`). Both go through
`platform::remove_file`/`remove_empty_dir`—one syscall each, where
`std::filesystem::remove_all` re-resolves every path from the root it was handed and
constructs an `error_code` per entry. `tree_remove` is the same delete for a caller
with no listing yet—it walks with `tree_list` first—and is what the cache's entry-lock
cleanup, a staged install's promotion, a git clone's target and `envy.remove` use. Each
keeps its own fallback: a cache entry's ephemeral dirs get one more cheap `remove_all`,
a vendored tree gets the retrying one. Anything that does not come away—a stray file
that appeared since the listing, a read-only file on Windows, a handle an antivirus still
holds—falls the whole tree back to `remove_all_with_retry`, which is where that behavior
lives; a partial delete is fine, since the fallback finishes it. 269 ms → 71 ms on the
many-file shape, 54 → 14 on the deep one. A single directory of 12,500 files is the
exception at 1.7x: the unlinks serialize on that one directory's metadata whatever the
thread count, which the benchmark predicted before the code was written.

**What the clone costs, since envy hashes far more often than it vendors.** A clone
writes no bytes, so nothing pre-warms the page cache for the next reader: the *first*
drift check after a re-vendor reads cold and runs 3–4x a warm one. Every hash after that
is identical to one over a byte-copied tree—39 ms vs 38, 73 vs 73, 9 vs 9 across the
shapes (`tools/bench_vendor.py --hash-after`, which exists to keep that true). The
steady-state hot path is therefore untouched; the same physical I/O simply moves out of
the copy and into the one read that follows it, and the pair together still costs less
than a byte copy did alone (many-small: 255 + 118 against 676 + 43).

End-to-end, a re-vendor is 1.9–2.2x faster on every shape. `envy vendor --threads` and
`tools/bench_vendor.py --wipe` are how these numbers get re-derived.

**Staying in sync.** A vendored tree lives in the repo, so people edit it. Each run hashes
the destination whole (`tree_hash`, see below), and what the selectors take out of `pkg/`.
Equal means the copy is what the package holds; anything else—an edited file, a stray one,
a package that moved on—is the same fact and wants the same repair, so the destination is
wiped and recopied. Reconciling two trees entry by entry is the same walk plus a way to
get it wrong. No digest is kept to save the second hash (~10–30 µs a file): a tool may write
into its own `pkg/`, and every copy made after that would be judged dirty, forever.

**Opting out of the repair.** `vendor = { auto_sync = false }` exempts an entry: a
destination that no longer matches—a file or a dangling link there included—is reported as
a warning and left exactly as it is. An absent destination is still copied -- there is nothing to preserve -- and a matching
one is still quiet. This is for a project that edits its vendored copy on purpose and
wants to be told when it has diverged, not corrected. `envy vendor --force` is how that
project throws its edits away when it is done with them; the exemption is a manifest
default, not a lock.

envy keeps no record of vendoring, in the project or the cache. A vendored tree committed to git is adopted as-is on a machine that has never
run envy, provided its contents match the package.

**Hashing.** `src/tree_hash.h` is one entry point over a portable driver and per-platform
traversal hooks (`tree_hash_posix.cpp`, `tree_hash_win.cpp`), the same split `platform.h`
uses for `dir_sizes`. It hashes through `blake3_stream` (`blake3_util.h`) and reads through
`file_read_chunks` (`file_read.h`) — the same hasher behind every other BLAKE3 in the
codebase, and the same reader behind the per-file `sha256`, so neither algorithm nor IO
policy has a second home. Workers drain a LIFO queue of directories and BLAKE3 whole files on
the thread that read them, so throughput scales with cores; the fold runs over (relative
path, kind, exec bit, content digest) in sorted order, so thread count never changes the
answer. It is strict where `dir_sizes` is best-effort: an unreadable entry throws, because
a digest that silently omits data would report "unchanged" for a tree it never read.
`envy hash --tree <dir>` prints the same digest. `tools/bench_tree_hash.py` sweeps it
across corpus shapes and thread counts; see `docs/tree-hash.md`.

**Phase execution:** Scheduling lives in `task_engine` (src/task_engine.h), a domain-agnostic threaded executor: keyed tasks, linear steps, ratcheting target watermarks, per-step edges, dynamic task creation. `engine` adapts envy onto it — each package is one task whose steps are the phase ladder; SETUP pairs are single-step tasks. Inter-package dependencies become task edges via `needed_by` annotation (see below).

### Spec Fetching (Custom and Declarative)

**Identity requirement:** ALL specs must declare their identity:
```lua
-- vendor.lib@v1 spec file
IDENTITY = "vendor.lib@v1"
```
Envy validates declared identity matches requested identity. This prevents typos, stale references, copy-paste errors, and malicious substitution. No namespace exemptions—all specs require identity declaration.

**Declarative sources** (common case), the spec's own payload:
```lua
FETCH = "https://example.com/gcc.tar.gz"                                -- no verification
FETCH = { source = "https://example.com/lib.tar.gz", sha256 = "abc..." }
FETCH = {                                                    -- concurrent, verified apiece
  { source = "https://example.com/gcc.tar.gz", sha256 = "abc..." },
  { source = "https://example.com/gcc.tar.gz.sig" },
}
FETCH = { source = "git://github.com/vendor/lib.git", ref = "a1b2c3d4..." }
FETCH = { source = "https://github.com/espressif/esp-idf.git", ref = "fff9895c...",
          submodules = { "!components/openthread" } }               -- recursive, pruned
FETCH = { source = "https://github.com/espressif/esp-idf.git", ref = "fff9895c...",
          submodules = function(sm) return WANTED[sm.path] ~= nil end }   -- predicate
FETCH = { source = "s3://bucket/lib.tar.gz", sha256 = "ghi..." }        -- first-class
```

**Custom *spec* fetch** (exotic cases—JFrog, authenticated APIs, custom tools) is a
`source` table on the entry that *depends* on the spec, because the closure has to live
in a file envy has already loaded:
```lua
-- in some spec's DEPENDENCIES (or a BUNDLES declaration)
{ spec = "corporate.toolchain@v1", source = {
    dependencies = { { spec = "jfrog.cli@v2", source = "jfrog.lua" } },
    fetch = function(tmp_dir, options)
      envy.run(envy.product("jf") .. " rt dl specs/toolchain " .. tmp_dir)
      envy.commit_fetch({ "spec.lua", "lib" })   -- the whole tree becomes the spec dir
    end } }
```
`source.dependencies` are wired at `needed_by = spec_fetch` and installed before the
closure runs, which is what makes `envy.product("jf")` legal inside it.

**Fetch phase signature:** `FETCH(tmp_dir, options)` — tmp_dir is an ephemeral workspace; options come from the entry that declared the package.

**Fetch behavior:**
- **Polymorphic API**: Single file `envy.fetch({source="..."})` or batch `envy.fetch({{source="..."}, ...})`
- **Concurrent**: All downloads happen in parallel
- **Per attempt**: `fetch/` starts empty; a declared file an earlier attempt left is reused only if its SHA256 still matches, and an imperative `FETCH` reruns after a failed build
- **SHA256 optional**: If provided, verified after download; if absent, permissive

**Verification:** SHA256 is **optional**. If `sha256` field present, Envy verifies after download. If absent, download proceeds without verification (permissive mode). Custom fetch functions cannot bypass—all downloads go through `envy.fetch()` API. Future "strict mode" will require SHA256 for all non-`local.*` specs.

**Cache layout:** a custom fetch produces a multi-file spec directory. The entry point
`spec.lua` is required; every other committed file lands beside it, so `require` and
`envy.loadenv` reach them:
```
~/.cache/envy/specs/corporate.toolchain@v1/blake3-{source_hash}/
├── envy-complete           # written only once the spec loads with the right IDENTITY
├── pkg/
│   ├── spec.lua            # Entry point (required)
│   └── lib/helpers.lua     # Anything else the fetch committed
├── fetch/                  # Committed files land here first
└── work/tmp/               # tmp_dir handed to the fetch function (cleaned after)
```

A custom fetch's cache entry is keyed by the declaring file, the identity, and the
options—a closure has no fingerprint. Editing the function body in place reuses the
entry; move it, or bump the revision, to force a refetch.

### Phase Dependencies via `needed_by`

**Semantics:** `needed_by` names the phase of the *dependent* that the edge blocks. The
dependency must finish `setup` before that phase starts, whatever phases it declares.

**Valid phases:** `check`, `import`, `fetch`, `stage`, `build`, `install`. The default is
`build`—the phase that usually needs a toolchain in place. `spec_fetch` is deliberately
not selectable: a dependency needed that early is a *fetch prerequisite*, and belongs in
`source.dependencies`, where it is a strong reference by construction.

```lua
-- vendor.openocd@v3
DEPENDENCIES = {
  { spec = "corp.pkgconf@r1", source = "pkgconf.lua", needed_by = "stage" },
  { spec = "arm.gcc@v2", source = "gcc.lua" },              -- build, the default
}
```

**Graph topology** (`corp.pkgconf@r1` gates the earlier phase, so it lands first):
```
[corp.pkgconf@r1 …setup] ─┐
                          ├→ [vendor.openocd@v3 stage] → [build] → [install] → …
[arm.gcc@v2 …setup] ──────┘  (gcc only has to be there by build)
```

Repeat declarations of one identity merge into a single edge carrying the *earliest*
`needed_by` any of them asked for.

### Dynamic Graph Expansion

**Memoization:** nodes are keyed by the canonical string `identity{["key"]=value,…}`—options as a Lua table literal, keys quoted and sorted, so the key round-trips and cannot collide. The first thread to ask for a node allocates it; the rest reuse it.

**Expansion process:**
1. Manifest roots seed the graph, each started toward `spec_fetch`
2. `spec_fetch` fetches the spec file(s), loads the Lua, and reads `DEPENDENCIES`
3. Each dependency is interned (memoized key), wired with its `needed_by`, and started
4. Their `spec_fetch` steps discover more, and so on until the graph stops growing
5. `task_engine::join_all()` reaps every worker, tolerating tasks created mid-join

**Cycle detection:** an edge that would close a cycle is refused where it would be added.
Example illegal cycle:
```lua
-- local.a@v1 spec: needs B installed to build
DEPENDENCIES = { { spec = "local.b@v1", source = "b.lua", needed_by = "build" } }

-- local.b@v1 spec: needs A's payload to stage
DEPENDENCIES = { { spec = "local.a@v1", source = "a.lua", needed_by = "stage" } }
```
Each waits for the other's `setup` → deadlock. `engine::wire_dependency` — the only place an edge is added — refuses an edge whose target already reaches the parent and prints the path it found ("Dependency cycle detected: local.b@v1 -> local.a@v1 -> local.b@v1"). Reachability, not the spawn path, so a back edge from a second manifest root, a weak fallback, or a `source.dependencies` prerequisite is caught too. Repeat declarations of one identity merge into one edge at the earliest `needed_by`; two option variants of it in one dependency list are a parse error.

### Command Execution Model

Commands implement `void execute()`; failure is an exception, which the CLI turns into an error line and a non-zero exit.

**Simple commands:** Synchronous work, no parallelism needed.

**Package commands:** create an engine over the loaded manifest and hand it the targets;
failure is a `run_failures` carrying every package's message, deduplicated and sorted
(`docs/spec_resolution.md`, Error Propagation).
```cpp
void cmd_vendor::execute() {
  auto const [m, c]{ cmd_startup_load("vendor", ..., cmd_load::MUTATE) };
  engine eng{ *c, m.get() };
  eng.run_full(targets);  // spawns workers, waits for them, throws on any failure
}
```
`run_full` is `resolve_graph` (stops at `spec_fetch`; what `install --sync-only` and the
query commands build on), `deploy_refresh`, then `run_to_completion`. `install` calls the
three itself, stamping and pruning the bin dir in between.

**Parallelism:** Each task (package or SETUP pair) gets its own `std::thread` worker. Workers block on dependency watermarks via condition variables — legal because workers are plain threads, not pooled. Dependency edges wait to "setup complete" while ratcheting the dependency through export, so export overlaps dependents' builds.

**Lifetime:** Engine owns packages; `task_engine` (destroyed first) fails and joins all workers before package storage dies.

## Filesystem Cache

Cache layout, locking, verification, and recovery live in `docs/cache.md`.

## Platform-Specific Specs

Specs run only on host platform—no cross-deployment. Single spec file adapts via platform variables envy provides. Authors structure platform logic however they want.

**Envy-provided values** (fields of the `envy` table, available everywhere):
- `envy.PLATFORM` — `"darwin"`, `"linux"`, `"windows"`
- `envy.ARCH` — `"arm64"`, `"x86_64"`
- `envy.PLATFORM_ARCH` — combined: `"darwin-arm64"`, `"linux-x86_64"`
- `envy.EXE_EXT` — `""`, or `".exe"` on Windows
- `envy.PROJECT_ROOT` — this project's directory: a subproject's own in its manifest, the root manifest's everywhere else; nil when there is no project (`envy lua`)
- `envy.IS_SUBPROJECT` — manifest scope: true in a manifest loaded by `envy.subproject`, false in the root

`ENVY_SHELL` (the shell constants) and `ENVY_BUNDLE` are the only bare
globals envy installs.

**Single-file with conditionals:**
```lua
FETCH = function(tmp_dir, options)          -- returning a declarative form is enough
  local version = options.version or "13.2.0"
  local hashes = {
    ["13.2.0"] = { ["darwin-arm64"] = "a1b2...", ["linux-x86_64"] = "c3d4..." },
  }

  return {
    source = string.format("https://arm.com/gcc-%s-%s-%s.tar.xz",
                           version, envy.PLATFORM, envy.ARCH),
    sha256 = hashes[version][envy.PLATFORM_ARCH],
  }
end

STAGE = {strip = 1}  -- Declarative form: extract all archives, strip 1 level

INSTALL = function(install_dir, stage_dir, fetch_dir, tmp_dir, options)
  -- Copy bin/ to install_dir, platform-specific post-processing if needed
  envy.copy(stage_dir .. "/bin", install_dir .. "/bin")
end
```

**Multi-file with platform modules:**
```
arm.gcc@v2/
├── spec.lua
├── darwin.lua
├── linux.lua
└── checksums.lua
```

```lua
-- spec.lua
local impl = envy.loadenv(envy.PLATFORM)  -- loads darwin.lua or linux.lua beside this file
FETCH = function(tmp_dir, options) return impl.fetch(options, envy.loadenv("checksums")) end
STAGE = impl.stage
INSTALL = impl.install
```

**Platform constraints:** a spec's `PLATFORMS` narrows the platforms its *products* are
deployed for (intersected with each product's own `platforms`); which hosts run the
package at all is the manifest entry's `platforms`. A spec that cannot run here at all
says so directly:
```lua
PLATFORMS = { "darwin-arm64", "linux-x86_64" }             -- product constraint
assert(envy.PLATFORM_ARCH ~= "windows-arm64", "unsupported: " .. envy.PLATFORM_ARCH)
```

## Bundles

Bundles are collections of related specs distributed together. Single `envy-bundle.lua` manifest plus spec files, optionally with shared Lua helpers.

**Bundle manifest format:**
```lua
-- envy-bundle.lua
BUNDLE = "acme.toolchain@v1"
SPECS = {
  ["acme.gcc@v2"] = "specs/gcc.lua",
  ["acme.binutils@v1"] = "specs/binutils.lua",
  ["acme.helpers@v1"] = "specs/helpers.lua",
}
```

**Cache layout:** a fetched bundle is a spec entry like any other—`specs/`, keyed on its
source—and is never unpacked into per-spec directories.
A bundle directory at a local path is read in place and never cached:
```
~/.cache/envy/specs/acme.toolchain@v1/blake3-{source_hash}/pkg/
├── envy-bundle.lua
├── specs/
│   ├── gcc.lua
│   ├── binutils.lua
│   └── helpers.lua
└── lib/
    └── common.lua    # Shared helpers, reachable by require() from any spec in the bundle
```

**Referencing bundles from manifests:**
```lua
PACKAGES = {
  -- Spec from bundle (inline)
  {
    spec = "acme.gcc@v2",
    bundle = {
      identity = "acme.toolchain@v1",
      source = "https://example.com/toolchain-bundle.zip",
      sha256 = "abc...",
    },
  },
  -- Bundle alias (reusable)
  { spec = "acme.binutils@v1", bundle = "toolchain" },
}

BUNDLES = {
  ["toolchain"] = {
    identity = "acme.toolchain@v1",
    source = "https://example.com/toolchain-bundle.zip",
  },
}
```

**Using another bundle's helpers:** depend on the bundle itself—`bundle` plus its own
`source`, which is what distinguishes it from a spec-from-bundle entry—and read code out
of it with `envy.loadenv_spec(identity, module)`, dot syntax for the path. Its own
siblings a spec just `require`s: the bundle root is on `package.path`.

```lua
-- vendor.mytool@v1, in some other bundle or standalone
DEPENDENCIES = {
  { bundle = "acme.toolchain@v1", source = "git://github.com/acme/specs", ref = "a1b2c3d4...",
    needed_by = "fetch" },     -- the access is checked against this, and build is too late
}

FETCH = function(tmp_dir, options)
  -- Fuzzy match: "toolchain" matches "acme.toolchain@v1"
  local common = envy.loadenv_spec("toolchain", "lib.common")
  return { source = common.build_download_url("gcc", options.version) }
end
```

**The three loaders:**
- `envy.loadenv(module)` — Load Lua file relative to current file. Works at global scope or in phases. Uses dot syntax (`"lib.utils"` → `lib/utils.lua`).
- `envy.loadenv_spec(identity, module)` — Load from declared dependency. Phase context required; validates `needed_by`. Uses dot syntax.
- `envy.loadenv_bundle(alias, module)` — Manifest scope only. Resolves a `BUNDLES` alias of the calling file and materializes the bundle then and there, so a helper out of it can build the manifest's `PACKAGES`. Custom-fetch bundles are refused: their fetch needs a phase.

All three hand back the module's return value when it returned a table, the globals it
assigned when it returned nothing — the rule `require` already teaches. Anything else is
an error naming the module. The sandbox falls through to the globals of the file that
loaded it, so a module reads a subproject's `VENDOR_ROOT` and `envy`, not only `_G`'s. A module out of a bundle sees `ENVY_BUNDLE` (`identity`, `root`,
and the `alias` the caller reached it by — `nil` when resolved by identity), so a helper can
name its own bundle without being handed the name; `nil` where no bundle is involved.

**Validation:** Bundle validation runs threaded—each spec's IDENTITY verified against SPECS table keys. All bundles validated on every load.

## TUI / Output

### Stream Semantics

**Stdout:** Machine-readable output only—`envy hash`, `envy lua --eval`, future asset path queries. Never logs, progress, or diagnostics. Output that cannot be written (full disk, closed descriptor) fails the command; a reader that left early (`| head`) does too, silently.

**Stderr:** All human communication—logs, progress bars, warnings, errors. Thread-safe queue-based rendering.

### Immediate-Mode Architecture

**Stateless rendering:** TUI is pure function `(frame, width, now, ansi) → string`. Workers cache section frames; renderer reads at 30fps. No animation state—spinners computed from timestamps, progress bars show current values. Benefits: deterministic output, full unit testability, no state sync.

**Section state:** Vector of sections (allocation order = render order). Each: handle, active flag, cached frame. Worker thread calls `section_set_content(handle, frame)` on progress events; main thread renders all active sections each cycle.

**Render cycle (30fps):**
1. ANSI: clear previous progress region (cursor up, clear to end). Fallback: no-op.
2. Flush log queue (logs print in cleared space)
3. Get terminal width (syscall), current time
4. For each active section: `render_section_frame(cached_frame, width, ansi, now)`
5. ANSI: update line count for next clear. Fallback: throttle (2s), print if changed.

The region never outgrows the terminal: unfinished rows first, then `... N more`. The final frame shows every row.

**Critical ordering:** Clear BEFORE flush prevents logs from being erased. Logs print where old progress was; new progress renders below logs.

**Section frame types:**
- `progress_data`: percent (0-100), status string → `[label] status [=====>   ] 42.5%`
- `text_stream_data`: line buffer, line_limit, start_time → last N lines of build output with spinner
- `spinner_data`: text, start_time, frame_duration → animated `|/-\` computed from elapsed time
- `static_text_data`: text → `[label] text`

**Interactive mode:** Global mutex serializes specs needing terminal control (sudo, installers). Acquire locks, pauses rendering; release unlocks, resumes. RAII guard available.

**Integration:** Phases delegate TUI management to `tui_actions` helpers (`run_progress`, `fetch_progress_tracker`, `extract_progress_tracker`)—single-responsibility, consistent formatting, testable in isolation. `envy.run()` auto-creates `run_progress` when spec has `tui_section`; Lua code gets TUI integration automatically.

**Test API:** `#ifdef ENVY_UNIT_TEST` exposes `g_terminal_width`, `g_terminal_height`, `g_isatty`, `g_now` globals and `test::render_section_frame()` for pure rendering tests without TUI thread.

### Log Formatting

**Plain mode** (`init(std::nullopt)`): Clean output, no timestamps/severity prefixes. Threshold = info.
```
Fetching gcc-13.2.0.tar.xz...
Warning: Spec deprecated
Error: SHA256 mismatch
```

**Structured mode** (explicit `-v/--verbose` flag): Timestamps + severity on all messages.
```
[2024-10-19 12:34:56.123] [DEBUG] Cache miss for arm.gcc@v2
[2024-10-19 12:34:56.234] [INFO] Fetching gcc-13.2.0.tar.xz...
[2024-10-19 12:34:56.789] [WARN] Spec deprecated
```

### Thread Model

Main thread runs TUI render loop; worker threads push to thread-safe queues. Uniform 16ms log refresh; progress refresh at 16ms (TTY) or 1024ms (non-TTY). Workers call `tui::is_tty()` to choose progress bar style (animated vs. periodic snapshots). Progress library handles ANSI clear/redraw; TUI owns timing and queue orchestration.

### API Surface

```cpp
namespace envy::tui {
  enum class level { debug, info, warn, error };

  // Lifecycle
  void init(std::optional<level> threshold);  // nullopt = plain mode
  void run();                                 // Blocking render loop
  void shutdown();                            // Signal exit, flush queues
  bool is_tty();                              // Expose isatty(STDERR_FILENO)

  // Logging to stderr (thread-safe, printf-style, queued)
  void debug(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
  void info(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
  void warn(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
  void error(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

  // Stdout (queued with the log lines; a failed write fails the command)
  void print_stdout(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

  // Progress (thread-safe, retained-mode handles)
  struct progress_config { std::string label; /* style, type, etc. */ };
  int create_progress(progress_config cfg);
  void update_progress(int handle, float percent);
  void complete_progress(int handle);

  // Interactive subprocess handoff (RAII; takes the live region down, cursor and all)
  class interactive_mode_guard;

  // Output redirection (for testing)
  void set_output_handler(std::function<void(std::string_view)> fn);
}
```

**Implementation:** Flat namespace with module-internal state (global mutexes, queues, atomics)—avoids singleton boilerplate while maintaining single logical instance. Single log queue protected by mutex. Workers format messages via `vsnprintf`, append to queue. Progress state stored in retained-mode map—workers update percentage via handle whenever desired. Main thread drains log queue at 16ms intervals, always flushes logs, renders current progress state at 16ms (TTY) or 1024ms (non-TTY). Atomic bools for shutdown and pause coordination. Non-TTY mode skips ANSI codes.

### Interactive Input & Process Spawning

**REPL mode** (`envy lua`): TUI runs in interactive mode—logs bypass queue, go straight to stderr via `fprintf`. No render loop, no progress bars.

**Spec process execution:** one verb, `envy.run(script, opts)`, in three modes:

- default — stdout/stderr piped line-by-line to `tui::info()`, stdin closed; build output appears as logs
- `capture = true` — stdout/stderr collected into the returned `{ exit_code, stdout, stderr }`; pair with `check = false` for silent probes like `brew list | grep foo`
- `interactive = true` — envy's stdin; stdout and stderr both go to envy's stderr. An `interactive_mode_guard` clears the progress bars and hands back the cursor, then the child runs; the render loop idles on an atomic flag and redraws on release, hiding the cursor again as it paints

**Lifetime:** each running script is a `live_script` slot in a fixed table (`termination.cpp`) holding its pid, readable from a signal handler. Phase scripts lead their own session (`setsid`) and die outright, on failure and when a signal ends envy. SETUP and `interactive` scripts share envy's foreground group (a background group's `sudo` prompt would stop on SIGTTIN); the handler forwards them the signal, then SIGKILLs what is left after 2 s. A script starts with SIGINT at its default, even when envy inherited it ignored (`envy install &` in a script); ignored now means the script's own `&`, which is how an envy below tells it may outlive its caller. No one `killpg` ends a script—ninja, `timeout` and `set -m` give each job a group, and macOS signals a group member by member while the rest fork on—so every kill is a `script_tree`: the script's descendants plus whatever sits in a session or group they made, stopped, looked for again, killed, until a look finds none. Ctrl-Z stops the same set. No handler runs on SIGKILL. Windows: one kill-on-close job for all, plus one per phase script. POSIX: a watcher, which envy forks before its first script and waits for before it exits or execs (an orphan would stay a zombie in a container without an init). In a session of its own, under another name on Linux so that `pkill envy` misses it, it shares the slots' pages and reads a socket whose other end only envy holds; at EOF it ends each `script_tree` left. No script starts until it says it is watching. It looks only once envy is gone, so a SETUP or `interactive` script killed with envy no longer leads to what it put in other groups; a phase script's session still does.

**Temp paths:** every `scoped_path_cleanup`—scripts, partial downloads and exports, the pinned envy, depot indexes, mirror staging—also takes a slot in a second table; the handler unlinks its files, then removes the directories that held nothing else. Trees stay: a SETUP pair's `envy-setup-*` and a depot `FETCH`'s `envy-depot-*` in TMPDIR, if tools wrote there, and `.envy-tmp-clone` in an interrupted `envy fetch` of a repository, which the next clears. So does everything after `kill -9`, and on Windows, which refuses to delete an open file.

**Platform abstraction:** Unix uses `fork()`/`execve()`/`pipe()`/`dup2()`, closing every descriptor above stderr in the child. Windows uses `CreateProcess()`/`STARTUPINFOEX` with redirected handles and a `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` of exactly the three stdio handles (#401); CRT/iostream opens are inheritable, so without the list a child holds open every file envy has open. Third-party spawners (AWS `credential_process`, libarchive's external decoders) still inherit everything. Both hide behind `envy::process` interface. Terminal control via `isatty()`/`_isatty()` + ANSI escape codes (Windows 10+ `ENABLE_VIRTUAL_TERMINAL_PROCESSING` via `SetConsoleMode`). Every envy executable embeds `src/resources/windows_utf8.manifest`: UTF-8 is the process code page (Windows 10 1903+), so narrow strings—`path::string()`, the CRT's `fopen`/`getenv`, Lua's `io`/`require`—agree with the UTF-8 every `envy.*` API reads.

## Testing

### Unit Tests

Side-by-side with source: `src/cache/lock.cpp` + `src/cache/lock_test.cpp`. Doctest C++ single-file amalgamation; automatic registration. All test `.cpp` files compiled directly (no static archive) into `out/build/envy_unit_tests` executable. Runs as CMake build step; touches `out/build/envy_unit_tests.timestamp` on exit 0. Top-level targets: `envy` tool + test timestamp. `./build.sh` builds everything—tests run automatically.

### Functional Tests

Python 3.13+ stdlib only (`unittest`—no third-party deps). Windows needs long paths on (`LongPathsEnabled`); the harness exits at startup naming the fix otherwise. Located in `functional_tests/` flat (no subdirs). Parallel execution; each test uses isolated cache directory via `ENVY_TEST_ID` environment variable. Per-test cleanup via fixtures (context managers).

**One binary:** Tests run `out/build/envy`—the shipped artifact, no test-only commands or hooks. A sanitizer build (`./build.sh --sanitizer=asan|ubsan|tsan`) instruments that same `envy` and skips stripping it. Everything drives public commands—`install --manifest` over a generated manifest runs any spec through the engine. Test knobs are environment variables production honors (`ENVY_FETCH_ATTEMPTS`, `ENVY_GIT_TIMEOUT_MS`, `ENVY_TEST_FALLBACK_THROTTLE_MS`, `ENVY_TEST_SELF_VERSION`, `ENVY_TEST_NO_SYMLINKS`). What only a C++ test can reach—a throw from inside libc++'s dylib—is unit-tested (`sol_util_tests.cpp`).

**Cache testing:** `test_cache.py` races real `envy install` runs over one cache-managed spec whose INSTALL parks on a marker file; the waiter's TUI row (`TERM=dumb`, `ENVY_TEST_FALLBACK_THROTTLE_MS=0`) proves it blocked on the lock, and `Popen.kill()` stands in for a crash. Outcomes come from the trace (`cache_hit.fast_path`, `cache_miss` = this process staged, `lock_acquired`/`lock_released`, `cache_entry_finalized.disposition`). On POSIX a test can hold envy's fcntl lock itself (`test_config.lock_exclusive`), naming the lock from a discovery run's trace. Single-process layout, lock naming, and stale-`pkg/` clearing are unit-tested in `cache_tests.cpp`.

**Spec testing (future):** Test specs embedded as string literals, written to temp dirs—namespace `functionaltest.*` (e.g., `functionaltest.gcc@v1`). Specs use filesystem `fetch` for speed; HTTP tests spawn local servers separately.

**CI:** GitHub Actions on Darwin/Linux/Windows × x64/arm64.
