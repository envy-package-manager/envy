# Envy Commands

Envy is a multi-tool CLI following Git's subcommand pattern. Each subcommand targets a distinct workflow; global flags apply across all commands.

## Global Flags

Logging is per-package narrative. Default (INFO) prints one outcome line per package plus command summaries. The three levels are mutually exclusive:

**`--verbose`** — DEBUG: per-package decision narrative (why each choice was made); decorated with timestamp and severity tag.
**`-q`, `--quiet`** — Warnings and errors only.
**`--trace[=stderr|file:<path>]`** — Emit structured machinery trace events (scheduler, cache/lock, IO) as JSONL to a file and/or human-readable text to stderr. Comma-separate multiple sinks (`--trace=stderr,file:/tmp/t.jsonl`); bare `--trace` defaults to stderr. Orthogonal to log verbosity—does not change the log level.
**`-v`, `--version`** — Print version information (alias for `envy version`).
**`-h`, `--help`, `help`** — Print top-level help summarizing available subcommands. Subcommands also support `--help` for detailed usage.

On a TTY that line is the package's live row, and a package that did no work — a cache hit
that vendored nothing and ran no SETUP pair — leaves no row at all: a run with nothing to
do is silent. Off a TTY every package still reports, so logs stay complete. A spec's
`DISPLAY` leads column two on both (see `docs/lua_api.md`).

## Manifest Discovery

Commands that load a manifest walk upward looking for `envy.lua`, honoring `@envy root "false"` and stopping at a `.git` boundary. Anchor precedence, most specific first:

**`--manifest <path>`** — this file, no walk. Per-subcommand.
**`--project <dir>`** — global: walk up from `<dir>` instead of the CWD. Repeatable, last wins.
**`--subproject`** — anchors on the CWD by definition ("nearest manifest to where I stand"), so it overrides `--project`. Per-subcommand.
**CWD** — the default.

Every command that loads a manifest honors `--project`, and it goes before the subcommand: `envy --project ~/proj install`. Which project won is a trace event — `manifest_resolved{path, anchor, mode, nearest}` — not a log line.

The launcher `install` writes into `@envy bin` injects `--project` with its own directory ahead of your argv. That is what makes a project's tools work from any working directory: the bin dir decides the project, not the CWD. A hand-typed `--project` still wins, because the option takes the last value.

```bash
cd ~/other-project
../../some-envy-project/tools/uv run ./local_script.py   # uv, in some-envy-project's activated environment
```

Bin-dir scripts hand off to `envy bin <name>`: the tool runs in its project's activation — bin dir on `PATH`, `ENVY_PROJECT_ROOT`, every installed package's `ENV` — whoever calls it: CI, an IDE, another project's activated shell or tool. Inside a phase of that project, `ENVY_PHASE` replaces all of that (`docs/architecture.md`, Environment). On POSIX a symlink to one runs only beside the script itself or the launcher the script sources (an alias in the bin dir, a linked bin dir); any other says what to run instead. On Windows a product's script is `<name>.exe`, one native shim for every product (`src/resources/product_shim.c`), so `CreateProcess`, Ninja and cmd without `call` all find it by bare name. It passes `envy.bat` nothing but its own path, command line and directory, in `ENVY_SHIM`/`ENVY_SHIM_CMDLINE`/`ENVY_SHIM_CWD`—envy names the product by the file's stored name, so `TOOL`, `\\?\` and 8.3 spellings run it, and ignores the variables on POSIX; envy splits that line by the C runtime's rules, so cmd never parses an argument, and runs the tool where the caller was, a UNC directory cmd refuses included. Its stamp—`kProductShimVersion` and a digest of `product_shim.c` and its compile and link flags—marks it envy's. Install keeps a shim byte-identical to the one envy embeds, moves a running or read-only one aside and puts it back if the write fails, and warns when git ignores a shim it creates. The shim is x64: ARM64 Windows runs it emulated, which takes Windows 11. A committed bin dir needs its `.exe` files past any `*.exe` ignore rule (`!tools/*.exe`) and kept binary (`tools/*.exe -text`).

The root manifest's `COMMANDS` gives bin-dir names what to run and what to install first — the bootstrap a hand-written `gn.bat` used to do, declared instead (`docs/project-commands.md`):

