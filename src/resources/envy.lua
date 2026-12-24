---@meta
-- lua_ls type definitions for envy

--------------------------------------------------------------------------------
-- Platform Constants
--------------------------------------------------------------------------------

---@class envy
---@field PLATFORM "darwin"|"linux"|"windows" Current operating system
---@field ARCH "arm64"|"x86_64" CPU architecture
---@field PLATFORM_ARCH string Platform-architecture pair (e.g., "darwin-arm64")
---@field EXE_EXT ""|".exe" Executable extension ("" on Unix, ".exe" on Windows)
---@field PROJECT_ROOT string? This project's directory, symlinks resolved: in a subproject's manifest its own, elsewhere the root manifest's; nil outside a project (`envy lua`)
---@field IS_SUBPROJECT boolean? Manifest scope: true in a manifest loaded by envy.subproject, false in the root
envy = {}

--------------------------------------------------------------------------------
-- Logging
--------------------------------------------------------------------------------

---Emit debug-level log message
---@param msg string
function envy.debug(msg) end

---Emit info-level log message
---@param msg string
function envy.info(msg) end

---Emit warning-level log message
---@param msg string
function envy.warn(msg) end

---Emit error-level log message
---@param msg string
function envy.error(msg) end

---Write to stdout, in order with the log lines; a failed write fails the command
---@param msg string
function envy.stdout(msg) end

---Extend target array with items from one or more source arrays
---@param target any[] Target array to extend (modified in-place)
---@param ... any[] Source arrays to append
---@return any[] target The same target array (for chaining)
function envy.extend(target, ...) end

--------------------------------------------------------------------------------
-- Path Operations
--------------------------------------------------------------------------------

---@class envy.path
envy.path = {}

---Join path components with platform-appropriate separator; one component comes back trimmed
---@param ... string Path components
---@return string
function envy.path.join(...) end

