"""Git fetches recurse into submodules on request.

`envy fetch --submodules` and `submodules = true | { selectors }` on every git entry
(FETCH, envy.fetch, spec and bundle sources), or a predicate function on FETCH and
envy.fetch, check out each submodule at the commit its superproject records,
recursively, in git's own layout: `.git/modules/<name>`, a relative gitfile,
`submodule.<name>.url` in the superproject's config.

Fixtures are built with plumbing (gitlinks via update-index), so making them needs no
`git submodule add` and no file-transport opt-in. libgit2's local transport cannot go
shallow, so the strategy tests serve the same repos over git://.
"""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase
from .git_server import GitServer
from .test_config import make_manifest

_GIT = shutil.which("git")

# envy checks out what was committed, whatever git's config says; so must a clone it is
# held against (Git for Windows ships autocrlf=true system-wide).
_AS_COMMITTED = ("-c", "core.autocrlf=false", "-c", "core.eol=lf")

TOOL_SPEC = """IDENTITY = "test.subtool@v1"
DEPENDENCIES = {}
USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options) return false end,
    INSTALL = function(pkg_dir, options) end,
  },
}
"""

BUNDLE_LUA = """BUNDLE = "test.subs@v1"
SPECS = { ["test.subtool@v1"] = "deps/lib/tool.lua" }
"""


def _git(*args, cwd: Path) -> str:
    """Run git with identity pinned, failing with git's own words."""
    run = subprocess.run(
        [
            _GIT,
            "-c",
            "user.name=envy tests",
            "-c",
            "user.email=tests@envy.invalid",
            "-c",
            "commit.gpgsign=false",
            *(str(a) for a in args),
        ],
        cwd=str(cwd),
        capture_output=True,
        text=True,
    )
    if run.returncode != 0:
        raise AssertionError(f"git {args} failed ({run.returncode}): {run.stderr.strip()}")
    return run.stdout.rstrip()  # a leading space is `git submodule status` data


class _Repos:
    """Sibling repos under one directory, so `../x.git` URLs resolve between them.

    super.git
      top.txt
      deps/lib     -> lib.git @ c1 (not lib's tip), relative url
        vendor/leaf  -> leaf.git, relative to lib's own url
      deps/other   -> other.git, absolute local url, submodule *name* "other-mod"
      deps/skipped -> skipped.git, update = none
    dsuper.git       deps/lib only: every url relative, so a server can resolve it
    badurl.git       deps/lib, and deps/broken whose relative url climbs past the root
    evil.git         deps/other by absolute local path, for a served superproject
    """

    def __init__(self, root: Path):
        self.root = root
        self.leaf = self._repo("leaf", {"leaf.txt": "leaf\n"})
        self.leaf_sha = self.head(self.leaf)

        self.lib = self._repo("lib", {"lib.txt": "v1\n", "tool.lua": TOOL_SPEC})
        self._submodules(self.lib, [("vendor/leaf", "vendor/leaf", "../leaf.git",
                                     self.leaf_sha, None)])
        self.lib_c1 = self.head(self.lib)
        (self.lib / "lib.txt").write_text("v2\n", encoding="utf-8")
        _git("commit", "-am", "tip", cwd=self.lib)
        self.lib_tip = self.head(self.lib)

        self.other = self._repo("other", {"other.txt": "other\n"})
        self.skipped = self._repo("skipped", {"skipped.txt": "skipped\n"})

        lib_entry = ("deps/lib", "deps/lib", "../lib.git", self.lib_c1, None)
        self.super = self._repo("super", {"top.txt": "top\n",
                                          "envy-bundle.lua": BUNDLE_LUA})
        self._submodules(self.super, [
            lib_entry,
            ("other-mod", "deps/other", self.other.as_posix(), self.head(self.other),
             None),
            ("deps/skipped", "deps/skipped", "../skipped.git", self.head(self.skipped),
             "none"),
        ])
        self.super_sha = self.head(self.super)

        self.dsuper = self._repo("dsuper", {"top.txt": "top\n"})
        self._submodules(self.dsuper, [lib_entry])
        self.dsuper_sha = self.head(self.dsuper)

        # Unresolvable, so an error only for a submodule something keeps.
        self.badurl = self._repo("badurl", {"top.txt": "top\n"})
        self._submodules(self.badurl, [
            lib_entry,
            ("deps/broken", "deps/broken", "../" * 64 + "nowhere.git", self.leaf_sha,
             None),
        ])
        self.badurl_sha = self.head(self.badurl)

        self.evil = self._repo("evil", {"top.txt": "top\n"})
        self._submodules(self.evil, [("deps/other", "deps/other",
                                      self.other.as_posix(), self.head(self.other),
                                      None)])
        self.evil_sha = self.head(self.evil)

        # A gitlink with no .gitmodules at all: nothing says where to fetch it from.
        self.orphan = self._repo("orphan", {"top.txt": "top\n"})
        _git("update-index", "--add", "--cacheinfo", f"160000,{self.leaf_sha},deps/x",
             cwd=self.orphan)
        _git("commit", "-m", "orphan gitlink", cwd=self.orphan)
        self.orphan_sha = self.head(self.orphan)

    def _repo(self, name: str, files: dict[str, str]) -> Path:
        repo = self.root / f"{name}.git"
        repo.mkdir()
        _git("init", "-b", "main", cwd=repo)
        for rel, content in files.items():
            (repo / rel).write_text(content, encoding="utf-8")
        _git("add", "-A", cwd=repo)
        _git("commit", "-m", "initial", cwd=repo)
        return repo

    @staticmethod
    def head(repo: Path) -> str:
        return _git("rev-parse", "HEAD", cwd=repo)

    @staticmethod
    def _submodules(repo: Path, entries) -> None:
        """Record gitlinks plus their .gitmodules stanzas in one commit."""
        stanzas = []
        for name, path, url, sha, update in entries:
            _git("update-index", "--add", "--cacheinfo", f"160000,{sha},{path}", cwd=repo)
            stanza = f'[submodule "{name}"]\n\tpath = {path}\n\turl = {url}\n'
            if update:
                stanza += f"\tupdate = {update}\n"
            stanzas.append(stanza)
        (repo / ".gitmodules").write_text("".join(stanzas), encoding="utf-8")
        _git("add", ".gitmodules", cwd=repo)
        _git("commit", "-m", "submodules", cwd=repo)


