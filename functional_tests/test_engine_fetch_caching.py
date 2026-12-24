"""Functional tests for engine declarative fetch per-file caching.

Tests package cache management: per-file caching across partial failures,
corruption detection/recovery, and SHA256-based revalidation.

Partial-failure states are produced by pointing one FETCH entry at a file that
does not exist yet: the other entries download and land in fetch/, that one
fails, and the run aborts. Creating the file between runs completes the spec.
The spec text is the cache key, so both runs must use the identical entry list
-- the missing entry has to stay in the spec rather than being added later.
"""

import hashlib
import io
import os
import shutil
import subprocess
import tarfile
import tempfile
from pathlib import Path
import unittest

from . import test_config
from .env import EnvyTestCase
from .trace_parser import TraceParser

# Inline test files for fetch caching tests
TEST_FILES = {
    "simple.lua": "-- Simple test script for lua_util tests\nexpected_value = 42\n",
    "print_single.lua": 'print("hello")\n',
    "print_multiple.lua": 'print("a", "b", "c")\n',
}


class TestEngineFetchCaching(EnvyTestCase):
    """Tests for per-file package caching and recovery."""

    def setUp(self):
        super().setUp()
        self.test_files_dir = self.make_temp_dir("test_files_dir")
        # Enable trace for all tests if ENVY_TEST_TRACE is set
        self.trace_flag = ["--trace"] if os.environ.get("ENVY_TEST_TRACE") else []

        # Write inline test files to temp directory
        for name, content in TEST_FILES.items():
            (self.test_files_dir / name).write_text(content, encoding="utf-8")

    def lua_path(self, filename: str) -> str:
        """Get Lua-safe path to test file."""
        return (self.test_files_dir / filename).as_posix()

    def get_file_hash(self, filepath):
        """Get SHA256 hash of file using envy hash command."""
        result = test_config.run(
            [str(self.envy), "hash", str(filepath)],
            capture_output=True,
            text=True,
            check=True,
        )
        return result.stdout.strip().split("  ", 1)[0]

    def empty_file_hash(self, scratch_dir):
        """SHA256 of an empty file -- what a to-be-created missing file will hash to."""
        probe = scratch_dir / "empty_probe.txt"
        probe.write_text("")
        return self.get_file_hash(probe)

    def write_fetch_spec(self, dest_dir, sources):
        """Write the shared fetch spec; `sources` is a list of (source, sha256|None)."""
        entries = "".join(
            f'  {{ source = "{src}"'
            + (f', sha256 = "{sha}"' if sha else "")
            + " },\n"
            for src, sha in sources
        )
        path = dest_dir / "fetch_array.lua"
        path.write_text(
            f'IDENTITY = "local.fetch_array@v1"\n\nFETCH = {{\n{entries}}}\n',
            encoding="utf-8",
        )
        return path

    def run_engine(self, cache_root, spec, trace_file=None):
        """Install the spec through a generated manifest, with verbose logging."""
        manifest = test_config.write_spec_manifest(
            Path(spec).parent, [("local.fetch_array@v1", spec)]
        )
        return test_config.run(
            [
                str(self.envy),
                f"--cache-root={cache_root}",
                f"--trace=file:{trace_file}" if trace_file else "--trace",
                "--verbose",
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
        )

    def sole_variant_dir(self, cache_root, identity="local.fetch_array@v1"):
        """The single cache variant directory for `identity`."""
        identity_dir = cache_root / "packages" / identity
        self.assertTrue(
            identity_dir.exists(), f"Identity dir should exist: {identity_dir}"
        )
        variant_dirs = list(identity_dir.glob("*-blake3-*"))
        self.assertEqual(
            len(variant_dirs), 1, f"Expected 1 variant dir, found: {variant_dirs}"
        )
        return variant_dirs[0]

    def partial_fetch_spec(self, cache_root):
        """Spec whose last entry is missing; returns (spec_path, missing_file).

        Run it once to get a failed run with the other files cached in fetch/,
        then create `missing_file` to let a second run complete.
        """
        missing_file = cache_root / "temp_files" / "fetch_missing.lua"
        missing_file.parent.mkdir(parents=True, exist_ok=True)
        spec = self.write_fetch_spec(
            cache_root,
            [
                (
                    self.lua_path("simple.lua"),
                    self.get_file_hash(self.test_files_dir / "simple.lua"),
                ),
                (
                    self.lua_path("print_single.lua"),
                    self.get_file_hash(self.test_files_dir / "print_single.lua"),
                ),
                # No sha256 - should still work (permissive mode)
                (self.lua_path("print_multiple.lua"), None),
                (
                    f"file://{missing_file.as_posix()}",
                    self.empty_file_hash(cache_root),
                ),
            ],
        )
        return spec, missing_file

    def test_declarative_fetch_partial_failure_then_complete(self):
        """Partial failure caches successful files; completion reuses them."""
        # Use shared cache root so second run sees first run's cached files
        shared_cache = self.make_temp_dir("shared_cache")

        try:
            spec, missing_file = self.partial_fetch_spec(shared_cache)

            # Run 1: three files succeed, the missing one fails the run
            result1 = self.run_engine(shared_cache, spec)
            self.assertNotEqual(result1.returncode, 0, "Expected partial failure")
            self.assertIn(
                "fetch failed",
                result1.stderr.lower(),
                f"Expected fetch failure: {result1.stderr}",
            )

            # Successful downloads survive the failed run in the package cache
            fetch_dir = self.sole_variant_dir(shared_cache) / "fetch"
            self.assertTrue(
                (fetch_dir / "simple.lua").exists(), "simple.lua should be cached"
            )
            self.assertTrue(
                (fetch_dir / "print_single.lua").exists(),
                "print_single.lua should be cached",
            )

            # Empty file matches the SHA256 the spec declared for it
            missing_file.write_text("")

            # Run 2: completion with cache - same cache root
            trace_file2 = shared_cache / "trace2.jsonl"
            result2 = self.run_engine(shared_cache, spec, trace_file2)
            self.assertEqual(
                result2.returncode, 0, f"Second run failed: {result2.stderr}"
            )

            # Structured trace: the two sha-bearing files are reused from the
            # per-file cache; the previously-missing file and the un-hashed one
            # are downloaded.
            parser2 = TraceParser(trace_file2)
            skipped = parser2.filter_by_spec_and_event(
                "local.fetch_array@v1", "download_skipped"
            )
            completed = parser2.filter_by_spec_and_event(
                "local.fetch_array@v1", "download_complete"
            )
            self.assertEqual(
                len(skipped), 2, f"Expected 2 cached files reused, got: {skipped}"
            )
            self.assertEqual(
                len(completed), 2, f"Expected 2 files downloaded, got: {completed}"
            )

            # Same facts on the log sink, which tests the verbose narrative too
            self.assertIn(
                "cached (sha ok)",
                result2.stderr.lower(),
                f"Expected per-file cache reuse log: {result2.stderr}",
            )
            self.assertIn(
                "downloading 2 file(s)",
                result2.stderr,
                f"Expected 2 downloads in second run: {result2.stderr}",
            )
        finally:
            shutil.rmtree(shared_cache, ignore_errors=True)

    def test_declarative_fetch_corrupted_cache(self):
        """Corrupted files in fetch/ are detected and re-downloaded."""
        shared_cache = self.make_temp_dir("shared_cache")

        try:
            spec, missing_file = self.partial_fetch_spec(shared_cache)

            # Run 1: populates fetch/ but fails on the missing entry
            self.assertNotEqual(self.run_engine(shared_cache, spec).returncode, 0)

            variant_dir = self.sole_variant_dir(shared_cache)
            fetch_dir = variant_dir / "fetch"

            # Corrupt simple.lua (garbage that won't match its SHA256)
            (fetch_dir / "simple.lua").write_text(
                "GARBAGE CONTENT THAT WILL FAIL SHA256 VERIFICATION"
            )
            missing_file.write_text("")

            # Run 2: should detect corruption and re-download
            result = self.run_engine(shared_cache, spec)
            self.assertEqual(result.returncode, 0, f"Should succeed: {result.stderr}")
            self.assertIn(
                "sha mismatch",
                result.stderr.lower(),
                f"Expected sha mismatch detection: {result.stderr}",
            )

            # Package completed: fetch/ is deleted, entry marker and pkg/ remain
            self.assertTrue(
                (variant_dir / "envy-complete").exists(),
                "Entry-level completion marker should exist after successful install",
            )
            self.assertTrue(
                (variant_dir / "pkg").exists(),
                "Package directory should exist after completion",
            )
        finally:
            shutil.rmtree(shared_cache, ignore_errors=True)

    def test_declarative_fetch_complete_but_unmarked(self):
        """All files present with correct SHA256, though no import vouches for them."""
        shared_cache = self.make_temp_dir("shared_cache")

        try:
            spec, missing_file = self.partial_fetch_spec(shared_cache)

            # Run 1: establishes the cache structure, then fails
            self.assertNotEqual(self.run_engine(shared_cache, spec).returncode, 0)

            variant_dir = self.sole_variant_dir(shared_cache)
            fetch_dir = variant_dir / "fetch"
            fetch_dir.mkdir(parents=True, exist_ok=True)

            # Hand-populate every fetch entry so the content is complete. The fourth
            # entry's source is deliberately left absent, so the only way the run below
            # can succeed is by reusing this cached copy -- a reuse regression fails
            # outright instead of re-downloading.
            for name in TEST_FILES:
                shutil.copy(self.test_files_dir / name, fetch_dir / name)
            (fetch_dir / missing_file.name).write_text("")

            # Run 2: should verify cached files by SHA256 and reuse them
            result = self.run_engine(shared_cache, spec)
            self.assertEqual(result.returncode, 0, f"Should succeed: {result.stderr}")

            # All three sha-bearing entries are reused on content alone
            self.assertEqual(
                result.stderr.lower().count("cached (sha ok)"),
                3,
                f"Expected all hashed files reused: {result.stderr}",
            )
            # print_multiple.lua has no SHA256 so it cannot be trusted, and it is
            # the only one -- this count is what holds the premise above honest.
            self.assertIn(
                "downloading 1 file(s)",
                result.stderr,
                f"Only the un-hashed file should download: {result.stderr}",
            )

            self.assertTrue(
                (variant_dir / "envy-complete").exists(),
                "Entry-level completion marker should exist after successful install",
            )
        finally:
            shutil.rmtree(shared_cache, ignore_errors=True)

    def test_directory_source_survives_a_failed_sibling(self):
        """A fetched directory carries no sha256, so a retry replaces it whole."""
        tree = self.test_files_dir / "tree"
        (tree / "nested").mkdir(parents=True)
        (tree / "nested" / "old.txt").write_text("first attempt")
        late = self.test_files_dir / "late.txt"
        self.write_spec(
            "dirs.lua",
            f"""IDENTITY = "local.dirs@v1"
FETCH = {{ {{ source = "{tree.as_posix()}" }}, {{ source = "{late.as_posix()}" }} }}
INSTALL = function(install_dir, stage_dir, fetch_dir)
  envy.copy(fetch_dir .. "tree", install_dir .. "tree")
end
""",
        )
        manifest = test_config.write_spec_manifest(
            self.work, [("local.dirs@v1", self.work / "dirs.lua")]
        )

        self.assertIn("late.txt", self.install(manifest).stderr)
        late.write_text("here now")
        (tree / "nested" / "old.txt").rename(tree / "nested" / "new.txt")

        run = self.install(manifest)
        self.assertEqual(0, run.returncode, run.stderr)
        payload = self.sole_variant_dir(self.cache_root, "local.dirs@v1") / "pkg" / "tree"
        self.assertEqual(["new.txt"], [p.name for p in (payload / "nested").iterdir()])


class TestRetryAfterAFailedAttempt(EnvyTestCase):
    """The package key ignores the spec's text, so a spec edited after a failure lands on
    the same entry. What it installs must be what an empty cache would have given it."""

    IDENTITY = "local.retry@v1"

    def setUp(self):
        super().setUp()
        self.ready = self.work / "ready"  # absent: the transient fault is still there

    def source(self, name: str, content: str) -> str:
        """A pinned FETCH entry for a local file holding `content`."""
        path = self.write_spec(f"src/{name}", content)
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        return f'{{ source = "{self.lua_path(path)}", sha256 = "{digest}" }}'

    def attempt(self, fetch: str, verbs: str = ""):
        """Install a spec with this FETCH; `$READY` in `verbs` is the transient fault."""
        fault = f'if not envy.exists("{self.lua_path(self.ready)}") then error("hiccup") end'
        spec = self.write_spec(
            "retry.lua",
            f'IDENTITY = "{self.IDENTITY}"\nFETCH = {fetch}\n'
            + verbs.replace("$READY", fault),
        )
        return self.install(
            test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])
        )

    def assertPayload(self, run, expected: dict[str, str]):
        self.assertEqual(0, run.returncode, run.stderr)
        entries = self.pkg_entries(self.IDENTITY)
        self.assertEqual(1, len(entries), entries)
        pkg = entries[0] / "pkg"
        self.assertEqual(
            expected,
            {
                p.relative_to(pkg).as_posix(): p.read_text(encoding="utf-8")
                for p in pkg.rglob("*")
                if p.is_file()
            },
        )

    def assertFails(self, run, why: str):
        self.assertNotEqual(0, run.returncode, run.stderr)
        self.assertIn(why, run.stderr)

    BROKEN_BUILD = 'BUILD = function() error("hiccup") end\n'

    def test_an_edited_url_and_hash_replace_the_first_download(self):
        one, two = self.source("one.txt", "ONE"), self.source("two.txt", "TWO")
        self.assertFails(self.attempt(one, self.BROKEN_BUILD), "hiccup")
        self.assertPayload(self.attempt(two), {"two.txt": "TWO"})

    def test_an_unpinned_file_downloads_again(self):
        path = self.write_spec("src/d.txt", "v1")
        fetch = f'"{self.lua_path(path)}"'
        self.assertFails(self.attempt(fetch, self.BROKEN_BUILD), "hiccup")
        path.write_text("v2", encoding="utf-8")
        self.assertPayload(self.attempt(fetch), {"d.txt": "v2"})

    def test_an_error_page_served_as_an_archive_is_not_kept(self):
        """A captive portal's 200, then the real network: the rerun asks the server again."""
        served = self.make_temp_dir("served")
        requests: list[str] = []
        url = self.serve_directory(served, requests)
        (served / "t.tar.gz").write_text("<html>please log in</html>", encoding="utf-8")
        self.assertNotEqual(0, self.attempt(f'"{url}/t.tar.gz"').returncode)

        with tarfile.open(served / "t.tar.gz", "w:gz") as tar:
            info = tarfile.TarInfo("ver.txt")
            info.size = 4
            tar.addfile(info, io.BytesIO(b"real"))
        self.assertPayload(self.attempt(f'"{url}/t.tar.gz"'), {"ver.txt": "real"})
        self.assertEqual(2, len(requests), requests)

    def test_an_edited_fetch_function_runs_again(self):
        fetch = 'function(tmp) envy.write(tmp .. "v", "%s"); envy.commit_fetch("v") end\n'
        self.assertFails(self.attempt(fetch % "1", self.BROKEN_BUILD), "hiccup")
        self.assertPayload(self.attempt(fetch % "2"), {"v": "2"})

    def test_a_fetch_function_runs_again_for_what_it_left_in_tmp_dir(self):
        """tmp_dir is wiped with work/, so a build that reads it needs FETCH run again."""
        fetch = 'function(tmp) envy.write(tmp .. "s.txt", "S") end\n'
        build = (
            "BUILD = function(install_dir, stage_dir, fetch_dir, tmp_dir)\n"
            '  $READY\n  envy.copy(tmp_dir .. "s.txt", install_dir .. "s.txt")\nend\n'
        )
        self.assertFails(self.attempt(fetch, build), "hiccup")
        self.ready.touch()
        self.assertPayload(self.attempt(fetch, build), {"s.txt": "S"})

    def test_a_file_a_failed_phase_moved_out_of_fetch_comes_back(self):
        moved = self.source("tool.bin", "TOOL")
        install = (
            "INSTALL = function(install_dir, stage_dir, fetch_dir)\n"
            '  envy.move(fetch_dir .. "tool.bin", install_dir .. "tool.bin")\n  $READY\nend\n'
        )
        self.assertFails(self.attempt(moved, install), "hiccup")
        self.ready.touch()
        self.assertPayload(self.attempt(moved, install), {"tool.bin": "TOOL"})

    def test_a_stage_that_moved_its_input_runs_again(self):
        """The rerun once skipped STAGE on the empty fetch/ and completed without the tool."""
        moved = self.source("tool.bin", "TOOL")
        verbs = (
            'STAGE = function(fetch_dir, stage_dir) envy.move(fetch_dir .. "tool.bin", '
            'stage_dir .. "tool.bin") end\n'
            'BUILD = function(_, stage_dir) $READY envy.write(stage_dir .. "b", "B") end\n'
        )
        self.assertFails(self.attempt(moved, verbs), "hiccup")
        self.ready.touch()
        self.assertPayload(self.attempt(moved, verbs), {"tool.bin": "TOOL", "b": "B"})

    def test_a_dropped_entry_leaves_the_payload(self):
        """The dropped entry failed its hash: its bytes were known bad, and still shipped."""
        good, evil = self.source("good.txt", "G"), self.source("evil.txt", "E")
        (self.work / "src" / "evil.txt").write_text("tampered", encoding="utf-8")
        self.assertFails(self.attempt(f"{{ {good}, {evil} }}"), "SHA256 mismatch")

        kept = self.pkg_entries(self.IDENTITY)[0] / "fetch"
        self.assertEqual(["good.txt"], [p.name for p in kept.iterdir()])
        self.assertPayload(self.attempt(f"{{ {good} }}"), {"good.txt": "G"})

    def test_a_committed_directory_can_be_committed_again(self):
        fetch = (
            'function(tmp) envy.write(tmp .. "lib/a.txt", "A"); envy.commit_fetch("lib")\n'
            "  $READY end\n"
        ).replace("$READY", f'assert(envy.exists("{self.lua_path(self.ready)}"), "hiccup")')
        install = (
            "INSTALL = function(install_dir, stage_dir, fetch_dir)\n"
            '  envy.copy(fetch_dir .. "lib", install_dir .. "lib")\nend\n'
        )
        self.assertFails(self.attempt(fetch, install), "hiccup")
        self.ready.touch()
        self.assertPayload(self.attempt(fetch, install), {"lib/a.txt": "A"})

    def test_a_returned_declaration_still_reuses_verified_files(self):
        """A function that returns its FETCH keeps the per-file cache a table has."""
        one, late = self.source("one.txt", "ONE"), self.source("late.txt", "LATE")
        (self.work / "src" / "late.txt").unlink()
        fetch = f"function() return {{ {one}, {late} }} end\n"
        self.assertNotEqual(0, self.attempt(fetch).returncode)
        self.write_spec("src/late.txt", "LATE")
        (self.work / "src" / "one.txt").unlink()  # only the kept copy can supply it

        run = self.attempt(fetch)
        self.assertPayload(run, {"one.txt": "ONE", "late.txt": "LATE"})
        self.assertEqual(1, len(run.events("download_skipped", self.IDENTITY)))

    def serve_big(self, names: str) -> dict[str, str]:
        """A pinned HTTP entry for each letter of `names`; self.requests logs every GET."""
        self.requests: list[str] = []
        self.served = self.make_temp_dir("served")
        url = self.serve_directory(self.served, self.requests)
        entries = {}
        for name in names:
            (self.served / name).write_text(name, encoding="utf-8")
            digest = hashlib.sha256(name.encode()).hexdigest()
            entries[name] = f'{{ source = "{url}/{name}", sha256 = "{digest}" }}'
        return entries

    def assertDownloads(self, expected: list[str]):
        self.assertEqual([f"/{name}" for name in expected], sorted(self.requests))
        self.requests.clear()

    def test_verified_files_outlive_an_attempt_that_never_fetched(self):
        """A mistake in FETCH, made while fixing something else, cost every download."""
        mistakes = {
            "a misspelled field": lambda f: f.replace("sha256", "sha25", 1),
            "a function that throws": lambda f: 'function() error("offline") end',
            "a ref on a file": lambda f: f.replace("source", 'ref = "v1", source', 1),
        }
        for what, spoil in mistakes.items():
            with self.subTest(what):
                if (self.cache_root / "packages").exists():
                    test_config.rmtree(self.cache_root / "packages")
                entry = self.serve_big("abc")
                (self.served / "c").unlink()
                fetch = f"{{ {entry['a']}, {entry['b']}, {entry['c']} }}"
                self.assertFails(self.attempt(fetch), "404")
                self.assertDownloads(["a", "b", "c"])

                self.assertNotEqual(0, self.attempt(spoil(fetch)).returncode)
                self.assertDownloads([])

                (self.served / "c").write_text("c", encoding="utf-8")
                self.assertPayload(self.attempt(fetch), {"a": "a", "b": "b", "c": "c"})
                self.assertDownloads(["c"])

    def test_verified_files_outlive_a_killed_attempt(self):
        """Killed before it had judged them, a retry left them where the next one cleans."""
        fetch = self.serve_big("ab")
        both = f"{{ {fetch['a']}, {fetch['b']} }}"
        self.assertFails(self.attempt(both, self.BROKEN_BUILD), "hiccup")
        self.assertDownloads(["a", "b"])

        parked = self.work / "parked"
        spec = self.write_spec(
            "retry.lua",
            f'IDENTITY = "{self.IDENTITY}"\nFETCH = function()\n'
            f'  envy.write("{self.lua_path(parked)}", "")\n  while true do end\nend\n',
        )
        manifest = test_config.write_spec_manifest(self.work, [(self.IDENTITY, spec)])
        retry = test_config.popen(
            [str(self.envy), "--cache-root", str(self.cache_root)]
            + ["install", "--manifest", str(manifest)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self.addCleanup(retry.wait)
        self.addCleanup(retry.kill)
        self.await_condition(parked.exists, "the retry's FETCH", retry)
        retry.kill()
        retry.wait()

        self.assertPayload(self.attempt(both), {"a": "a", "b": "b"})
        self.assertDownloads([])

    def test_an_entry_dropped_for_one_attempt_is_not_downloaded_again(self):
        entry = self.serve_big("ab")
        both, one = f"{{ {entry['a']}, {entry['b']} }}", f"{{ {entry['a']} }}"
        for fetch in (both, one):
            self.assertFails(self.attempt(fetch, self.BROKEN_BUILD), "hiccup")
        self.assertDownloads(["a", "b"])
        self.assertPayload(self.attempt(both), {"a": "a", "b": "b"})
        self.assertDownloads([])
        entry_dir = self.pkg_entries(self.IDENTITY)[0]
        self.assertEqual(
            ["envy-complete", "fetch", "pkg"], sorted(p.name for p in entry_dir.iterdir())
        )

    @unittest.skipIf(os.name == "nt" or os.geteuid() == 0, "needs modes that bind")
    def test_a_fetch_a_failed_phase_made_read_only_is_usable(self):
        entry = self.serve_big("a")["a"]
        lock = 'BUILD = function(_, _, f) envy.run("chmod 555 " .. f) error("hiccup") end\n'
        self.assertFails(self.attempt(entry, lock), "hiccup")
        self.assertPayload(self.attempt(entry), {"a": "a"})
        self.assertDownloads(["a"])

    def test_a_marker_an_older_envy_left_does_not_stand_in_for_fetch(self):
        """It wrote fetch/envy-complete after every FETCH, into this same shared cache."""
        one, two = self.source("one.txt", "ONE"), self.source("two.txt", "TWO")
        self.assertFails(self.attempt(one, self.BROKEN_BUILD), "hiccup")
        (self.pkg_entries(self.IDENTITY)[0] / "fetch" / "envy-complete").touch()
        self.assertPayload(self.attempt(two), {"two.txt": "TWO"})


if __name__ == "__main__":
    unittest.main()
