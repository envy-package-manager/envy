# Cache Design

## Overview
- Single cache root holds specs and packages; entries become immutable once marked complete so
  readers never lock. The root is either the user-wide default (`~/Library/Caches/envy`,
  `$XDG_CACHE_HOME/envy`, `%LOCALAPPDATA%\envy`) or a project-local tree named by
  `@envy cache-local`; see "Override Precedence" in docs/envy-init.md. Package entries carry no
  project component, so a shared root dedups heavyweight packages across every project and git
  worktree that points at it.
- Scene-aware locking: exclusive while building, lock-free after `envy-complete` appears; install directories live beside final paths for atomic rename.
- Project-local (`local.*`) specs stay in the repo tree and bypass the shared cache.
- **A local tree reads the user-wide one; it never writes to it.** Borrowing an already-cached
  envy binary saves a redundant download (see "Envy Binaries"). Populating the user-wide tree —
  entries, `latest`, shell hooks — never happens on a local project's behalf, which is the whole
  point of asking for a local tree. `envy cache --shared` is the one exception, and only because
  it is the command that stops the project being local.

## Layout
```
~/.cache/envy/
├── envy/                         # Envy binaries + types (self-deployed)
│   └── {version}/
│       ├── envy                  # Binary (or envy.exe on Windows)
│       └── envy.lua              # lua_ls type definitions
├── specs/                        # Lua sources and bundles (one entry per source)
│   └── corporate.toolchain@v3/
│       └── blake3-{source_hash}/ # Keyed on the source, not identity alone
│           ├── envy-complete     # Written only once the spec loads (see below)
│           ├── pkg/              # spec.lua, or an unpacked bundle
│           ├── fetch/            # What a fetch committed; emptied each attempt
│           └── work/             # Ephemeral workspace (wiped each attempt)
├── packages/                     # Package entries (one per identity/options/platform)
│   └── {namespace}.{name}[~{label}]@{version}/  # label: slugged DISPLAY, never keyed
│       └── {platform}-{arch}-blake3-{hash}/
│           ├── envy-complete
│           ├── envy-vendor-{sel} # Pristine vendor digest, one per VENDOR selector set
│           ├── pkg/              # The payload; INSTALL writes here, readers read here
│           ├── fetch/            # Fetched files; a finished entry keeps them only whole
│           ├── fetched-before/   # Earlier attempts' files; a retry takes those SHA256 vouches for
│           ├── envy-fetch-imported # fetch/ came whole from an archive; one attempt uses it
│           └── work/             # Ephemeral workspace, wiped each attempt
│               ├── stage/        # Build staging tree
│               └── tmp/          # Scratch
├── commands/                     # COMMANDS scripts PowerShell or a custom file shell runs
│   └── {hash16}{ext}             # Named by extension + content; written once, kept
├── shell/                        # PATH hooks, sourced from the user's profile
│   └── hook.{bash,zsh,fish,ps1}  # User-wide only -- absent from a project-local tree
└── locks/
    ├── {packages|spec|envy}.*.lock
    ├── envy.latest.lock          # Held to compare and replace envy/latest
    └── install.{hash16}.lock     # One per manifest path: one install of it at a time
```

## Envy Binaries

The `envy/` directory stores envy binaries and their lua_ls type definitions. The launchers and `reexec` look here before downloading, in order:

1. `$CACHE/envy/$VERSION/envy` — the project's own tree, always tried first
2. `$USER_WIDE/envy/$VERSION/envy` — **only** for a local tree with no `@envy sha256sums`

A candidate that is not a regular, non-empty, executable file is skipped rather than run: `[[ -x ]]` and `if exist` both accept a directory and a file truncated to zero, and exec'ing either kills the launcher instead of falling through. If no candidate survives, the launcher or `reexec` downloads to a temp dir, runs the download once as `cache --self-deploy` (a launcher names its project, never a root, so envy places itself), deletes the dir and execs the cache copy. The download runs from temp instead when nothing landed (an unwritable cache, a release predating the flag) and for a command naming another tree (`--cache-root`, `--project`, `cache --local`/`--shared`), where a launcher's pass would fill the wrong one.

The second candidate exists because a version-pinned envy binary is the same bytes in every project, so re-downloading 20 MB per checkout is pure waste. It is read-only: the binary that ends up running still self-deploys into the project's own tree, which is what keeps a populated local cache runnable after being tarred to a machine with no user-wide cache at all. A **sums pin turns it off** — the fast path never re-hashes, and the user-wide tree is written by every other project on the box, so a pinned project must not run bytes it never attested. A shared tree never looks in a project-local one: a hostile clone shipping its own `envy/<ver>/envy` would be arbitrary code execution on the first launcher run.