```lua
COMMANDS = {
  gn = { install = true },                                    -- syncs the project, then gn
  ninja = { "{{python3}}", envy.PROJECT_ROOT .. "/gntools/run_ninja.py", "--ninja={{ninja}}", "--" },
}
```

Because those scripts resolve their project by walking up from the bin dir, `install` refuses a *root* manifest whose bin dir walks up to a **different** `envy.lua` — `@envy bin "../shared"`, or a `--manifest` outside the bin dir's tree — since every script written there would hand out another project's tools. It warns instead when the walk finds nothing (a `.git` in between) or when the manifest is not named `envy.lua` (a variant build, invisible to the walk by construction).

`@envy root "false"` opts out of that check: it *declares* that the walk continues past this manifest, so its bin dir resolving the enclosing project is the design. Nothing deployed into a bin dir names its own tree — no absolute paths, no project-root stamp — so a superproject checkout can restamp a nested submodule's committed bin dir in place, byte-for-byte identically to a standalone clone. `--subproject` is what targets it (nearest manifest, `@envy root` ignored).

`envy run` also infers the anchor from the script it is given—`envy run <interp> -- <script>`, what a `#!/usr/bin/env -S envy run <interp> --` shebang expands to, or a first argument that names an existing file; `--project` outranks both. Only a `--` right after the program is that sentinel: a leading `--` ends envy's options and runs the rest verbatim (`envy run -- cargo --version`), and any later `--` is the program's (`envy run cargo test -- --nocapture`).

### Bootstrap boundary

The root manifest's header is the sole bootstrap authority. A subproject pulled in with `envy.subproject` is a manifest the root *reads*, not a project envy joins: its `version`, `sha256sums`, `mirror`, `cache-local`, `cache-mode`, `state-dir`, `bin`, `platforms` and `root` are inert—never read by the launchers, never re-exec, never pick a cache tree, never deploy. One tree, one cache root, one envy binary per run, all decided from the root header before any Lua runs.

The one exception is advisory and in-binary: a subproject's `@envy version` above the root pin is an error (bootstrap already chose the binary from the root header), and any other mismatch warns. Subprojects are visible as `subproject_loaded{path, parent}`; discovery never sees the file, so no `manifest_resolved` names it.

Globals follow the same rule. `PACKAGES` and `BUNDLES` are read back out of a subproject; `DEFAULT_SHELL` and `VENDOR_ROOT` are read only from the root state, so a subproject that sets one must have the root adopt it (`DEFAULT_SHELL = envy.subproject("sub").DEFAULT_SHELL`) or the declaration is an error naming the file—never a silent drop. `PACKAGE_DEPOTS` and `COMMANDS` are also root-only but exempt: a subproject's sits inert in its table—a depot never fetched, a command never run—until the root takes all, some or none of it (`COMMANDS = { gn = a.COMMANDS.gn }`).

## Subcommands

### Meta

**`envy version`** — Print envy version and third-party component versions.
**`envy licenses`** — Emit envy’s license followed by every bundled third-party license; canonical source for compliance exports.

**`envy use <version> [--manifest=...] [--subproject] [--mirror=...] [--pin-sums|--no-pin-sums] [--force]`** — Retarget the manifest's `@envy version` and refresh its `@envy sha256sums` in one step; upgrades and downgrades alike. Splices values into the existing header lines, so comments, indentation and CRLF survive. Reads the header directly instead of loading the manifest—no re-exec, no Lua—so it repairs the state nothing else can: a manifest already naming a version whose pin is stale, which cannot download its own binary. Pinning follows the manifest (pinned stays pinned, unpinned stays unpinned) unless `--pin-sums`/`--no-pin-sums` says otherwise. SHA256SUMS is fetched from the manifest's `@envy mirror` (or `ENVY_MIRROR`, or `--mirror`) even when there is no pin to write—that fetch is what turns a typo'd or unmirrored version into an error here rather than a failed bootstrap elsewhere; `--force` skips it, and is refused when a pin is in play. Network before file: a failed run leaves the manifest byte-for-byte unchanged, and an edit saved meanwhile, a pin added or dropped included, stands. A manifest with no `@envy version` is an error, not a conversion—that project floats to `latest` deliberately. Edits the manifest only: the bootstrap scripts and `.luarc.json` are stamped from the *running* binary's version, so the retargeted envy has to restamp them—`install --sync-only` does that after re-execing, and `use` prints a reminder.

