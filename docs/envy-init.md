# envy init - Bootstrap Loader Design

## Philosophy

Envy's core promise: **100% project-localized tooling with zero system installation.** Users clone a repo and run `./envy install`—no homebrew, no apt, no manual downloads. The bootstrap loader is the final piece of this puzzle: envy itself requires no installation.

The bootstrap scripts (`envy` for Unix, `envy.bat` for Windows) each:
1. Read the pinned envy version from the manifest (`@envy version`)
2. If missing, fall back to the version stamped into the script (with warning)
3. Look for that version in the project's cache, then — for a local tree with no
   `@envy sha256sums` — in the user-wide one
4. Download if neither has it (over HTTPS from GitHub or configured mirror)
5. Attest the archive against `SHA256SUMS`, if the manifest pins one
6. Execute the binary with all arguments

**Version stamping:** `envy init` stamps its own version in two places:
- The manifest (`-- @envy version "1.2.3"`) — primary source of truth
- The bootstrap scripts (`FALLBACK_VERSION="1.2.3"`) — recovery if directive deleted

`--envy-version X.Y.Z` re-execs into that release first, so both stamps—and the extracted types—come from it rather than from whichever envy happened to be on `PATH`.

The version is the *only* project value a script carries. The mirror and the sums pin are read from the manifest at run time, never stamped—see **Mirror precedence** below.

**Fast path:** If envy is cached, the bootstrap adds ~0ms overhead—it's just `exec`.

**Self-deployment:** Envy handles its own cache installation. The bootstrap script execs a cached binary; a fresh download first installs itself (`cache --self-deploy`), its temp dir is deleted, and the cache copy runs. See `docs/cache.md` for when a download runs from temp instead. A command that resolves a cache checks for this envy there; if missing, it copies itself in and extracts types alongside. This keeps bootstrap scripts simple (no `mkdir`, no knowledge of cache internals) and makes envy the single source of truth for cache structure. A binary borrowed from the user-wide tree is copied into the project's own on the same pass, so the local tree ends up self-contained either way.

**Concurrent installation:** Multiple envy instances may attempt self-deployment simultaneously (e.g., parallel CI jobs, multiple terminals). Envy uses the same cache locking strategy as spec and package installation: acquire exclusive lock on `$CACHE/locks/envy.$VERSION.lock`, check if already deployed (another process may have finished), deploy if still missing, release lock. Lock-free fast path: if `$CACHE/envy/$VERSION/envy` exists, skip locking entirely.

---

## Command Signature

```
envy init <project-dir> <bin-dir> --platform=posix|windows|all [--envy-version=X.Y.Z] [--mirror=URL] [--pin-sums]
```

- `project-dir`: Where manifest (`envy.lua`) and IDE config (`.luarc.json`) live; one already holding `envy.lua` is refused—`install --sync-only` restamps, `envy use` retargets
- `bin-dir`: Where bootstrap script (`envy`) lives. Relative values resolve against `project-dir`, not the cwd—`envy init proj bin` writes `proj/bin` from anywhere. A bin dir outside a root project warns: its scripts resolve whichever project encloses them
- `--platform`: Required, no default; stamped as `@envy platforms`
- `--envy-version`: Initialize the project at this version instead of the running binary's. Every version `init` writes is the running binary's, so this re-execs into the requested one—downloading it if the cache lacks it—and that binary does the init. The flag is parent-side and is stripped from the child's argv: a plain `init` stamps its own version, which is the requested one, and every release predating the flag would reject it as an unknown option. A dev build (0.0.0) or `ENVY_NO_REEXEC` cannot re-exec: `init` warns and stamps itself
- `--mirror`: Override default GitHub releases URL (for enterprise/air-gapped environments). Also where `--envy-version` downloads the requested release from, since the flag's value is the `@envy mirror` the project is about to get—so precedence is the usual `ENVY_MIRROR` > `--mirror` > envy upstream, and an air-gapped init needs no env var
- `--pin-sums`: Fetch this release's `SHA256SUMS` and pin its hash, so bootstrap attests every envy binary it downloads. Needs network; fails before writing anything. Runs after the `--envy-version` re-exec, so the pin describes the version actually stamped

---

## Files Created

| File | Location | Checked In | Purpose |
|------|----------|------------|---------|
| `envy` | bin-dir | Yes | Unix bootstrap script (bash); `posix`/`all` |
| `envy.bat` | bin-dir | Yes | Windows bootstrap script (batch); `windows`/`all` |
| `envy.lua` | project-dir | Yes | Manifest with `@envy` directives |
| `.luarc.json` | project-dir | Yes | lua_ls IDE config (written if absent) |

---

## @envy Directives