A command deploys only into the cache it resolves for its own work: its project's (`install`, `run`, `cache`, `import`, …), the tree `cache --local`/`--shared` records, the user-wide one for `init` and for `shell` outside a local-cache project. The rest (`version`, `hash`, `use`, `deactivate`, …) deploy nowhere, as does any command whose manifest envy rejects. Deploying:

1. **Lock-free check:** If `$CACHE/envy/$VERSION/envy` is runnable with `envy.lua` beside it, continue immediately
2. **Acquire lock:** `$CACHE/locks/envy.$VERSION.lock` (exclusive, blocking)
3. **Re-check:** Another process may have completed deployment while waiting
4. **Deploy:** Copy self to cache, extract embedded types alongside
5. **Release lock:** Move `$CACHE/envy/latest` forward if older, under its own lock, then continue with requested command
6. **Shell hooks:** written only when the root is *not* a project-local tree

This uses the same locking strategy as spec and package installation (see Locking & Workspace Lifecycle below). Multiple concurrent envy instances (parallel CI, multiple terminals) safely coordinate without corruption or duplicate work. Each version is self-contained; deleting `envy/1.2.3/` removes that version completely.

## Vendor Digests

A vendored package carries a **pristine digest** beside its payload:
`envy-vendor-{sel}`, where `sel` is the leading 16 hex of BLAKE3 over the canonical VENDOR
selector list. It holds the subtree digest of exactly what those selectors take out of
`pkg/`. Keyed on the selector set, not the package, because a package entry's cache key
covers its identity and options but not its spec's *contents* — editing a spec's `VENDOR`
list in place would otherwise be served the old digest forever.

Written by the vendor phase, only for packages the run vendors and only into a completed
entry: a kill mid-install cannot leave the digest of a payload the next attempt replaces.
Adding a file to a completed entry is safe because `util_write_file` is temp+rename and the
content is a pure function of bytes that never change.

This is the *only* record vendoring keeps: the vendor phase hashes a destination whole and
compares it against this digest. There is no project-side stamp — the destination's own
contents answer the question, so a vendored tree committed to git is adopted as-is on a
machine that has never run envy. See "Vendoring" in `docs/architecture.md`.

## Keys
- **Spec/bundle**: `{identity}/blake3-{hash}` where `hash` is the leading 16 hex chars of BLAKE3 over the canonical source — URL + sha256, git URL + ref (+ submodule selection), a local archive's path (directories canonical, a symlinked file as named; project-relative inside the declaring project, however written, plus its sha256; absolute outside it), or a local file's sha256 alone. Identity alone would not do: a complete entry is never revalidated, so repointing a spec at a new source must land on a new entry rather than serve the old bytes. Keys for paths inside the declaring project hold no checkout location, so clones and worktrees share those entries. A custom fetch keys on its declaring file (project-relative inside the project), its `source.dependencies` and the function: its source lines and what it captured, so an edit fetches again. One that names `envy.PROJECT_ROOT`, or captured a directory of the project's, reads what no key can see: it also keys on the checkout, and clones fetch their own.
- **Package**: `{identity}/{platform}-{arch}-blake3-{hash}` where `hash` is the leading 16 hex chars of BLAKE3 over the canonical key, every dependency's hash, bundles aside, and the `DEFAULT_SHELL` its scripts run in (`docs/products.md`, Cache key); computed at `pkg_check`, before any download, so locks can be acquired early.
- **Label**: a spec's `DISPLAY`, slugged — runs outside `[A-Za-z0-9._-]` become one `-`, edges trimmed, 32 bytes max — rides between name and `@`: `envy.github` cloning nanoprintf at tag `v0.5.4` lands in `packages/envy.github~nanoprintf-v0.5.4@r1/`. It tells one spec's instances apart for `ls`, `du`, and `rm`; it never enters the hash, lock, or depot key, and `~` cannot occur in an identity, so it strips cleanly. `~` because it is RFC 3986 unreserved: depot URLs carry it verbatim, where S3 would read a `+` as a space. It is still part of the path: editing a spec's `DISPLAY` moves its entries, refetching into a new directory and orphaning the old one. Exported archives carry it (`envy.github~nanoprintf-v0.5.4@r1-darwin-arm64-blake3-{hash}.tar.zst`) so `envy import` lands where install looks.

## Locking & Workspace Lifecycle

### General Lock Behavior
- Locks: POSIX `fcntl(F_SETLKW)` / Windows `LockFileEx`; blocking exclusive locks only during creation. `install.{hash16}.lock` is the exception: `install`, `vendor` and a COMMANDS pass wait on it, but one under an install of the same manifest (`ENVY_INSTALLING`) only tries it, since its holder is waiting on that caller.
- Patterns:
  1. Lock-free read: check `envy-complete`; if present, return path immediately.
  2. Exclusive creation: grab lock, re-check marker (someone else may have finished), proceed if still missing.