```bash
envy use 0.1.6                          # root manifest
cd subproject && envy use 0.1.6 --subproject
envy install --sync-only                # restamps scripts + .luarc.json as the new envy
```

### Package Management

A manifest `DEFAULT_SHELL` function is evaluated for the first package to install with a string or function verb, and its `DEPENDS` interpreter is installed no earlier. `install --sync-only` and a bare `envy product` listing resolve the graph and run no payload phase, so they normally never fetch it; `package`, `product <name>` and `export` install what they name, and pay for the shell only if that work might run one. See `docs/architecture.md` for the bootstrap-shell rule.

**`envy install [query…] [--manifest=...|--subproject] [--sync-only] [--ignore-depot]`** — Stamp `@envy bin` first—launcher and product scripts per OS in `@envy platforms` (required), envy's own for other OSs deleted—then install every host package (or each query and its closure, built as a whole install would: `docs/spec_resolution.md`), so phases find products by bare name (`docs/architecture.md`, Environment). A whole `envy.lua` run also prunes envy-managed scripts no product names on any platform, resolving each other platform's graph apart to decide—specs load as this host, nothing but what a spec fetch needs runs, and one that will not load warns and stops the pruning; a query or `--manifest` variant only adds. `--sync-only` installs nothing but what a spec fetch needs, then stamps launchers, `.luarc.json` and product scripts. A product's or command's script path is envy's: a file there is replaced, with a warning if envy didn't write it, and a directory is an error; only a launcher envy didn't write is refused. A product key or `COMMANDS` name is that file's name (`docs/products.md`). A pruning run also deletes each envy-managed product `.bat`, the script the shim replaced. A whole-graph run errors after installing if a command would fail every run—a product no package provides on any platform, a `{{x}}` of the wrong shape on a platform the command runs on, a string its shell cannot run (`docs/project-commands.md`). One install of a manifest runs at a time; another waits. `package`, `product <name>`, `bin`, `export`, `vendor` and `import` quietly create the launchers and scripts missing for their graph before their phases, never updating or deleting one, when `@envy platforms` is readable and `@envy version` absent or this envy's; a command's `install = true` pass is a whole install, updates and prunes included.

A host whose OS `@envy platforms` leaves out may not change the project: `install`, `package`, `product <name>`, `bin`, `export`, `vendor`, `import`, `use`, `state clean` and `cache --local`/`--shared` refuse, naming the directive. Listings, reports and activation run anywhere.

```bash
envy install                 # stamp the bin dir, then install everything
envy install --sync-only     # restamp only: after 'envy use', or an '@envy platforms' edit
```

**`envy vendor <query>... | --all [--force] [--dry-run] [--manifest=...]`** — Restore vendored copies in the project tree. Runs the named packages (or every package the manifest vendors) to completion, exactly as `install` would, with the vendor step as the point: a destination that is absent, edited or stale is wiped and recopied from the cache. Either name what to restore or say `--all`—there is no "all by default", because this command deletes directories. The plan is resolved over the whole manifest, so a collision or a nesting anywhere is still an error before a byte is written, but only what was named is copied: a vendored *dependency* of a target keeps whatever it has. `--force` ignores `vendor.auto_sync = false`, which is the only way to discard deliberate edits to an exempt copy. It waits on another envy installing or vendoring the manifest, as `install` does, and fails under one above the call. `--dry-run` decides the same way and touches no vendored file, reporting what it would have done and what it would have cost (it is not "no writes at all": the ladder still runs, so an uncached package is still fetched and installed, and the cache still records the digest either way) (`vendor_result` then carries `dry_run: true`, and `files`/`bytes` are what a copy would write). `--threads` (0 = the performance-core count) exists for `tools/bench_vendor.py`, as `envy hash --tree --threads` does. A package with no `vendor` entry is an error naming it, not a silent no-op.