Bootstrap metadata lives in specially-formatted comments at the top of the manifest. This ensures:
- **Formatter-resistant**: Lua code formatters don't touch comments
- **Visually distinct**: Users immediately see these are "special"
- **Grep-friendly**: Simple regex parsing in bootstrap script

### Syntax

```lua
-- @envy <key> "<value>"   -- anything after the closing quote is ignored
```

One form, read identically by envy, both launchers and all four shell hooks: `--`, blanks, `@envy`, blanks, a `[a-z0-9-]` key, blanks, a quoted value. Blanks are spaces and tabs. **No escapes**—the value is the bytes up to the next `"`. envy rejects anything a reader could see differently:
- a header comment starting `@envy` in any other form (`--@envy`, `version"1.2.3"`, unquoted, `Version`);
- a value that is empty, padded, non-ASCII, holds a control byte or `!` (envy.bat reads the codepage and expands `!`);
- a key given twice—no "last wins" for readers to disagree on;
- `version` not `MAJOR.MINOR.PATCH`; `root` not `"true"`/`"false"`; the removed `bin-dir` (hooks read `bin`).

An unknown key is an error under the envy `version` pins (a typo) and a warning under any other—unpinned, a `0.0.0` dev build, `ENVY_NO_REEXEC`—which must read past it to re-exec. The removed `deploy` is judged the same way, naming its removal: every install stamps product scripts. Errors name the file. Spec and bundle headers share this grammar. Launchers and hooks ignore unknown keys, but the launchers refuse before any network what envy rejects only after they acted: a malformed, padded, empty or repeated directive, or a non-`MAJOR.MINOR.PATCH` `version`. One gap: envy.bat cannot see `!`—delayed expansion eats it first.

### Available Directives

| Directive | Required | Description |
|-----------|----------|-------------|
| `schema` | Optional | Reserved; parsed and currently unused |
| `version` | Yes* | `MAJOR.MINOR.PATCH` envy release to pin |
| `root` | Optional | `"false"` keeps the upward walk going past this manifest |
| `bin` | Optional | Directory holding the bootstrap launchers, relative to the manifest. No drive letter, leading separator, `~`, `$` or `%`; `.` and `..` are legal, and `install` judges an escaping one |
| `platforms` | For `install` | `"posix"` (darwin, linux), `"windows"` or `"all"`: the OSs the bin dir serves. See **Platforms** below |
| `cache-local` | Optional | Project-local cache tree, **relative to the manifest**. Declaring it makes local the project's default |
| `cache-mode` | Optional | `"local"` or `"shared"`; only needed to override what `cache-local` implies |
| `state-dir` | Optional | Where the override markers live, relative to the manifest. Default: the manifest's own directory |
| `mirror` | Optional | Override download mirror: `https://…` or `s3://bucket/prefix` |
| `sha256sums` | Optional | 64 hex digits: sha256 of the release's `SHA256SUMS`. Attests every downloaded archive; requires `version` |

*If `version` is missing, bootstrap resolves it from the mirror's `latest` file (written by `envy mirror-envy`), then—for non-s3 mirrors only—from the **end** of GitHub's latest-release redirect chain, then from the version stamped when `envy init` created the scripts. A repo rename or org transfer inserts a hop whose own trailing segment is still `latest`, so only the chain's end names the tag. Either network tier is discarded with a warning unless it yields `MAJOR.MINOR.PATCH`; a `vlatest/` download URL merely 404s, which a mirror bucket without `s3:ListBucket` masks as a 403.

**Mirror precedence** is `ENVY_MIRROR` env > `@envy mirror` > envy upstream, identically in the bootstrap scripts and in the running binary; an empty `ENVY_MIRROR` is unset. Trailing slashes are stripped: for `s3://` a doubled slash is a distinct, nonexistent key.

The scripts carry **no project configuration**—only envy's own upstream URLs are stamped, so a given envy version emits byte-identical scripts for every project. `--mirror` writes `@envy mirror` to the manifest and nothing else. A stamped copy would be unreachable (the parsed directive outranks it) except when the directive is deleted, and then it resolved the script to the stale mirror while the re-exec'd binary went to upstream—two binaries for one project.

**`s3://` mirrors** require AWS CLI v2 on `PATH`—the bootstrap shells out to `aws s3 cp`, because curl cannot sign requests and no envy binary exists yet. Region and credentials resolve from the environment/profile exactly as for every other AWS tool; run `aws sso login` first for a credential-gated bucket. Note a stale exported `AWS_ACCESS_KEY_ID` silently beats a fresh SSO session. Prefer `https://` for public distribution to keep bootstrap dependency-free. Bucket names must use hyphens, not underscores.

**Platform-specific cache:** removed. `cache-local` is one relative literal for every platform; see the precedence section below. `~`, `$VAR` and `%VAR%` are rejected, not expanded—an absolute cache root is `ENVY_CACHE_ROOT`'s job.