- Lock files (`locks/...`) exist only while holding the lock—`cache::scoped_entry_lock` destroys them on destruction.

### Cache-Managed Packages (Standard)
- Acquisition ensures `packages/{entry}/pkg/` and `packages/{entry}/work/` exist.
- Workspace separates `fetch/` and `fetched-before/` (persist across failures) and `work/` (ephemeral, wiped each attempt).
- Per-file caching: the key ignores spec text, so a retry may run an edited `FETCH`. Each attempt moves the old `fetch/` into `fetched-before/` and starts empty; files the current `FETCH` declares come back if their SHA256 still matches, everything else downloads again. What does not come back waits there until the entry completes, so an attempt that is killed, or whose `FETCH` is a typo, costs no download. An imperative `FETCH` (`envy.commit_fetch`) reruns whole. A download that fails its SHA256 is deleted.
- `envy-fetch-imported` means an archive supplied everything `FETCH` would, so `FETCH` is skipped. The attempt that uses it removes it: after a failed build the next imports or fetches again. It sits outside `fetch/`, which a verb may copy whole.
- A finished non-`EXPORTABLE` entry keeps `fetch/` for `envy export`, as `FETCH` left it: files verbs added are dropped. If a verb moved or rewrote one, or `FETCH` left its work elsewhere—a git clone in `work/stage/`, files never committed out of `tmp_dir`—`fetch/` is dropped and export refuses.
- On success (INSTALL returns successfully), `mark_install_complete()`:
  - Deletes `work/`, and `fetch/` unless kept for a fetch-only export
  - Creates `entry/envy-complete`, holding the newest date envy's extraction gave an entry (seconds since 1970; empty without one), then flushes the entry directory; failing to is the package's error
- Crash recovery: next locker deletes everything in the entry but `fetch/`, `fetched-before/` and `envy-fetch-imported`—in a spec or bundle entry, everything.

### SETUP Pair Entries (Ephemeral Cache)
- Host-side work lives in `SETUP` pairs (`{ name = { CHECK, INSTALL, DEPENDS? } }`); user-managed specs (`USER_MANAGED = true`, resolved once during `phase_spec_fetch`) define only pairs, cache-managed packages may add opt-in pairs beside their payload
- Each running pair acquires an ephemeral entry keyed `BLAKE3(format_key() + "|setup:" + name)`; lock calls `mark_user_managed()` to signal ephemeral workspace. Selected pairs run as parallel tasks, so one package may hold several ephemeral pair entries concurrently
- Pair INSTALL modifies the host; workspace never persists to cache
- On completion (lock destructor detects `user_managed_` flag):
  - Entire `entry_dir` deleted (no `pkg/` rename)
  - Cache entry fully purged—no persistent artifacts
  - Lock file deleted
- Subsequent runs use the pair's CHECK verb (not cache marker) to skip work
- Crash recovery: next locker deletes entire stale entry, starts fresh. A pair whose CHECK already passes is never locked again, so an entry left by an INSTALL killed after its work was done stays until the cache is cleared; nothing reads it

### Lock Destructor Three-Way Branch
The `scoped_entry_lock` destructor never throws and handles three distinct completion modes:
1. **Success (completed_):** `mark_install_complete()` already finished the entry; nothing to do
2. **User-managed (user_managed_):** Ephemeral workspace no longer needed
   - Delete entire `entry_dir` (all subdirectories)
   - No `envy-complete` marker created
3. **Failure (neither flag set):** Cache-managed package failed
   - Conditional purge: if `pkg/` is empty and nothing was ever fetched, delete entry
   - Otherwise preserve what was fetched for per-file cache reuse

## Integrity & Verification

**Specs:**
- **Declarative sources (URL):** Manifest supplies SHA256; Envy downloads to temp, verifies hash, moves to cache on match. Mismatch = hard failure.
- **Declarative sources (git):** Manifest supplies `ref` (full commit sha, or an advertised branch/tag); Envy fetches that commit, shallow where the server allows, and checks it out. No separate SHA256 needed: the commit hash is the fingerprint, and with `submodules` the parent's tree pins every submodule's commit.
- **Custom fetch functions:** API-enforced per-file verification. `ctx:fetch(url, sha256)` and `ctx:import_file(src, dest, sha256)` verify before writing to cache. Custom fetch cannot bypass (no direct cache directory access).
- **Verification timing:** SHA256 computed at fetch time only; never re-verified from cache (`envy-complete` marker signals immutable entry).

**Packages:**
- Specs declare expected hashes for downloads; verification happens before extraction and during per-file cache reuse.
- Per-file caching: declarative fetch arrays with SHA256 verification enable cache reuse across partial failures. On each attempt, declared files an earlier one left are verified by SHA256: a match is reused, a mismatch downloads again, an undeclared file never returns.
- Trust chain: once spec passes integrity, its declared downloads inherit trust. Files without SHA256 cannot be cached (always re-downloaded).