```bash
envy vendor nanocobs                # restore one
envy vendor --all --dry-run         # what has drifted, and what repairing it costs
envy vendor patched --force         # throw away deliberate edits to an exempt copy
```

**`envy bin [--product|--command] [--manifest=...] <name> [-- args…]`** — What bin-dir scripts exec: `bin/foo` is `envy bin foo`. Unqualified, the name's `COMMANDS` entry—nothing at all off its `platforms`—unless it runs above this call, else its product (`docs/project-commands.md`); `--product` runs the product alone—in a phase, failing where the phase may not run it, never the host's tool of that name—`--command` the command alone, failing wherever the name would mean a product (none declared, one running above, a phase). A product installs its provider's closure, then runs in the project's activation, built from the same engine. A command's `install` runs `envy install` first—the same entry point, parsed as `envy install` would be here (`ENVY_IGNORE_DEPOT` included), waiting as it does on another envy installing the manifest, cache hits at DEBUG—then `ENVY_RUN_INSTALLED` (per manifest: a digest of its and its subprojects' bytes and the cache root, and what installed) in the tool's env, so a nested command skips that pass until one changes; activation and phases never carry it. Under an install of this manifest above the call (`ENVY_INSTALLING`: a SETUP pair's command) the pass is skipped, never waited on, and the run installs its products' closures only. A caller already in this project's activation keeps its env, edits included, gaining only closure `ENV` it lacks (`ENVY_ACTIVATE_PKGS` records what was applied); any other caller — none, another project's, another envy's — gets a fresh activation. A throwing `ENV` in the closure is fatal; elsewhere it warns. Host packages only, as `install` resolves. stdout is the tool's: envy and spec output go to stderr. A command product execs its rendered argv, args appended — no launcher file, no `.cmd` hop; Windows hands the tool spec-written and command-line arguments alike as UTF-8. A program that is a relative path (a user-managed value, or a command's first element) anchors at the project root; a bare name is searched on `PATH`, past the bin-dir entries of the product supplying it and of the command running. The tool inherits the caller's signal dispositions; POSIX execs, Windows waits (`.bat`/`.cmd` via `cmd.exe /d /v:off /s /c`) and returns the exit code. Under a phase of the project whose bin dir it was called through, and without `--manifest`, none of the above (`COMMANDS` included): `ENVY_PHASE` decides what runs (`docs/architecture.md`, Environment), args appended, in the caller's env and cwd—no activation, no install, so a package mid-build runs its own products without re-entering its lock.

**`envy package <identity> [--manifest=...]`** — Query and install package, print package path. Loads manifest (auto-discovered or via `--manifest`), finds matching spec, installs only that package plus transitive dependencies if not cached, prints absolute path to package directory to stdout. Other manifest packages are not processed. Errors if identity ambiguous (multiple option variants) or programmatic package (no cached artifacts). Exits 0 with path on success, exits 1 with "not found" on failure. A cache hit prints nothing to stderr (DEBUG); an install still reports.

### Cache