### Parsing Regex

```
^[ \t]*--[ \t]+@envy[ \t]+([a-z0-9-]+)[ \t]+"([^"]*)"
```

### Who Parses

Launchers, shell hooks and envy all parse `@envy` directives:

| Parser | When | Why |
|--------|------|-----|
| Bootstrap scripts | Before envy exists locally | Need `version` to know which binary to download; `cache` and `mirror` to know where/how; `sha256sums` to attest it |
| Shell hooks | Every directory change | Need `root` to find the project, `bin` for `PATH`, `version` to skip a pre-`activate` envy |
| Envy runtime | After bootstrap, during execution | Need `cache` for type extraction path; `version` for cache key; `mirror` and `sha256sums` for re-exec |

The parsing logic is intentionally simple—a per-line regex—so bash, batch, the shell hooks and C++ all implement it identically. All seven walk to the manifest as `discover()` does: up to a `.git` directory or the filesystem root, the first root manifest, else the topmost `root "false"` one. Every reader bounds the scan by the header itself rather than by a line count: blank lines and comments, stopping at the manifest's first line of code. A line cap would cut both ways—dropping a directive under a long preamble, and honoring a directive-shaped comment inside the package table—and either way the launcher would resolve a version or mirror the binary it execs ignores.

---

## Sample Manifest

```lua
-- envy.lua - Project manifest
-- @envy version "1.2.3"
-- @envy cache-local "out/.envy"
-- @envy mirror "https://internal.corp/envy-releases"

PACKAGES = {
    { spec = "local.python@v1", source = "envy/specs/python.lua" },
    {
        spec = "arm.gcc@v2",
        source = "https://specs.example.com/gcc.lua",
        options = { version = "13.2.0" },
    },
}
```

Minimal manifest (only required directive):
```lua
-- @envy version "1.2.3"

PACKAGES = {
    { spec = "local.python@v1", source = "envy/specs/python.lua" },
}
```

---

## Cache Location

### Platform Defaults

| Platform | Default Cache Root |
|----------|-------------------|
| macOS | `~/Library/Caches/envy` |
| Linux | `${XDG_CACHE_HOME:-~/.cache}/envy` |
| Windows | `%LOCALAPPDATA%\envy` |

An empty or relative `HOME`, `XDG_CACHE_HOME` or `LOCALAPPDATA` counts as unset—a relative root would move with the cwd. Windows reads `LOCALAPPDATA` alone; `%USERPROFILE%\AppData\Local` is only its default, so guessing could name a second cache.

### Override Precedence (highest to lowest)

1. `--cache-root` / `ENVY_CACHE_ROOT` — one tier; **must be absolute, with no `..`**
2. Mode, first match wins:
   1. `<state-dir>/.envy-cache-local` or `.envy-cache-shared` — the user's choice for this project
   2. `ENVY_CACHE_MODE_OVERRIDE` — the user's choice for every other project
   3. `@envy cache-mode`
   4. `@envy cache-local` present ⇒ local
   5. otherwise ⇒ shared
3. local ⇒ `<manifest dir>/<cache-local>` (default `.envy/cache`); shared ⇒ platform default

**A local tree reads the user-wide one; it never writes to it.** The only thing it reads is an
already-cached envy binary, so a clone does not re-download 20 MB the user already has — see
"Envy Binaries" in docs/cache.md for the conditions. Everything a local run *writes* — package and
spec entries, `envy/`, `envy/latest`, `locks/` — lands inside the project's own tree, and shell
hooks are skipped entirely rather than written somewhere outside it. `envy cache --shared` is the
one exception, because it is the command that stops the project being local: it deploys into the
tree the project is about to start using, which is what makes opting out of a fresh clone's local
cache cost nothing when the user already has that version.

Every tier resolves to an absolute, normalized path. `cache-local` and `state-dir` anchor to the **manifest's directory**, never the cwd, so one manifest names one tree from every working directory—otherwise each subdirectory would refetch the whole package set into a tree of its own, and the relative root would leak into `envy product` output and into phase `stage_dir`/`install_dir`.

**No variable expansion anywhere.** `cache-local` and `state-dir` accept one or more non-empty path components, none of them `.` or `..`, with no drive letter, leading separator, `~`, `$`, or `%`. Anything else is an error naming `ENVY_CACHE_ROOT` as the alternative. This is what lets the two bootstrap launchers and both binary paths implement one rule identically; three different expansion grammars across four readers is what this replaced. A relative override is rejected, not absolutized—envy would anchor it to its cwd while the launchers took it verbatim; a `..` is rejected, not collapsed—envy collapses text, the OS walks missing and symlinked directories. Either fails any command that resolves a cache, before it writes.