def _tree(root: Path) -> dict[str, str | None]:
    """Relative path -> sha256 of its bytes (None for a directory), minus git metadata."""
    out: dict[str, str | None] = {}
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d != ".git"]
        rel_dir = Path(dirpath).relative_to(root)
        for d in dirnames:
            out[(rel_dir / d).as_posix()] = None
        for f in filenames:
            if f == ".git":  # a submodule's gitfile
                continue
            out[(rel_dir / f).as_posix()] = hashlib.sha256(
                (Path(dirpath) / f).read_bytes()
            ).hexdigest()
    return out


class _SubmoduleCase(EnvyTestCase):
    # Per test, not per class: the parallel runner gives each test its own suite, so
    # a class fixture is rebuilt -- and torn down -- under its siblings' feet.
    def setUp(self):
        super().setUp()
        self.repos = _Repos(self.make_temp_dir("repos"))

    def fetch(self, source: str, ref: str, *extra, **kwargs):
        dest = self.work / "out"
        return dest, self.run_envy("fetch", source, dest, "--ref", ref, *extra, **kwargs)

    def git_fetch_events(self, run) -> dict[str, dict]:
        return {e.raw["path"]: e.raw for e in run.events("git_fetch")}


@unittest.skipIf(_GIT is None, "git binary not available")
class TestFetchGitSubmodulesLocal(_SubmoduleCase):
    envy_watchdog_timeout = 30

    def test_tree_matches_a_recursive_git_clone(self):
        dest, run = self.fetch(str(self.repos.super), self.repos.super_sha,
                               "--submodules")
        self.assertEqual(0, run.returncode, run.stderr)

        ref = self.work / "ref"
        _git("-c", "protocol.file.allow=always", *_AS_COMMITTED, "clone",
             "--recurse-submodules", self.repos.super, ref, cwd=self.work)
        self.assertEqual(_tree(ref), _tree(dest))

        # git's layout: gitdirs under .git/modules/<name>, keyed by name, not path.
        self.assertTrue((dest / ".git" / "modules" / "other-mod").is_dir())
        self.assertTrue((dest / "deps" / "lib" / ".git").is_file())
        self.assertTrue(
            (dest / ".git" / "modules" / "deps" / "lib" / "modules" / "vendor" / "leaf")
            .is_dir()
        )

        # Populated submodules sit at their recorded commit; update=none stays out.
        status = {
            line[1:].split()[1]: line[0]
            for line in _git("submodule", "status", "--recursive", cwd=dest).splitlines()
        }
        self.assertEqual(
            {"deps/lib": " ", "deps/lib/vendor/leaf": " ", "deps/other": " ",
             "deps/skipped": "-"},
            status,
        )

        events = self.git_fetch_events(run)
        self.assertEqual({"", "deps/lib", "deps/lib/vendor/leaf", "deps/other"},
                         set(events))
        self.assertEqual(self.repos.lib_c1, events["deps/lib"]["sha"])
        self.assertEqual({"local"}, {e["strategy"] for e in events.values()})

    def test_nested_gitdir_past_libgit2s_windows_cap(self):
        """libgit2 rejects a gitdir whose path, plus 92 for its longest file, passes
        MAX_PATH -- about 168 characters -- whatever core.longpaths says; envy patches
        that out. Aim the nested gitdir near 185, so every real file stays under 260 and
        only that cap is under test."""
        dest = self.work / "out"
        while len(str(dest / ".git/modules/deps/lib/modules/vendor/leaf")) < 185:
            dest = dest.parent / ("x" + dest.name)
        run = self.run_envy("fetch", self.repos.super, dest,
                            "--ref", self.repos.super_sha, "--submodules")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue((dest / "deps/lib/vendor/leaf/leaf.txt").is_file())

    def test_without_the_flag_no_submodule_is_fetched(self):
        dest, run = self.fetch(str(self.repos.super), self.repos.super_sha)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue((dest / "top.txt").is_file())
        self.assertFalse((dest / "deps" / "lib" / "lib.txt").exists())
        self.assertEqual({""}, set(self.git_fetch_events(run)))

    def test_exclude_prunes_a_subtree(self):
        dest, run = self.fetch(str(self.repos.super), self.repos.super_sha,
                               "--submodule-filter", "!deps/lib")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue((dest / "deps" / "other" / "other.txt").is_file())
        self.assertFalse((dest / "deps" / "lib" / "lib.txt").exists())
        self.assertEqual({"", "deps/other"}, set(self.git_fetch_events(run)))

    def test_include_selects_and_reaches_nested(self):
        dest, run = self.fetch(str(self.repos.super), self.repos.super_sha,
                               "--submodule-filter", "deps/lib")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue((dest / "deps" / "lib" / "vendor" / "leaf" / "leaf.txt").is_file())
        self.assertFalse((dest / "deps" / "other" / "other.txt").exists())

    def test_nested_selector_fetches_the_submodules_on_its_path(self):
        for selector in ("deps/lib/vendor/leaf", "**/leaf"):
            with self.subTest(selector=selector):
                dest, run = self.fetch(str(self.repos.super), self.repos.super_sha,
                                       "--submodule-filter", selector)
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertTrue((dest / "deps/lib/vendor/leaf/leaf.txt").is_file())
                self.assertIn("deps/lib/vendor/leaf", self.git_fetch_events(run))
                test_config.rmtree(dest)  # a fetch refuses one that holds anything

    def test_nested_selector_still_honors_an_excluded_ancestor(self):
        dest, run = self.fetch(str(self.repos.super), self.repos.super_sha,
                               "--submodule-filter", "**/leaf",
                               "--submodule-filter", "!deps/lib")
        self.assertNotEqual(0, run.returncode)  # nothing left to match **/leaf
        self.assertIn("**/leaf", run.stderr)
        self.assertNotIn("deps/lib", self.git_fetch_events(run))

    def test_gitlink_without_gitmodules_is_an_error(self):
        _, run = self.fetch(str(self.repos.orphan), self.repos.orphan_sha, "--submodules")
        self.assertNotEqual(0, run.returncode)
        self.assertIn("'deps/x' has no url", run.stderr)

    def test_include_matching_nothing_is_an_error(self):
        _, run = self.fetch(str(self.repos.super), self.repos.super_sha,
                            "--submodule-filter", "deps/nope")
        self.assertNotEqual(0, run.returncode)
        self.assertIn("deps/nope", run.stderr)

    def test_short_sha_is_rejected(self):
        _, run = self.fetch(str(self.repos.super), self.repos.super_sha[:12])
        self.assertNotEqual(0, run.returncode)
        self.assertIn("full commit sha", run.stderr)

    def test_branch_name_still_resolves(self):
        dest, run = self.fetch(str(self.repos.super), "main", "--submodules")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual("v1\n", (dest / "deps" / "lib" / "lib.txt").read_text())
        self.assertEqual(self.repos.super_sha, self.git_fetch_events(run)[""]["sha"])

    def test_bundle_source_with_submodules(self):
        """A bundle whose spec lives inside a submodule loads only with submodules."""

        def manifest(extra: str) -> Path:
            path = self.work / "envy.lua"
            path.write_text(
                make_manifest(
                    f"""
BUNDLES = {{
    tc = {{ identity = "test.subs@v1", source = "{self.repos.super.as_posix()}",
           ref = "{self.repos.super_sha}"{extra} }},
}}
PACKAGES = {{
    {{ spec = "test.subtool@v1", bundle = "tc", setup = {{ "main" }} }},
}}
"""
                ),
                encoding="utf-8",
            )
            return path

        without = self.install(manifest(""))
        self.assertNotEqual(0, without.returncode)

        run = self.install(manifest(", submodules = { '!deps/other' }"))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"", "deps/lib", "deps/lib/vendor/leaf"},
                         set(self.git_fetch_events(run)))

    def test_fetch_verb_with_submodules(self):
        spec = self.write_spec(
            "subfetch.lua",
            f"""IDENTITY = "local.subfetch@v1"
FETCH = {{
    source = "{self.repos.super.as_posix()}",
    ref = "{self.repos.super_sha}",
    submodules = {{ "!deps/other" }},
}}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)
    local function exists(p)
        local f = io.open(stage_dir .. "/super.git/" .. p, "r")
        if f then f:close() end
        return f ~= nil
    end
    assert(exists("deps/lib/vendor/leaf/leaf.txt"), "nested submodule missing")
    assert(not exists("deps/other/other.txt"), "excluded submodule fetched")
end
""",
        )
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "local.subfetch@v1", source = "{spec.as_posix()}" }} }}'
        )
        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)

    def test_fetch_table_rejects_unknown_keys(self):
        spec = self.write_spec(
            "typo.lua",
            f"""IDENTITY = "local.typo@v1"
FETCH = {{
    source = "{self.repos.super.as_posix()}",
    ref = "{self.repos.super_sha}",
    submodule = true,
}}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options) end
""",
        )
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "local.typo@v1", source = "{spec.as_posix()}" }} }}'
        )
        run = self.install(manifest)
        self.assertNotEqual(0, run.returncode)
        self.assertIn("submodule", run.stderr)

    def install_spec(self, name: str, body: str):
        spec = self.write_spec(f"{name}.lua", f'IDENTITY = "local.{name}@v1"\n{body}')
        manifest = self.write_manifest(
            f'PACKAGES = {{ {{ spec = "local.{name}@v1", source = "{spec.as_posix()}" }} }}'
        )
        return self.install(manifest)

    def test_fetch_verb_with_a_submodule_predicate(self):
        """Asked once per submodule found, nested ones only under a kept parent."""
        run = self.install_spec(
            "subpred",
            f"""local keep = {{ ["deps/lib"] = true, ["deps/lib/vendor/leaf"] = true }}
local SEEN = {{}}
FETCH = {{
    source = "{self.repos.super.as_posix()}",
    ref = "{self.repos.super_sha}",
    submodules = function(sm)
        assert(sm.path ~= "deps/skipped", "asked about an update = none submodule")
        SEEN[sm.path] = sm
        return keep[sm.path] == true
    end,
}}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)
    local function exists(p)
        local f = io.open(stage_dir .. "/super.git/" .. p, "r")
        if f then f:close() end
        return f ~= nil
    end
    assert(exists("deps/lib/vendor/leaf/leaf.txt"), "nested submodule missing")
    assert(not exists("deps/other/other.txt"), "rejected submodule fetched")
    assert(SEEN["deps/other"].name == "other-mod", "name")
    assert(SEEN["deps/lib"].sha == "{self.repos.lib_c1}", "sha")
    assert(SEEN["deps/lib"].url == "{self.repos.lib.as_posix()}", SEEN["deps/lib"].url)
    assert(SEEN["deps/lib/vendor/leaf"].url == "{self.repos.leaf.as_posix()}", "url")
end
""",
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"", "deps/lib", "deps/lib/vendor/leaf"},
                         set(self.git_fetch_events(run)))

    def test_envy_fetch_predicate_prunes_a_rejected_subtree(self):
        run = self.install_spec(
            "subpredfn",
            f"""FETCH = function(tmp_dir, options)
    local seen = {{}}
    envy.fetch({{
        source = "{self.repos.super.as_posix()}",
        ref = "{self.repos.super_sha}",
        submodules = function(sm)
            seen[#seen + 1] = sm.path
            return sm.name == "other-mod"
        end,
    }}, {{ dest = tmp_dir }})
    assert(table.concat(seen, ",") == "deps/lib,deps/other", table.concat(seen, ","))
    local f = io.open(tmp_dir .. "/super.git/deps/other/other.txt", "r")
    assert(f, "kept submodule missing")
    f:close()
end
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options) end
""",
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"", "deps/other"}, set(self.git_fetch_events(run)))

    def test_predicates_of_parallel_trees_take_turns(self):
        """Two trees fetch at once; their predicates share one Lua state, one at a time."""
        def entry(dest: str) -> str:
            return (f'{{ source = "{self.repos.super.as_posix()}", '
                    f'ref = "{self.repos.super_sha}", dest = "{dest}", submodules = slow }}')

        run = self.install_spec(
            "subpredpar",
            f"""local inside = false
local function slow(sm)
    assert(not inside, "two submodule predicates ran at once")
    inside = true
    local t = os.clock()
    while os.clock() - t < 0.05 do end
    inside = false
    return true
end
FETCH = {{ {entry("a")}, {entry("b")} }}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options) end
""",
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(2, sum(1 for e in run.events("git_fetch")
                                if e.raw["path"] == "deps/lib/vendor/leaf"))

    def test_predicate_prunes_a_submodule_whose_url_will_not_resolve(self):
        for name, keep, ok in (("subpredurlok", 'sm.path ~= "deps/broken"', True),
                               ("subpredurlbad", "true", False)):
            with self.subTest(keep=keep):
                run = self.install_spec(
                    name,
                    f"""FETCH = {{
    source = "{self.repos.badurl.as_posix()}",
    ref = "{self.repos.badurl_sha}",
    submodules = function(sm) return {keep} end,
}}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options) end
""",
                )
                if ok:
                    self.assertEqual(0, run.returncode, run.stderr)
                    self.assertEqual({"", "deps/lib", "deps/lib/vendor/leaf"},
                                     set(self.git_fetch_events(run)))
                else:
                    self.assertNotEqual(0, run.returncode)
                    self.assertIn("climbs above", run.stderr)

    def test_declarative_predicate_reads_a_dependency_through_envy_package(self):
        """The predicate gets FETCH's envy.* context: here, a list another package built."""
        dep = self.write_spec(
            "subkeep.lua",
            """IDENTITY = "local.subkeep@v1"
function FETCH(tmp_dir, options) end
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options)
    local f = assert(io.open(install_dir .. "/keep.txt", "w"))
    f:write("deps/lib\\n")
    f:close()
end
""",
        )
        run = self.install_spec(
            "subpredctx",
            f"""DEPENDENCIES = {{
    {{ spec = "local.subkeep@v1", source = "{dep.as_posix()}", needed_by = "fetch" }},
}}
FETCH = {{
    source = "{self.repos.super.as_posix()}",
    ref = "{self.repos.super_sha}",
    submodules = function(sm)
        local f = assert(io.open(envy.package("local.subkeep@v1") .. "/keep.txt"))
        local keep = "\\n" .. f:read("a")
        f:close()
        return keep:find("\\n" .. sm.path .. "\\n", 1, true) ~= nil
    end,
}}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options) end
""",
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"", "deps/lib"}, set(self.git_fetch_events(run)))

    def test_submodule_predicate_must_answer_with_a_boolean(self):
        for answer, expected in (("nil", "must return a boolean"),
                                 ('error("no such list")', "no such list")):
            with self.subTest(answer=answer):
                run = self.install_spec(
                    "subprednil",
                    f"""FETCH = {{
    source = "{self.repos.super.as_posix()}",
    ref = "{self.repos.super_sha}",
    submodules = function(sm) return {answer} end,
}}
function INSTALL(install_dir, stage_dir, fetch_dir, tmp_dir, options) end
""",
                )
                self.assertNotEqual(0, run.returncode)
                self.assertIn(expected, run.stderr)
                self.assertIn("deps/lib", run.stderr)