---Drop trailing separators, keeping a root ("/", "C:\")
---@param path string
---@return string
function envy.path.trim(path) end

---Extract filename with extension from path
---@param path string
---@return string
function envy.path.basename(path) end

---Extract parent directory from path
---@param path string
---@return string
function envy.path.dirname(path) end

---Extract filename without extension from path
---@param path string
---@return string
function envy.path.stem(path) end

---Extract file extension including leading dot
---@param path string
---@return string
function envy.path.extension(path) end

---Resolve a relative path against the calling script's directory, not cwd
---@param path string Relative path; an absolute one is an error
---@return string abs Absolute, normalized path
function envy.abspath(path) end

--------------------------------------------------------------------------------
-- Structured Data
--------------------------------------------------------------------------------

---@class envy.json
envy.json = {}

---Decode JSON text: null becomes nil, integers stay integers, arrays are tagged
---@param text string
---@return any
function envy.json.decode(text) end

---Read and decode a JSON file; relative paths resolve like envy.copy's
---@param path string
---@return any
function envy.json.read(path) end

---Encode to JSON: sorted keys, shortest floats; raises on cycles, functions, inf/nan
---@param value any
---@param opts? { indent?: integer } Spaces per level (0-10); 0 or absent is compact
---@return string
function envy.json.encode(value, opts) end

---Encode to a JSON file plus trailing newline, atomically, creating parent directories
---@param path string
---@param value any
---@param opts? { indent?: integer }
function envy.json.write(path, value, opts) end

---Tag a table (or a new one) as an array, so an empty one encodes as []
---@param t? table
---@return table
function envy.json.array(t) end

---@class envy.toml
envy.toml = {}

---Decode TOML 1.1 text: date-times become RFC 3339 strings, arrays are tagged
---@param text string
---@return table
function envy.toml.decode(text) end

---Read and decode a TOML file; relative paths resolve like envy.copy's
---@param path string
---@return table
function envy.toml.read(path) end

---Encode a table to TOML: own keys first, then [tables] and [[arrays of tables]]
---@param doc table
---@return string
function envy.toml.encode(doc) end

---Encode a table to a TOML file, atomically, creating parent directories
---@param path string
---@param doc table
function envy.toml.write(path, doc) end

---Tag a table (or a new one) as an array, so an empty one encodes as []
---@param t? table
---@return table
function envy.toml.array(t) end

--------------------------------------------------------------------------------
-- File Operations
--------------------------------------------------------------------------------

---Copy file or directory (recursive). Relative paths resolve from the phase's run dir.
---@param src string Source path
---@param dst string Destination path
function envy.copy(src, dst) end

---Move/rename file or directory. Relative paths resolve from the phase's run dir.
---@param src string Source path
---@param dst string Destination path
function envy.move(src, dst) end

---Delete file or directory recursively. Relative paths resolve from the phase's run dir.
---@param path string Path to remove
function envy.remove(path) end

---Write bytes untranslated and atomically (exec bit included), creating parent directories
---@param path string Relative paths resolve from the phase's run dir
---@param content string
---@param opts? { executable?: boolean } Adds exec bits; a no-op on Windows
function envy.write(path, content, opts) end

---Create a directory and its parents; an existing directory is not an error
---@param path string Relative paths resolve from the phase's run dir
function envy.mkdir(path) end

---Check if path exists
---@param path string
---@return boolean
function envy.exists(path) end

---Check if path is a regular file
---@param path string
---@return boolean
function envy.is_file(path) end

---Check if path is a directory
---@param path string
---@return boolean
function envy.is_dir(path) end

--------------------------------------------------------------------------------
-- Shell Execution
--------------------------------------------------------------------------------

---@class envy.run_opts
---@field cwd? string Working directory (absolute or relative to stage_dir)
---@field env? table<string, string> Environment variables (merged with inherited)
---@field shell? integer|envy.shell_config Shell choice (ENVY_SHELL.*) or config table
---@field quiet? boolean Suppress output (default: false)
---@field capture? boolean Capture stdout/stderr in result (default: false)
---@field check? boolean Throw on non-zero exit code (default: true)
---@field interactive? boolean Give the script envy's stdin and unbuffered output, for prompts (default: false)

---@class envy.run_result
---@field exit_code integer Process exit code
---@field stdout? string Captured stdout (only if capture=true)
---@field stderr? string Captured stderr (only if capture=true)

---Execute shell script; each `{{name}}` is a product, `{{{{x}}}}` the text `{{x}}`
---@param script string|string[] Shell script (string or array of lines)
---@param opts? envy.run_opts Execution options
---@return envy.run_result
function envy.run(script, opts) end

--------------------------------------------------------------------------------
-- Archive Extraction
--------------------------------------------------------------------------------

---@class envy.extract_opts
---@field strip? integer Strip leading path components (default: 0)
---@field only? string[] Extract only these archive-relative paths or globs, matched after
--- strip; a directory takes its whole subtree (default: everything). Globs: '*'/'?' within
--- one component, '**' across components, '[a-z]'/'[!a-z]' classes. An entry that matches
--- nothing is an error.

---@class envy.extract_all_opts: envy.extract_opts
---@field archives? string[] Filename globs to unpack whatever their extension ("*.pack"), or
--- with '!' to keep whole ("!docs.zip"). Archives are otherwise known by extension alone.

---Extract single archive to destination directory
---@param archive_path string Path to archive file
---@param dest_dir string Destination directory
---@param opts? envy.extract_opts Extraction options
---@return integer files_extracted Number of files extracted
function envy.extract(archive_path, dest_dir, opts) end

---Extract all archives in source directory to destination
---@param src_dir string Directory containing archives
---@param dest_dir string Destination directory
---@param opts? envy.extract_all_opts Extraction options
function envy.extract_all(src_dir, dest_dir, opts) end

--------------------------------------------------------------------------------
-- Fetch Operations
--------------------------------------------------------------------------------

---@class envy.fetch_spec
---@field source string URL or local path
---@field sha256? string Expected SHA256 hash for verification
---@field ref? string Git ref (branch, tag, commit) for git sources

---@class envy.fetch_opts
---@field dest string Destination directory (required)

---Download files to destination directory
---@param source string|envy.fetch_spec|string[]|envy.fetch_spec[] Source URL(s) or spec(s)
---@param opts envy.fetch_opts Fetch options (dest is required)
---@return string|string[] basename(s) Downloaded filename(s)
function envy.fetch(source, opts) end

---@class envy.commit_fetch_entry
---@field filename string File to commit
---@field sha256? string Expected SHA256 hash for verification

---Move verified files from tmp_dir to fetch_dir (FETCH phase only)
---@param files string|envy.commit_fetch_entry|string[]|envy.commit_fetch_entry[]
function envy.commit_fetch(files) end

---Verify file hash matches expected SHA256
---@param file_path string Path to file
---@param expected_sha256 string Expected SHA256 hash (hex string)
---@return boolean matches True if hash matches
function envy.verify_hash(file_path, expected_sha256) end

--------------------------------------------------------------------------------
-- Dependency Access
--------------------------------------------------------------------------------

---Get installed package path for a dependency
---@param identity string Dependency identity (e.g., "namespace.name@version")
---@return string pkg_path Absolute path to dependency's installed package
function envy.package(identity) end

---Get product value from this spec's own PRODUCTS or its dependency closure; errors on
---a command product, which phase text runs as `{{name}}`
---@param name string Product name declared in provider's PRODUCTS
---@return string value Product value (path or arbitrary string)
function envy.product(name) end


---Load Lua file from declared dependency into sandboxed environment
---Supports fuzzy identity matching (e.g., "helpers" matches "acme.helpers@v1")
---Must be called within phase function; validates dependency graph and needed_by
---The sandbox reads the globals of the file that loaded it; what it assigns stays inside
---@param identity string Dependency identity (fuzzy match supported)
---@param module string Module path using Lua dot syntax (e.g., "lib.common" → lib/common.lua)
---@return table module What the file returned if it returned a table, else its globals
function envy.loadenv_spec(identity, module) end

---Load Lua file relative to current file into sandboxed environment
---Path is resolved relative to the file calling loadenv, not cwd
---The sandbox reads the globals of the file that loaded it; what it assigns stays inside
---@param module string Module path using Lua dot syntax (e.g., "lib.utils" → lib/utils.lua)
---@return table module What the file returned if it returned a table, else its globals
function envy.loadenv(module) end

---Load Lua file from a BUNDLES alias, materializing the bundle first (manifest scope only)
---The alias is resolved in the calling file's BUNDLES, which must be assigned above the
---call; a spec reaches a bundle it declared with envy.loadenv_spec instead
---The sandbox reads the globals of the file that loaded it; what it assigns stays inside
---@param alias string A key of the calling file's BUNDLES table
---@param module string Module path using Lua dot syntax (e.g., "lib.github" → lib/github.lua)
---@return table module What the file returned if it returned a table, else its globals
function envy.loadenv_bundle(alias, module) end

---@class ENVY_BUNDLE
---@field identity string Identity of the bundle this file was loaded from
---@field alias string|nil What the calling file called it; nil when reached by identity
---@field root string Absolute path of the bundle's materialized root

---The bundle this file came from; nil when no bundle is involved
---@type ENVY_BUNDLE|nil
ENVY_BUNDLE = nil

---@class envy.subproject_table
---@field PROJECT_ROOT string The subproject's directory, symlinks resolved
---@field PACKAGES table? The subproject's PACKAGES, entries anchored on the subproject
---@field BUNDLES table? The subproject's BUNDLES
---@field [string] any Every other global the subproject assigned

---Load a subproject's envy.lua into a sandboxed environment (manifest scope only)
---Its entries keep resolving their relative paths and bundle aliases against the
---subproject, so a superproject can splice them into PACKAGES untouched
---@param dir string Directory holding the subproject's envy.lua, relative to the caller
---@return envy.subproject_table sub The globals the subproject assigned, plus PROJECT_ROOT
function envy.subproject(dir) end

---Validate current options against a declarative schema.
---Checks required, type (incl. semver), range, choices, then custom validators.
---Rejects unknown options not declared in the schema. Throws on validation failure.
---@param schema table<string, envy.option_constraint> Per-option constraint table
function envy.options(schema) end

--------------------------------------------------------------------------------
-- Shell Constants
--------------------------------------------------------------------------------

---@class ENVY_SHELL
---@field BASH integer Bash shell (Unix)
---@field SH integer POSIX sh shell (Unix)
---@field CMD integer Windows cmd.exe
---@field POWERSHELL integer PowerShell (Windows)
ENVY_SHELL = {}

---@class envy.shell_config
---@field choice? integer Shell choice (ENVY_SHELL.*)
---@field file? string Path to shell executable
---@field inline? string[] Command template array (use {} for script placeholder)

--------------------------------------------------------------------------------
-- Spec Globals
--------------------------------------------------------------------------------

---Spec identity in "namespace.name@version" format
---@type string
IDENTITY = ""

---The phase of *this* spec an edge blocks. Default "build"; spec_fetch is not
---selectable (a fetch prerequisite goes in source.dependencies instead).
---@alias envy.needed_by "check"|"import"|"fetch"|"stage"|"build"|"install"

---A custom fetch: the function plus the packages that must be installed before it can
---run. Legal in a spec's DEPENDENCIES and in any BUNDLES declaration; never on a
---manifest PACKAGES entry or a weak fallback, where nothing could call it.
---@alias envy.source_table { fetch: fun(tmp_dir: string, options: table), dependencies?: envy.fetch_dependency[] }

---One source.dependencies entry. Strong only, and always needed by the declarer's
---spec_fetch, so it carries no needed_by. Its own source is never a custom fetch: the
---spec that would run it is waiting for this entry.
---@alias envy.fetch_dependency { spec: string, source: string, options?: table, product?: string, sha256?: string, ref?: string }

---A bundle declaration: a BUNDLES alias's value, or an inline table on an entry.
---@alias envy.bundle_decl { identity: string, source: string|envy.source_table, sha256?: string, ref?: string }

---Where a package's payload is copied into the project tree. `true` derives a leaf name
---under VENDOR_ROOT, a string is that exact project-relative directory, `false` is not
---vendored; the table spells both out, `auto_sync = false` exempting the copy from the
---wipe-and-recopy repair.
---@alias envy.vendor_spec boolean|string|{ path?: string, auto_sync?: boolean }

---The fallback under `weak = {...}`: a complete strong declaration, or a sibling spec of
---this spec's own bundle. It inherits the weak entry's needed_by and may not restate it.
---@alias envy.weak_fallback
---| { spec: string, source: string, options?: table, product?: string, sha256?: string, ref?: string }
---| { spec: string, bundle: true, options?: table }

---Spec dependencies array. Every key an entry may carry is listed: an unknown one is
---an error, not an inert field.
---@alias envy.dependency
---| { spec: string, source?: string|envy.source_table, options?: table, needed_by?: envy.needed_by, product?: string, weak?: envy.weak_fallback, setup?: string[], sha256?: string, ref?: string }
---| { product: string, weak?: envy.weak_fallback, needed_by?: envy.needed_by }
---| { bundle: string|envy.bundle_decl, source: string|envy.source_table, needed_by?: envy.needed_by, sha256?: string, ref?: string }
---| { spec: string, bundle: true|string|envy.bundle_decl, options?: table, needed_by?: envy.needed_by, product?: string, setup?: string[] }
---@type envy.dependency[]
DEPENDENCIES = {}

---Platforms this spec's PRODUCTS may be deployed for, intersected with each product's
---own `platforms`. Empty/absent = all. Which hosts run the package at all is decided by
---the manifest entry's `platforms`, not here.
---Values: OS names ("darwin", "linux", "windows") or OS-arch combos ("darwin-arm64").
---@type string[]?
PLATFORMS = nil

---@class envy.product_entry
---@field value? string Relative path to product (this or `command`)
---@field command? string[]|fun(pkg_dir: string?, pkg_state_dir: string, options: table): string[] Argv run as the product; each `{{name}}` is a product of this package or its dependency closure. A function gets ENV's arguments at each use (pkg_dir nil when user-managed); its own files join to pkg_dir
---@field script? boolean Generate wrapper script (default: true)
---@field platforms? string[] Platform constraints for this product (empty/absent = all)

---Spec products - paths relative to install_dir, or function returning same.
---String values are shorthand for { value = "...", script = true }.
---@type table<string, string|envy.product_entry>|fun(options: table): table<string, string|envy.product_entry>
PRODUCTS = {}

--------------------------------------------------------------------------------
-- Phase Functions/Values
--------------------------------------------------------------------------------

---@alias envy.fetch_source { source: string, sha256?: string, ref?: string }

---FETCH phase: declarative source specification or function
---@type envy.fetch_source|envy.fetch_source[]|fun(tmp_dir: string, options: table): string?, string?
FETCH = {}

---@alias envy.stage_opts envy.extract_all_opts

---STAGE phase: declarative options, shell script string or function; a returned string runs as shell.
---STAGE, BUILD and INSTALL scripts all run in stage_dir and find the fetched files at ../../fetch.
---@type envy.stage_opts|string|fun(fetch_dir: string, stage_dir: string, tmp_dir: string, options: table): string?
STAGE = {}

---BUILD phase: shell script string or function; a returned string runs as shell
---@type string|fun(install_dir: string, stage_dir: string, fetch_dir: string, tmp_dir: string, options: table): string?
BUILD = nil

---INSTALL phase (cache-managed only): shell script string or function; a returned string runs as shell
---@type string|fun(install_dir: string, stage_dir: string, fetch_dir: string, tmp_dir: string, options: table): string?
INSTALL = nil

---@class envy.setup_pair
---@field CHECK string|fun(pkg_dir: string?, options: table): boolean|string Satisfaction probe: true/exit 0 = already satisfied. String (or returned string) runs as shell.
---@field INSTALL string|fun(pkg_dir: string?, options: table): string? Host mutation, runs with cwd=project_root when CHECK fails. Returned string runs as shell.
---@field PLATFORMS? string[] Per-pair platform constraints (empty/absent = all)

---SETUP: named host-side CHECK/INSTALL pairs, re-evaluated every run (never cached,
---never hashed into the package key). pkg_dir is the installed payload path for
---cache-managed packages, nil for user-managed. User-managed specs define ONLY
---SETUP pairs (all selected by default); cache-managed packages run pairs only when
---a manifest entry selects them via `setup = { "name", ... }`.
---@type table<string, envy.setup_pair>
SETUP = nil

---@alias envy.option_constraint { required?: boolean, type?: "string"|"int"|"float"|"boolean"|"table"|"list"|"semver", range?: string, choices?: any[], validate?: fun(value: any): nil|boolean|string }

---OPTIONS: declarative schema table or validator function
---Table form validates options against per-key constraints (required, type, range, choices, validate).
---Function form receives opts, may call envy.options(), returns nil/true/false/string.
---@type table<string, envy.option_constraint>|fun(options: table): nil|boolean|string
OPTIONS = nil

---USER_MANAGED: marks the spec as user-managed (host state only; cache holds nothing).
---Boolean or function returning a boolean (called once at spec load). Defaults to false (cache-managed).
---When true, the spec defines only SETUP pairs (all selected by default) and must NOT
---define FETCH/STAGE/BUILD/INSTALL. When false (default), FETCH must be defined and
---SETUP pairs run only when selected by a manifest entry.
---@type boolean|fun(): boolean
USER_MANAGED = nil

---DISPLAY: what this package's progress rows lead column two with, after the "[identity]"
---column and before the bar or status. String, or a function of the validated options --
---the form one spec instantiated many times under one identity needs to tell its rows
---apart. Resolved once after OPTIONS validates; nil is the same as absent; single line.
---Also slugged into the cache dir name ("envy.github~nanoprintf@r1"): never hashed, but
---editing it moves the entry, so the next run refetches.
---@type string|fun(options: table): string?
DISPLAY = nil

---@alias envy.env_edit { prepend?: string|string[], append?: string|string[], sep?: string }
---@alias envy.env_value string|false|envy.env_edit

---ENV: variables this package publishes. Applied in `envy activate`'d shells (root = the
---project root) and to the phases of every package that depends on this one, transitively
---(root = that dependent's tmp dir). A string sets, false unsets, an edit wraps the current
---value (sep defaults to the platform path separator); nil leaves a name alone. Names
---starting ENVY_ are reserved. pkg_dir is nil for user-managed packages. pkg_state_dir is
---<root>/.envy/state/<namespace.name>/ for the tool's mutable state; the tool creates it.
---@type table<string, envy.env_value>|fun(pkg_dir: string?, pkg_state_dir: string, options: table): table<string, envy.env_value>?
ENV = nil

---EXPORTABLE: cache-managed packages with EXPORTABLE=true expose their install output for export.
---When false, only fetched bytes are preserved in the cache.
---@type boolean
EXPORTABLE = nil

--------------------------------------------------------------------------------
-- Manifest Globals
--------------------------------------------------------------------------------

---One PACKAGES entry: always a table (there is no bare-string shorthand), naming a
---payload with `source` or a bundle with `bundle`. Unknown keys are errors.
---@alias envy.package_spec
---| { spec: string, source: string, options?: table, needed_by?: envy.needed_by, product?: string, platforms?: string[], setup?: string[], vendor?: envy.vendor_spec, sha256?: string, ref?: string }
---| { spec: string, bundle: string|envy.bundle_decl, options?: table, needed_by?: envy.needed_by, product?: string, platforms?: string[], setup?: string[], vendor?: envy.vendor_spec }

---Manifest packages array
---@type envy.package_spec[]
PACKAGES = {}

---Where `vendor = true` entries land, relative to this manifest. No default: an entry
---that needs one and does not find it is an error naming that entry.
---@type string|nil
VENDOR_ROOT = nil

---`run`: argv (`{{x}}` placeholders; the caller's args appended), a function(args)
---returning one, or a script in DEFAULT_SHELL (args are the shell's own; not cmd); absent,
---the product of the command's name.
---@alias envy.command_run string[]|string|fun(args: string[]): string[]

---One COMMANDS entry: a bare run, or fields. `platforms`: where it runs; elsewhere its
---bin entry exits 0 doing nothing, over a product of its name too. `install`: true runs
---all of `envy install` first, a list `envy install <query...>` -- a query's package off
---this host drops out quietly. `env` values take `{{x}}` path products; a relative `cwd`
---is the project root's.
---@alias envy.command
---| envy.command_run
---| { run?: envy.command_run, install?: boolean|string[], env?: table<string, string>, cwd?: string, platforms?: string[] }

---Bin-dir names that run commands: a product's name overrides it there alone. Root
---manifest only: a subproject's are inert until the root takes some
---(`COMMANDS = { gn = sub.COMMANDS.gn }`).
---@type table<string, envy.command>|nil
COMMANDS = nil

---Bundle aliases for this file: each key is a short name `bundle = "..."` may use in
---this manifest's PACKAGES (or this spec's DEPENDENCIES); each value names the real
---bundle identity. Aliases are resolved at parse time and discarded.
---@type table<string, envy.bundle_decl>
BUNDLES = nil

---A shell function takes no arguments. It is evaluated on first use, so it may call
---envy.product()/envy.package() to name an interpreter listed in DEPENDS.
---With DEPENDS, what it reads as it runs is in no package's hash: read it outside.
---@alias envy.default_shell_fn fun(): integer|envy.shell_config

---Default shell configuration for all phases. DEPENDS lists PACKAGES identities,
---installed lazily on the first string verb that needs a shell and before it runs;
---the table form requires SHELL to be a function, since only a function can name a
---package that does not exist yet. Root manifest only: a subproject that
---declares DEFAULT_SHELL is an error unless the root adopts the value.
---Bootstrap code always gets the platform built-in instead: anything in a DEPENDS or
---source.dependencies closure, and Lua running in the manifest itself (a manifest
---bundle's source.fetch, a PACKAGE_DEPOTS FETCH, this SHELL function).
---@type integer|envy.shell_config|envy.default_shell_fn|{ DEPENDS?: string[], SHELL: integer|envy.shell_config|envy.default_shell_fn }
DEFAULT_SHELL = nil

--------------------------------------------------------------------------------
-- Built-in print override
--------------------------------------------------------------------------------

---Print values (routed through TUI)
---@param ... any Values to print
function print(...) end