**Overriding every project.** `ENVY_CACHE_MODE_OVERRIDE=shared` in a shell profile keeps clones whose manifests ask for a local cache on the user-wide one; `local` does the reverse, into `cache-local` or `.envy/cache`. It overrides *manifests*: a recorded `envy cache --local`/`--shared` still wins, and a leftover local tree is ignored, not deleted. Exactly `local` or `shared`; empty is unset, and anything else fails envy and both launchers alike, marker or not. Unread outside a project and under an explicit root, where there is no mode to pick. Two readers need the project's mode even under a root, so there a bad value still fails: `envy cache --local`/`--shared`, to know whether the choice must be recorded, and a launcher passed `--cache-root`, which it does not parse, to find envy. An envy that predates it follows the manifest—one user's variable never trips the version guard below.

**Overriding per project.** `envy cache --local` / `--shared` records the choice as a zero-byte marker under the state dir. Existence is the whole signal—no contents to read, so `[[ -f ]]`, `if exist` and `fs::exists` cannot disagree over CRLF, trailing whitespace or an empty file. A marker exists only when the request *differs* from what the manifest declares or `ENVY_CACHE_MODE_OVERRIDE` says, so `--local` on a project that already defaults local removes both markers instead of writing a redundant one—unless the variable says `shared`. Both markers present is an error: envy never writes that state.

`state-dir` defaults to the manifest's directory rather than `.envy`, because the default local tree is `.envy/cache`—a `.envy` state dir would put a "use the shared cache" marker *inside* the tree the user just opted out of, and `rm -rf .envy` would silently revert them and refetch everything. Pointing `state-dir` and `cache-local` at the same directory is how a project asks for teardown to erase cache and settings together; nesting them is rejected.

**Adopting these directives requires envy 0.2.0 or newer.** An older envy drops unknown directive keys silently, so it would resolve the *shared* cache for a manifest asking for a hermetic tree and exit 0. Both launchers and `reexec` refuse the downgrade rather than hand a manifest to a binary that cannot read it. Raise or remove `@envy version` when adopting them. A **marker** counts the same as a directive here: `envy cache --local` leaves nothing in the manifest to show for itself, and an envy that predates the markers cannot see the choice either.

**Platform-specific caches are gone.** `cache-posix`/`cache-win` were split only because they held absolute paths, which genuinely differ per platform. A relative project path is the same string everywhere, so one `cache-local` serves both—forward slashes included. The cost: a checkout used from both WSL and native Windows can no longer keep separate trees; use `ENVY_CACHE_ROOT` there.

### Cache Structure

```
$CACHE_ROOT/
├── envy/
│   ├── 1.2.3/
│   │   ├── envy                    # binary (or envy.exe on Windows)
│   │   └── envy.lua                # lua_ls type definitions
│   └── 1.4.0/
│       ├── envy
│       └── envy.lua
├── specs/
│   └── ...                         # cached spec files (existing)
└── packages/
    └── ...                         # cached package artifacts (existing)
```

Each envy version is self-contained—binary and types live together. Multiple versions coexist; different projects can pin different versions. Rollback is a one-line manifest change. Deleting a version removes one directory.

### Cache Key

Internally, cached envy binaries use BLAKE3 hashing:

```
Cache key: BLAKE3("envy-bootstrap{version=1.2.3,platform=darwin,arch=arm64}")
```

---

## Bootstrap Scripts

Two platform-specific scripts—no polyglot tricks. Each is idiomatic for its platform, easier to read/debug, and the manifest `@envy version` directive is the single source of truth.

`envy init --platform` writes the declared launchers; cross-platform projects declare `all` and commit both.

### Platforms

`@envy platforms` fixes a bin dir's contents: `install` writes the launcher and product scripts for each declared OS and deletes envy's own for any other, so the bin dir depends on the manifest, not the host. Without it `install` refuses to stamp; a host default would let a macOS run restamp `envy` and leave `envy.bat` stale.

```lua
-- @envy platforms "all"     -- was "posix": next install adds envy.bat + every *.exe
```

- **Changing OSs is a one-line edit.** The next stamping `install` (or `install --sync-only`) adds or deletes scripts; manifest and bin dir land in one commit. `git restore` undoes a mistaken narrowing.
- **Only `envy-managed` files are deleted**; a hand-written `tool.bat` stays, though `tool.exe`, a product's, runs first; install names it when it writes that shim. A product's own names (`tool.exe`, `tool`) are envy's whatever holds them.
- **Commit shims as binaries.** `.gitattributes` `tools/*.exe -text`; under a `*.exe` ignore rule, `!tools/*.exe`; install warns when git ignores a shim it creates.
- **An undeclared host changes nothing.** On an OS the directive leaves out, the commands that change the project refuse (`docs/commands.md`, Package Management).
- **A product new to `envy.lua` needs no install.** Every command that runs phases first creates the scripts missing for its graph; `install`, or a command's `install = true` pass, updates and prunes.
- **Every declared host writes every declared OS's scripts**, so `install --sync-only && git diff --exit-code bin/` is a freshness check on any of their CI runners.
- **Exec bit:** git can't record `+x` from NTFS, so a POSIX script added from Windows checks out `0644`. `install` on POSIX restores `+x` (a mode change to commit); `git add --chmod=+x` skips the round-trip. Once the index says `100755`, Windows commits keep it.