@unittest.skipIf(_GIT is None, "git binary not available")
class TestFetchGitSubmodulesServed(_SubmoduleCase):
    """Strategies a smart server makes possible, which the local transport cannot."""

    envy_watchdog_timeout = 30

    def serve(self, reachable_wants: bool) -> None:
        """A git:// server over the fixture; upload-pack takes the want policy via env."""
        server = GitServer(self.repos.root, {
            **os.environ,
            "GIT_CONFIG_COUNT": "1",
            "GIT_CONFIG_KEY_0": "uploadpack.allowReachableSHA1InWant",
            "GIT_CONFIG_VALUE_0": "true" if reachable_wants else "false",
        })
        self.addCleanup(server.close)
        self.port = server.port

    def url(self, name: str) -> str:
        return f"git://127.0.0.1:{self.port}/{name}.git"

    def test_tip_shallow_and_full_fallback(self):
        """The superproject's tip goes shallow anywhere; lib's non-tip pin cannot."""
        self.serve(reachable_wants=False)
        dest, run = self.fetch(self.url("dsuper"), self.repos.dsuper_sha, "--submodules")
        self.assertEqual(0, run.returncode, run.stderr)
        events = self.git_fetch_events(run)
        self.assertEqual(("tip", 1), (events[""]["strategy"], events[""]["depth"]))
        self.assertEqual(("full", 0),
                         (events["deps/lib"]["strategy"], events["deps/lib"]["depth"]))
        self.assertEqual("v1\n", (dest / "deps" / "lib" / "lib.txt").read_text())
        self.assertEqual("leaf\n",
                         (dest / "deps/lib/vendor/leaf/leaf.txt").read_text())
        self.assertEqual(self.url("leaf"), events["deps/lib/vendor/leaf"]["url"])

    def test_unadvertised_commit_goes_shallow_when_allowed(self):
        self.serve(reachable_wants=True)
        dest, run = self.fetch(self.url("dsuper"), self.repos.dsuper_sha, "--submodules")
        self.assertEqual(0, run.returncode, run.stderr)
        lib = self.git_fetch_events(run)["deps/lib"]
        self.assertEqual(("oid", 1), (lib["strategy"], lib["depth"]))
        self.assertTrue((dest / ".git" / "modules" / "deps" / "lib" / "shallow").is_file())
        self.assertEqual("v1\n", (dest / "deps" / "lib" / "lib.txt").read_text())

    def test_row_lands_on_the_tree_count(self):
        """The row ends on N/N submodules. Off a TTY only the last frame is certain to
        print; the counts and child rows along the way are unit-tested (git_progress)."""
        self.serve(reachable_wants=True)
        env = test_config.get_test_env()
        env["TERM"] = "dumb"
        env["ENVY_TEST_FALLBACK_THROTTLE_MS"] = "0"
        _, run = self.fetch(self.url("dsuper"), self.repos.dsuper_sha, "--submodules",
                            env=env)
        self.assertEqual(0, run.returncode, run.stderr)
        counts = re.findall(r"(\d+)/(\d+) submodules", run.stderr)
        self.assertEqual(("2", "2"), counts[-1] if counts else None, run.stderr)

    def test_served_superproject_cannot_reach_local_paths(self):
        self.serve(reachable_wants=True)
        _, run = self.fetch(self.url("evil"), self.repos.evil_sha, "--submodules")
        self.assertNotEqual(0, run.returncode)
        self.assertIn("refusing local submodule url", run.stderr)
        self.assertNotIn("deps/other", self.git_fetch_events(run))


@unittest.skipUnless(os.environ.get("ENVY_TEST_ESP_IDF"), "set ENVY_TEST_ESP_IDF=1")
class TestFetchGitSubmodulesEspIdf(EnvyTestCase):
    """Issue #391's acceptance check; several GB of network, so opt-in only."""

    envy_watchdog_timeout = 3600
    V61 = "fff9895c82d744c7237be8847347bdd1b07c6643"

    def test_matches_shallow_recursive_clone(self):
        url = "https://github.com/espressif/esp-idf.git"
        dest = self.work / "envy"
        run = self.run_envy("fetch", url, dest, "--ref", self.V61, "--submodules")
        self.assertEqual(0, run.returncode, run.stderr)

        ref = self.work / "git"
        _git(*_AS_COMMITTED, "clone", "--branch", "v6.1", "--depth", "1", "--recurse-submodules",
             "--shallow-submodules", url, ref, cwd=self.work)
        self.assertEqual(_tree(ref), _tree(dest))


if __name__ == "__main__":
    unittest.main()