**`envy cache`** — Print the cache root and its disk usage: one line per package entry (`identity/platform-arch-blake3-hash`, or `ns.name~label@rev/...` when the spec has a `DISPLAY`), one per cached envy deployment, one per remaining top-level directory (`specs`, `locks`), then the total. Rows are largest-first; sizes are apparent file sizes, symlinked trees excluded. Resolves the root through the full precedence chain—`--cache-root`/`ENVY_CACHE_ROOT`, then the override markers under the state dir, then `ENVY_CACHE_MODE_OVERRIDE`, then `@envy cache-mode`/`cache-local` (read as text; the manifest's Lua never runs), then the platform default—and names the tier that decided, because every bug in this area was two readers silently disagreeing. Skips manifest discovery entirely under an override, so a broken `envy.lua` in an ancestor directory cannot fail the report. `--root` prints the resolved root alone with no usage scan, which is what the launcher-parity tests compare against. `--local`/`--shared` record the project's cache mode as a zero-byte marker, or clear both markers when the manifest, and `ENVY_CACHE_MODE_OVERRIDE` if set, already say so; neither moves an existing tree, since relocating a multi-GB cache races any other envy process holding a lock—the old root is named instead. Both deploy envy into the tree the project is *about* to use rather than the one still recorded, so opting a fresh clone out of its local cache costs no download when the user already has that version, and leaves no binary behind in the tree being abandoned. `--user-wide-root` prints the user-wide root alone: the tree a local project reads to find an envy binary, and where shell hooks live. It is the launcher-parity oracle for that second root, as `--root` is for the first. `--self-deploy` installs the running envy's binary and types into the resolved root and prints that root, never the shell hooks (their restart notice belongs to the command that runs next), and fails naming the root if nothing landed: the install pass a fresh download runs before its temp dir is deleted. Measurement is a lock-free parallel walk over platform-native directory enumeration (`openat`/`fdopendir`/`fstatat`, `FindFirstFileExW` with `FIND_FIRST_EX_LARGE_FETCH`), one work-queue entry per directory.

### State

`<project>/.envy/state/<namespace.name>/` is each package's `pkg_state_dir` (see `docs/architecture.md`). envy owns the entry names; each package's tool creates and fills its own, and anyone may delete one at any time.

**`envy state`** — List every entry under `.envy/state` with its size, largest first, flagging `(unused)` those no package on this host uses; a link lists as `(link)` at its own size, a file as `(file)`. Loads the manifest and resolves this host's packages to spec level, the graph `install` resolves; another platform's state in a shared checkout reads as unused here.

**`envy state clean [query…]`** — Delete state entries whatever their permissions, Go's read-only module cache included; links inside are unlinked in place. A query is a package (`go`, `envy.go`, `envy.go@r0`), a product, or an entry's own name, the form that reaches an orphan. Every query resolves before the first deletion; an ambiguous one is an error. One dir serves every revision and option set of a spec, and the removal names them. Bare `clean` reads only the `@envy` header and empties `.envy/state`, so it resets a project whose manifest fails to load. Both forms require `.envy` and `.envy/state` to be real directories, and `@envy state-dir` and `cache-local` outside `.envy/state`, under any `--cache-root`. A query matching two of package, product and entry is ambiguous; a package key leaving `.envy/state` is an error.

A whole-manifest `install` (no query, `--manifest` or `--subproject`) ends with one INFO line naming the entries its host graph leaves unused; they stay in place, since a branch switch makes a live cache look unused.

```bash
envy state                    # sizes; unused entries flagged
envy state clean go acme.old  # a package's state and an orphan's
envy state clean              # everything
```

### Shell Integration

**`envy activate <shell>`** — Print shell code (bash, zsh, fish, powershell; Windows: powershell, cmd) that loads the project's environment: the bin dir on `PATH`, `ENVY_PROJECT_ROOT`, and every installed package's `ENV`. Undoes any activation already present first, from any project, so `eval "$(envy activate zsh)"` in one project and then another switches cleanly, and running it again refreshes. Never fetches and never waits on a lock: an uncached spec or uninstalled package is silently skipped; the prompt after it installs—by `envy install` or a shim—refreshes. Prints a usage hint instead of the script when stdout is a terminal.

**`envy deactivate <shell>`** — Print shell code that restores every variable activation touched, byte-for-byte, from the backups activation keeps in the environment. Reads nothing but those variables: no manifest, no Lua, no network.

**`envy run --activate <cmd>`** — Run `cmd` with the project's activated environment, as `envy activate` would set it; an environment that already is that project's current activation passes through untouched. Without the flag, `run` passes the caller's environment through with the bin dir prepended.

**cmd sessions** — `tools\envy activate cmd` / `deactivate cmd` change the calling cmd session in place; exit status is the activation's. No prompt hook: re-run after an install. A value holding a line break, or a line past 8191 characters, is refused.

**`envy shell <shell>`** — Print the `source` line to add to your shell profile for automatic PATH management. Supported shells: `bash`, `zsh`, `fish`, `powershell`. Self-deploys into the user-wide cache, which writes the hook files, unless the project is on a local cache. Warns only under `--cache-root`/`ENVY_CACHE_ROOT`, and reports plainly that a project-local cache never populates hooks. Names a stale project-local `shell/` an older envy left behind. See `docs/shell-integration.md` for details.

### Utilities

**`envy fetch <url> <destination>`** — Fetch over HTTP/HTTPS, FTP/FTPS, S3 or git (over ssh too, by the host's own `ssh`), or copy a local file or directory. A file appears, or replaces the one there, only once whole; a directory merges into an existing one. Git needs `--ref` (full sha or advertised branch/tag); `--submodules` recurses into every submodule, `--submodule-filter <sel>` (repeatable, `!` excludes) into the selected ones. A git destination must be new or an empty directory, and a failed clone leaves it so; an interrupted one can just be run again. One another `envy fetch` is cloning into is refused.

**`envy extract <archive> [destination] [--only <path|glob>]...`** — Extract archive to specified location (defaults to current directory). Supports all libarchive formats: tar, tar.gz, tar.xz, tar.bz2, tar.zst, zip, 7z, rar, iso. Preserves permissions, timestamps, symlinks—a Windows account or a volume that cannot create a symlink fails naming it, the cause and the fix, never writes a stand-in; an entry beneath a symlink is refused before any directory is made through it. Reports file count on completion. The progress row counts against the archive's totals when it states them without decompressing—plain tar and zip headers a seek apart, envy's own `.tar.zst` trailer: `3/12 files 1.00KB/4.00KB`, bar on bytes. Otherwise it counts files alone, bar on archive bytes read. `--only` is an archive-relative path or glob—a file takes that entry, a directory takes its whole subtree; a leading `!` excludes instead, and an exclusion beats an inclusion. Repeat for several. This is envy's one selector language, shared with a spec's `VENDOR` list and `envy hash --tree --only`. Everything unselected stays compressed, so pulling two tools out of a 10 GB toolchain tarball costs one streaming pass, not 10 GB of disk. An *inclusion* that matches nothing is an error, never a silent no-op; an exclusion that matches nothing is fine. A malformed pattern and a bare `!` are errors. A selected hard link needs its target selected too.

Glob syntax: `*` (any run) and `?` (one character) stay inside one path component, `**` spans components, `[a-z]`/`[!a-z]` are character classes (use `[*]`, `[?]`, `[[]` for literals). Matching is case-sensitive on every platform.

```
envy extract clang+llvm-20.1.0.tar.xz out --only 'clang+llvm-20.1.0/bin/clang-*' \
                                          --only 'clang+llvm-20.1.0/lib/**/include/*.h'
envy extract sdk.tar.gz out --only '**' --only '!**/*.pdb'   # everything but the symbols
```

**`envy hash <path...> [--prefix=<url>]`** — Print the SHA256 of each path as `HASH  filename`, `sha256sum`-style. A directory contributes its `*.tar.zst` entries, non-recursively—the shape `envy export` writes. `--prefix` prepends a URL prefix to each name, so the output drops straight into a depot manifest.

**`envy hash --tree <dir...> [--only=<pat>]... [--threads=N] [--json]`** — Print the BLAKE3 subtree digest of each directory instead: the same digest a package records for vendoring, so a mismatch report is reproducible by hand. `--only` repeats and takes envy's one selector language, `!` exclusions included. `--threads` (0 = the performance-core count) and `--json` exist for `tools/bench_tree_hash.py`; `--stats` reports where the time went and how evenly it was spread, on **stderr** so stdout stays the digest alone (under `--json` the numbers move into the JSON object instead; see `docs/tree-hash.md`); the JSON's `duration_ms` times the hash alone, not the process. Excludes `--prefix`, which is depot-manifest-specific. See `docs/tree-hash.md`.

**`envy git-resolve <url> <ref>`** — Resolve a git ref (tag/branch/sha) in a remote repo to a full commit sha via libgit2's ref advertisement (no clone, no `git` binary); prints the sha to stdout. Prefer fully-qualified refs (`refs/tags/…`, `refs/heads/…`); a bare trailing segment (`v1.5.23`) resolves when unambiguous. Annotated tags peel to their commit; a full 40/64-hex sha is echoed back (lowercased, no network). Turns a mutable tag/branch into an immutable sha to pin in a manifest — resolving once at authoring time, not on every script run.

**`envy lua [script]`** — Execute Lua script with envy's embedded runtime. If no script provided, opens interactive REPL. Exposes envy verbs (`fetch`, `extract`, `hash`) to Lua environment.