**Key design:** Bootstrap scripts don't create cache structure. They check if `$CACHE/envy/$VERSION/envy` exists; if so, exec it. If not, download to a temp dir, have the download install itself (`--project <bin dir> cache --self-deploy`, which prints the root it used), delete the dir and exec the cache copy. The script passes its project, never a root: envy validates the manifest and places itself, so a disagreeing launcher can only look in the wrong place—and then warns, naming both roots, and runs the installed copy.

### Unix Script (`envy`)

Location: `src/resources/envy`

Bash script optimized for minimal subprocess overhead: pure bash `read` and regex, no subprocess until a download. Downloads via `curl`.

### Windows Script (`envy.bat`)

Location: `src/resources/envy.bat`

Pure batch implementation for directive parsing—avoids ~100-200ms PowerShell startup overhead on every invocation. Downloads with native `curl.exe` and extracts the `.zip` with native `tar.exe` (bsdtar); both ship in `System32` on Windows 10 1803+ and are immune to PowerShell policy. PowerShell `Invoke-WebRequest`/`Expand-Archive` are kept only as a fallback for older Windows—avoided on the primary path because `Expand-Archive`'s module (`Microsoft.PowerShell.Archive`) can be blocked by machine policy (WDAC/AppLocker constrained-language mode) even while compiled binaries still run.

Batch's limits—delayed expansion eats `!`, `for /f` reads the console codepage—are the grammar's: envy rejects such values, so no manifest it accepts reads differently here.

### Security Model

Trust hierarchy:
1. HTTPS to envy's GitHub releases (default, trusted)
2. HTTPS to a configured mirror (whoever operates it is responsible for securing it)
3. `s3://` to a configured mirror — SigV4-signed by the AWS CLI, so the bucket's IAM policy is the trust boundary

A mirror moves the trust boundary to whoever ran `envy mirror-envy`: it copies release bytes verbatim, so a wrong or compromised `--from` propagates silently. Restrict write access to the mirror prefix accordingly.

### Attestation (`@envy sha256sums`)

Optional. Manifest pins the hash of the release's `SHA256SUMS`; that file names the archive's hash; the archive is what executes. Pin from `envy init --pin-sums`, refresh with `envy use <version>`, or copy what `mirror-envy` prints.

```
-- @envy version "1.2.3"
-- @envy sha256sums "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"
```

- **One pin, six platforms** — the indirection exists because a cross-platform manifest cannot carry six archive hashes.
- **`mirror-envy` copies `SHA256SUMS` byte-for-byte**, never regenerates it: that is what keeps a pin valid against upstream *and* every mirror downstream. It also attests all six archives before publishing, so a mirror cannot launder corrupt bytes.
- **Buys:** git becomes the root of trust for the envy binary — defeating a tampered mirror, especially `s3://`, plain-`http`, or insider write access to a corporate prefix. Not a compromised upstream release or manifest; the scripts are checked in beside `envy.lua`, so git already was.
- **Fail-closed:** a pin requires `@envy version` (it names one release, so dynamic resolution would describe a different one), and a pinned manifest whose mirror lacks `SHA256SUMS` errors rather than silently downgrading.
- **Verified before extract** — an unattested archive is never unpacked, so a hostile mirror never chooses paths under the temp dir.
- **Not covered:** the cache fast path re-`exec`s without re-hashing. Download-time check, not per-invocation; whoever can write your cache can write your `bin/envy`.
- **A pin turns off the user-wide binary lookup**, and that sentence above is why. It holds for a `cache-local` tree, which sits in the repo under the same permissions as `bin/envy`; it does not hold for `~/Library/Caches/envy`, which every other project on the machine writes. So a pinned local project downloads and attests its own binary rather than borrowing one — one download per (project, version), traded for keeping git the root of trust. Unpinned projects do borrow, and with it lose provenance: a manifest naming `@envy mirror` can end up running same-version bytes some other project pulled from upstream. Pin if that matters; the mirror alone is not a gate, because `mirror-envy` copies release bytes verbatim and gating on it would disable the lookup for exactly the air-gapped users it helps most.
- **No extra software:** `sha256sum`/`shasum`/`openssl` on POSIX; `certutil` on Windows, with `Get-FileHash` as fallback since certutil is a known LOLBin some environments block.

Future option: code signing for authenticity independent of the manifest.