## Operational Scenarios

### Spec Fetch

The entry is finalized last, never at fetch time: `envy-complete` is trusted forever after, so it is written only once the fetched bytes have proven to be a loadable spec declaring the expected identity (a bundle: a parseable manifest whose identity matches and whose specs validate). A throw before that drops the lock uncompleted, the destructor scrubs the entry, and the next run refetches. Marking first would bake a 404 body or a malformed bundle into an entry that fails identically forever.

1. **Declarative URL (first fetch):** miss → lock → download to `pkg/spec.lua` → verify SHA256 if pinned → load spec, check IDENTITY → touch `envy-complete` → release.

2. **Declarative git (first fetch):** miss → lock → clone into `pkg/` at `ref` → load `pkg/spec.lua`, check IDENTITY → touch `envy-complete` → release.

3. **Custom fetch (first fetch):** miss → lock → call fetch function (ctx.tmp_dir, ctx.fetch, ctx.commit_fetch) → move `fetch/spec.lua` to `pkg/` → load it, check IDENTITY → touch `envy-complete` → release.

4. **Bundle (first fetch):** miss → lock → download/clone/copy into `pkg/` → parse `pkg/envy-bundle.lua`, check BUNDLE identity, validate every declared spec → touch `envy-complete` → release.

5. **Concurrent spec fetch:** waiter blocks on lock; when creator finishes, waiter rechecks `envy-complete` and returns path without refetching.

6. **Source changed:** a new URL, ref, or path hashes to a different entry — a miss, not a stale hit. The old entry stays valid for anyone still declaring the old source.

### Package Install

1. **First package install**: miss → lock → create `pkg/` + `fetch/` + `work/` → download into `fetch/` → verify SHA256 per file → stage sources in `work/stage/` → write payload into `pkg/` → delete `fetch/` + `work/` → touch entry `envy-complete` → release.

2. **Concurrent package install**: waiter blocks on lock; when creator finishes, waiter rechecks `envy-complete` and returns final path without recaching.

3. **Crash recovery**: crash leaves a partial `pkg/` (and maybe `fetch/` + `work/`); next locker deletes everything but what was fetched and restarts; `FETCH` reuses the files it declares whose SHA256 still matches.

4. **Partial failure recovery**: partial download leaves some files in `fetch/`; next attempt verifies cached files by SHA256, reuses cache hits, only downloads missing/corrupted files.

5. **Multi-project sharing**: identical `(identity, options, platform, hash)` reuses the same package directory; no duplication.

6. **Depot import**: hit → lock → download beside the entry → extract into `work/import/` → rename its `pkg/` (done) or `fetch/` (build continues) over the entry's; the download and `work/import/` go either way. Any failure—download, SHA256, a corrupt or truncated archive, one holding neither `pkg/` nor `fetch/`—warns and builds from source; nothing partial reaches `pkg/` or `fetch/`. An entry already marked `envy-fetch-imported` downloads nothing. A `fetch/` the import replaces loses that marker first, so one it half-cleared is refilled; a held marker stops the import before `fetch/` is touched. `depot_check` traces `sha_mismatch` for SHA256 and `import_failed` for the rest; a failed download warns untraced. A symlink the host cannot create (Windows without Developer Mode or elevation, or a cache volume without links: FAT, exFAT, some network shares) fails the package outright—a source build makes the same link. `envy import <archive>` takes the same path and fails instead.

7. **Install trusts only its own `pkg/`**: a populated `pkg/` is the payload only when this run could have written it—a BUILD (handed `install_dir`) or INSTALL. Otherwise the staged tree replaces it, or, with nothing staged, the package fails.

### SETUP Pair Install

1. **First run with CHECK=false**: pair CHECK returns false (not satisfied) → pair lock acquired, `mark_user_managed()` called → post-lock re-CHECK returns false → pair INSTALL runs against `project_root` and modifies the host (udev rules, brew install, etc.) → CHECK runs once more, warning if still false → lock destructor detects `user_managed_` flag → entire `entry_dir` deleted → lock released.

2. **Second run with CHECK=true**: pair CHECK returns true (already satisfied) → no lock acquired → pair skipped.

3. **Concurrent install**: Process A checks (false) → acquires pair lock, marks user-managed, re-checks (false) → runs INSTALL. Process B checks (false) → blocks on lock. Process A completes, destructor purges entry. Process B acquires lock, re-checks (NOW true, A finished) → releases lock immediately without running INSTALL.

4. **Selection isolation**: pair selection is per-referrer (manifest or dependency entries) and never hashed—projects sharing the user-wide cache reuse one payload entry while each run evaluates only its explicitly selected pairs (no selection = no pairs, any package type).