---

## Workflows

### Workflow 1: Single-User Project Setup

Alice creates a new project with envy:

```bash
# 1. Download envy somehow (one-time, any method). Releases ship archives, not bare
#    binaries: envy-<os>-<arch>.tar.gz on POSIX, envy-windows-<arch>.zip on Windows.
curl -fsSL https://github.com/envy-package-manager/envy/releases/latest/download/envy-darwin-arm64.tar.gz \
  | tar -xzf - -C /tmp

# 2. Initialize project
mkdir my-project && cd my-project
/tmp/envy init . ./tools --platform=all

# Creates:
#   ./envy.lua          - manifest with @envy version "x.y.z"
#   ./tools/envy{,.bat} - bootstrap scripts
#   ./.luarc.json       - IDE config

# 3. From now on, use the bootstrap script
./tools/envy install    # downloads envy to cache if needed, runs install
./tools/envy product gn # query products

# 4. Delete the temp binary
rm /tmp/envy
```

**Result:** Alice never "installs" envy. The bootstrap script handles everything.

---

### Workflow 2: Joining an Existing Project

Bob clones Alice's project:

```bash
# 1. Clone
git clone https://github.com/alice/my-project
cd my-project

# 2. Just run envy
./tools/envy install

# What happens:
#   - Bootstrap reads @envy version from envy.lua
#   - Checks ~/Library/Caches/envy/envy/1.2.3/envy
#   - Not found → downloads from GitHub releases
#   - Caches binary
#   - Executes: envy install

# 3. IDE setup (one-time)
#   - .luarc.json already exists in repo
#   - install rewrote .luarc.json's types path for this machine
```

**Result:** Bob clones and runs. Zero manual installation.

---

### Workflow 3: Changing envy Version

Alice moves from 1.2.3 to 1.4.0:

```bash
# 1. Retarget the manifest. Rewrites @envy version and, if the project is attested,
#    refreshes @envy sha256sums from 1.4.0's release -- the pin a hand-edit leaves stale,
#    which then fails closed on every machine.
./tools/envy use 1.4.0
# envy.lua: @envy version "1.2.3" -> "1.4.0"
# envy.lua: @envy sha256sums "9f86d081..." -> "a3bf4f1b..."

# One call per manifest carrying the directives; a subproject pins its own version.
(cd subproject && ../tools/envy use 1.4.0 --subproject)

# 2. Run any envy command
./tools/envy install

# What happens:
#   - Bootstrap reads @envy version "1.4.0"
#   - Checks cache for 1.4.0 → not found
#   - Downloads envy 1.4.0, attests it against the refreshed pin
#   - Caches at ~/Library/Caches/envy/envy/1.4.0/envy
#   - Old 1.2.3 remains in cache (no deletion)
#   - Executes: envy install

# 3. Commit the change
git add envy.lua
git commit -m "chore: move envy to 1.4.0"
```

**Result:** Version change is one command per manifest, pin included. Direction-neutral—`envy use 1.2.3` walks it back. Old version remains cached (safe rollback).

`envy use` reads the manifest header rather than loading the manifest, so it never re-execs. That is what lets it repair a manifest already naming a version whose pin is stale: the pinned binary cannot be downloaded, so no other command can run at all.

**Step 2 is not optional, and the order is load-bearing.** The bootstrap scripts and `.luarc.json` are stamped from the *running* binary's version (`@@ENVY_VERSION@@` in the scripts, `ENVY_VERSION_STR` in the luarc types path), never from `@envy version`. So `envy use` — still the old binary, by design — cannot restamp them without writing the version it is replacing. `install --sync-only` re-execs into the newly pinned envy first, and that binary rewrites both: `update_luarc_types_path`, then `bootstrap_write_script` per declared platform. `envy use` prints a reminder whenever it moves the version.

---

### Workflow 4: Pinning to Specific Version

For reproducible CI builds, pin exact version:

```lua
-- envy.lua
-- @envy version "1.2.3"
```

CI pipeline:
```yaml
# .github/workflows/build.yml
jobs:
  build:
    steps:
      - uses: actions/checkout@v4
      - run: ./tools/envy install
      # envy 1.2.3 downloaded (or cache hit from previous run)
      # deterministic across all CI runs
```

**Result:** Same envy version across all developers and CI. Reproducible builds.

---

### Workflow 5: Enterprise/Air-Gapped Environment

Corporate environment without GitHub access. `envy mirror-envy` stages or uploads the whole
release matrix in the exact layout bootstrap expects:

```bash
# 1. Stage all six platform archives plus a `latest` file, then move the bytes yourself
envy mirror-envy 1.2.3 ./staged
aws s3 cp --recursive ./staged s3://my-envy-mirror/releases

# ...or upload directly (requires credentials; envy never creates the bucket)
envy mirror-envy 1.2.3 s3://my-envy-mirror/releases

# Re-mirroring from an existing mirror instead of GitHub:
envy mirror-envy 1.2.3 ./staged --from=https://internal.corp/envy-releases

# 2. Point the project at it (mirror-envy prints these three lines for you)
#    -- @envy version "1.2.3"
#    -- @envy mirror "s3://my-envy-mirror/releases"
#    -- @envy sha256sums "9f86d081..."   # attests every download against the mirror
envy init . ./tools --platform=all --mirror=s3://my-envy-mirror/releases --pin-sums

# 3. Developers clone and run normally
aws sso login              # only for a credential-gated bucket
./tools/envy install       # downloads from the internal mirror
```

Pin `@envy version`, or publish the `latest` file `mirror-envy` writes — otherwise a
version-less bootstrap against an `https://` mirror still falls back to GitHub's redirect.

Layout, if you populate a mirror by hand (names must match byte-for-byte):

```
<mirror>/latest                              # bare version string, no newline
<mirror>/v1.2.3/envy-darwin-arm64.tar.gz     # archive root: envy
<mirror>/v1.2.3/envy-darwin-x86_64.tar.gz
<mirror>/v1.2.3/envy-linux-arm64.tar.gz
<mirror>/v1.2.3/envy-linux-x86_64.tar.gz
<mirror>/v1.2.3/envy-windows-arm64.zip       # archive root: envy.exe
<mirror>/v1.2.3/envy-windows-x86_64.zip
<mirror>/v1.2.3/SHA256SUMS                    # only if pinning; copy upstream's verbatim
```

**Result:** Works behind corporate firewall. IT controls distribution.

---

### Workflow 6: Custom Cache Location

For CI with shared cache or custom paths:

```lua
-- envy.lua
-- @envy version "1.2.3"
-- @envy cache-local "out/.envy"
```

Or via environment:
```bash
export ENVY_CACHE_ROOT=/opt/envy-cache          # one tree, whatever the project says
export ENVY_CACHE_MODE_OVERRIDE=shared          # or: the user-wide tree, unless `envy cache --local`
./tools/envy install
```

Or via command line:
```bash
./tools/envy --cache-root=/opt/envy-cache install
```

**Result:** Full control over cache location for CI optimization.

---

### Workflow 7: lua_ls IDE Setup

#### VS Code

1. Install [Lua extension](https://marketplace.visualstudio.com/items?itemName=sumneko.lua) by sumneko

2. `.luarc.json` is already in your project (created by `envy init`):
```json
{
  "$schema": "https://raw.githubusercontent.com/LuaLS/vscode-lua/master/setting/schema.json",
  "runtime.version": "Lua 5.4",
  "workspace.library": [
    "/Users/alice/Library/Caches/envy/envy/1.2.3"
  ],
  "diagnostics.globals": [
    "envy", "IDENTITY", "PACKAGES", "DEPENDENCIES", "PRODUCTS",
    "FETCH", "STAGE", "BUILD", "INSTALL", "SETUP"
  ]
}
```

3. Open project in VS Code → lua_ls activates → full autocomplete for `envy.*`

#### Neovim (with nvim-lspconfig)

```lua
-- init.lua or lua/plugins/lsp.lua
require('lspconfig').lua_ls.setup {
  settings = {
    Lua = {
      -- .luarc.json in project root is auto-detected
    }
  }
}
```

#### Updating .luarc.json After Clone

If you clone on a different machine, the cache path in `.luarc.json` may be wrong. `install` rewrites its envy types paths whenever it stamps the bin dir; `install --sync-only` does it without installing:

```bash
./tools/envy install --sync-only   # types paths, launchers, product scripts; installs nothing
```

#### Making .luarc.json Portable

Option A: Use environment variable (requires shell setup)
```json
{
  "workspace.library": ["${ENVY_CACHE_ROOT}/envy/1.2.3"]
}
```
Set `export ENVY_CACHE_ROOT=~/.cache/envy` in your shell profile.

Option B: Accept per-machine paths (simpler)
- Each developer's first stamping `install` (or `install --sync-only`) rewrites it
- `.luarc.json` has correct local path
- Small git churn (acceptable)

---

## .luarc.json Updates

`envy init` writes `.luarc.json` only if absent, else prints the `workspace.library` entries to add; a stamping `install` then rewrites only envy's types paths.

---

## Type Definitions

### Extraction

envy binary embeds lua_ls type definitions. When a command deploys into its cache:

1. Check `$CACHE/envy/$VERSION/envy.lua` exists (types live alongside binary)
2. If missing: write embedded types to same directory as binary
3. Update `.luarc.json` if cache path changed

Types and binary are co-located so each version is self-contained. Deleting a version directory removes everything for that version.

### Content (~200 lines)

```lua
---@meta

-- Platform constants
---@class envy
---@field PLATFORM "darwin"|"linux"|"windows"
---@field ARCH "arm64"|"x86_64"
---@field PLATFORM_ARCH string
---@field EXE_EXT string
---@field PROJECT_ROOT string?
---@field IS_SUBPROJECT boolean?
envy = {}

---@class envy.path
envy.path = {}

---Join path components with platform-appropriate separator
---@param ... string
---@return string
function envy.path.join(...) end

-- ... (complete API coverage)

-- Phase function signatures
---@param tmp_dir string
function FETCH(tmp_dir) end

---@param fetch_dir string
---@param stage_dir string
---@param tmp_dir string
function STAGE(fetch_dir, stage_dir, tmp_dir) end

-- ... etc
```

---

## What Happens: Step by Step

### `envy init . ./tools --platform=all`

1. **Validate arguments**
   - Refuse if `envy.lua` exists
   - project-dir exists (or create)
   - bin-dir exists (or create)

2. **Write bootstrap scripts** to `./tools/`
   - `envy` (bash) and/or `envy.bat` (batch), per `--platform`
   - Stamp `FALLBACK_VERSION` with running envy's version
   - Stamp `ENVY_MIRROR` if `--mirror` provided
   - Set executable bit on `envy` (Unix)

3. **Write manifest template** to `./envy.lua`
   - Stamp `-- @envy version "X.Y.Z"` with running envy's version
   - Stamp `-- @envy platforms` from `--platform`

4. **Extract type definitions** to `$CACHE/envy/$VERSION/`
   - Write embedded lua types
   - Write `envy.lua` alongside binary

5. **Write .luarc.json** to `./`
   - If doesn't exist: create with envy settings, `workspace.library` at `$CACHE/envy/$VERSION/`
   - If exists: leave it; print the entries to add

### `./tools/envy install` (cached)

1. **Bootstrap script executes**
2. **Parse `@envy version`** from `envy.lua`'s header—blank lines and comments up to the first line of code
3. **Parse `@envy cache-local` / `cache-mode` / `state-dir`** (all optional, all relative literals)
4. **Resolve cache dir** (override > markers > directives > platform default)
5. **Check candidates** → `$CACHE/envy/1.2.3/envy` is a non-empty executable file
6. **exec** → replace shell with envy binary, pass all args
7. **envy install runs** → normal package installation

Total overhead: ~1-2ms (bash read + exec)

### `./tools/envy install` (local tree, binary already in the user's cache)

1. **Bootstrap script executes**
2. **Parse `@envy version`** → "1.2.3"; no `@envy sha256sums`
3. **Resolve cache dir** → `<project>/out/.envy` (a `cache-local` tree)
4. **Check candidates** → not there; `~/Library/Caches/envy/envy/1.2.3/envy` is
5. **exec** → the user-wide binary, with no download at all
6. **envy self-deploys** → copies it into `<project>/out/.envy/envy/1.2.3/`, types alongside;
   shell hooks skipped, because this is a project-local tree
7. **envy install runs** → normal package installation

The local tree is self-contained from here, so tarring it to a machine with no user-wide cache
still runs. A `@envy sha256sums` pin skips step 4 and downloads instead.

### `./tools/envy install` (not cached anywhere)

1. **Bootstrap script executes**
2. **Parse `@envy version`** → "1.2.3"
3. **Resolve cache dir** → `~/Library/Caches/envy`
4. **Check candidates** → `$CACHE/envy/1.2.3/envy` not found
5. **Determine platform** → darwin-arm64
6. **Download to temp** → `curl https://github.com/.../envy-darwin-arm64.tar.gz` → unpack to `$TMPDIR/envy-XXXXXXXX`
7. **Install pass** → `<temp>/envy --project <bin dir> cache --self-deploy` copies itself to `$CACHE/envy/1.2.3/envy`, types alongside
8. **Delete temp, exec** → the cache copy (bootstrap's job is done); a download that could not land runs from temp instead
9. **envy install runs** → normal package installation

Next bootstrap run finds the cached version and skips download.

### `./tools/envy install` (version directive missing)

Recovery flow when user accidentally deletes `@envy version` from manifest:

1. **Bootstrap script executes**
2. **Parse `@envy version`** → not found
3. **Fall back to stamped version** → `FALLBACK_VERSION="1.2.3"`
4. **Emit warning** → `WARNING: @envy version not found in envy.lua, using fallback 1.2.3`
5. **Continue normally** → check cache, download if needed, exec
6. **envy runs, detects missing directive** → restores `-- @envy version "1.2.3"` to manifest
7. **Next run is clean** → no warning, reads version from manifest

The fallback version is whatever envy created this bootstrap script—a reasonable default since it's the version the project was initialized with.
