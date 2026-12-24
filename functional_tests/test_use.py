"""`envy use` retargets a manifest's pinned envy version, pin and all.

Two things above all: a failure leaves the manifest byte-for-byte as it was, and the pin it
writes is the hash of what the mirror actually serves.
"""

from __future__ import annotations

import hashlib
import http.server
import sys
import unittest
from pathlib import Path

from . import test_config
from .env import EnvyTestCase

_STALE_PIN = "0" * 64
_SUMS_BODY = b"%s  envy-darwin-arm64.tar.gz\n" % (b"deadbeef" * 8)
_FRESH_PIN = hashlib.sha256(_SUMS_BODY).hexdigest()

_UNREACHABLE = "http://127.0.0.1:1/never-contacted"  # --force is only proven if a fetch can't


class UseTests(EnvyTestCase):
    def setUp(self):
        super().setUp()
        self.mirror = self.make_temp_dir("mirror")
        self.mirror_url = self.serve_directory(self.mirror)
        self.publish("0.1.6")

    def publish(self, version: str) -> None:
        """Put a SHA256SUMS at v<version>/ on the stub mirror, as a release does."""
        release = self.mirror / f"v{version}"
        release.mkdir(parents=True, exist_ok=True)
        (release / "SHA256SUMS").write_bytes(_SUMS_BODY)

    def manifest(self, header: str, directory: Path | None = None) -> Path:
        path = (directory or self.work) / "envy.lua"
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            f"-- envy.lua - Project manifest\n{header}PACKAGES = {{\n}}\n",
            encoding="utf-8",
        )
        return path

    def use(self, manifest: Path, *extra, **kwargs):
        return self.run_envy("use", "0.1.6", "--manifest", manifest, *extra, **kwargs)

    # -- the happy paths ----------------------------------------------------

    def test_leaves_nothing_in_temp(self):
        """The SHA256SUMS download dir goes with the run, file and all."""
        tmp = self.make_temp_dir("tmp")
        path = self.manifest('-- @envy version "0.1.5"\n')
        run = self.use(path, "--mirror", self.mirror_url,
                       env={**test_config.get_test_env(), "TMPDIR": str(tmp)})
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual([], [p.name for p in tmp.iterdir()])

    def test_retargets_an_unpinned_manifest(self):
        path = self.manifest('-- @envy version "0.1.5"\n')

        run = self.use(path, "--mirror", self.mirror_url)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            '-- envy.lua - Project manifest\n-- @envy version "0.1.6"\nPACKAGES = {\n}\n',
            path.read_text(encoding="utf-8"),
        )
        self.assertIn("0.1.5", run.stderr)
        self.assertIn("0.1.6", run.stderr)

    def test_points_at_sync_only_after_a_version_change(self):
        # Both the bootstrap scripts and .luarc.json are stamped from the running binary's
        # version, so only the newly pinned envy can restamp them.
        path = self.manifest('-- @envy version "0.1.5"\n')

        run = self.use(path, "--mirror", self.mirror_url)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("envy install --sync-only", run.stderr)

    def test_stays_quiet_about_restamping_when_only_the_pin_moved(self):
        # Same version, stale pin: the scripts and .luarc.json are already correct.
        path = self.manifest(
            f'-- @envy version "0.1.6"\n-- @envy sha256sums "{_STALE_PIN}"\n'
        )

        run = self.use(path, "--mirror", self.mirror_url)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn(_FRESH_PIN, path.read_text(encoding="utf-8"))
        self.assertNotIn("--sync-only", run.stderr)

    def test_repins_an_already_pinned_manifest(self):
        path = self.manifest(
            f'-- @envy version "0.1.5"\n-- @envy sha256sums "{_STALE_PIN}"\n'
        )

        run = self.use(path, "--mirror", self.mirror_url)

        self.assertEqual(0, run.returncode, run.stderr)
        content = path.read_text(encoding="utf-8")
        self.assertIn(f'-- @envy sha256sums "{_FRESH_PIN}"', content)
        self.assertNotIn(_STALE_PIN, content)
        self.assertIn('-- @envy version "0.1.6"', content)

    def test_reads_the_mirror_out_of_the_manifest(self):
        # No --mirror: the pin must come from wherever this project bootstraps from, or it
        # would attest against bytes it never downloads.
        path = self.manifest(
            f'-- @envy version "0.1.5"\n'
            f'-- @envy mirror "{self.mirror_url}"\n'
            f'-- @envy sha256sums "{_STALE_PIN}"\n'
        )

        run = self.use(path)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn(_FRESH_PIN, path.read_text(encoding="utf-8"))

    def test_pin_sums_adds_a_pin_below_the_version(self):
        path = self.manifest('-- @envy version "0.1.5"\n-- @envy bin "tools"\n')

        run = self.use(path, "--mirror", self.mirror_url, "--pin-sums")

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            "-- envy.lua - Project manifest\n"
            '-- @envy version "0.1.6"\n'
            f'-- @envy sha256sums "{_FRESH_PIN}"\n'
            '-- @envy bin "tools"\n'
            "PACKAGES = {\n}\n",
            path.read_text(encoding="utf-8"),
        )

    def test_no_pin_sums_drops_the_pin(self):
        path = self.manifest(
            f'-- @envy version "0.1.5"\n'
            f'-- @envy sha256sums "{_STALE_PIN}"\n'
            f'-- @envy bin "tools"\n'
        )

        run = self.use(path, "--mirror", self.mirror_url, "--no-pin-sums")

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            "-- envy.lua - Project manifest\n"
            '-- @envy version "0.1.6"\n'
            '-- @envy bin "tools"\n'
            "PACKAGES = {\n}\n",
            path.read_text(encoding="utf-8"),
        )

    def test_reports_no_change_when_already_current(self):
        path = self.manifest(
            f'-- @envy version "0.1.6"\n-- @envy sha256sums "{_FRESH_PIN}"\n'
        )
        before = path.read_bytes()

        run = self.use(path, "--mirror", self.mirror_url)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(before, path.read_bytes())
        self.assertIn("already", run.stderr)

    @unittest.skipIf(sys.platform == "win32", "symlinks need elevation on Windows")
    def test_a_linked_manifest_stays_a_link(self):
        """Projects sharing one manifest keep sharing it: the edit lands in the file."""
        shared = self.manifest('-- @envy version "0.1.5"\n', directory=self.work / "shared")
        link = self.work / "proj" / "envy.lua"
        link.parent.mkdir()
        link.symlink_to(Path("..") / "shared" / "envy.lua")

        run = self.use(link, "--mirror", self.mirror_url)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertTrue(link.is_symlink(), "the link became a file")
        self.assertIn('"0.1.6"', shared.read_text(encoding="utf-8"))

    def saving_mirror(self, path: Path, old: str, new: str) -> str:
        """A mirror that edits `path`, as an editor might, before it answers."""

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                text = path.read_text(encoding="utf-8")
                path.write_text(text.replace(old, new), encoding="utf-8")
                self.send_response(200)
                self.send_header("Content-Length", str(len(_SUMS_BODY)))
                self.end_headers()
                self.wfile.write(_SUMS_BODY)

            def log_message(self, format, *args) -> None:
                pass

        server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        thread = test_config.serve_in_thread(server)

        def stop():
            server.shutdown()
            server.server_close()
            thread.join(timeout=10)

        self.addCleanup(stop)
        return f"http://127.0.0.1:{server.server_address[1]}"

    def test_an_edit_saved_during_the_fetch_survives(self):
        path = self.manifest('-- @envy version "0.1.5"\n')
        mirror = self.saving_mirror(path, "PACKAGES = {\n", 'PACKAGES = {\n  "local.new@v1",\n')

        run = self.use(path, "--mirror", mirror, "--pin-sums")

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            "-- envy.lua - Project manifest\n"
            '-- @envy version "0.1.6"\n'
            f'-- @envy sha256sums "{_FRESH_PIN}"\n'
            'PACKAGES = {\n  "local.new@v1",\n}\n',
            path.read_text(encoding="utf-8"),
        )

    def test_a_pin_saved_during_the_fetch_is_updated(self):
        """The manifest attests from now on, whatever it said when the command started."""
        path = self.manifest('-- @envy version "0.1.5"\n-- @envy bin "tools"\n')
        pin = f'-- @envy sha256sums "{_STALE_PIN}"\n'
        mirror = self.saving_mirror(path, '-- @envy bin', f'{pin}-- @envy bin')

        run = self.use(path, "--mirror", mirror)

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            "-- envy.lua - Project manifest\n"
            '-- @envy version "0.1.6"\n'
            f'-- @envy sha256sums "{_FRESH_PIN}"\n'
            '-- @envy bin "tools"\n'
            "PACKAGES = {\n}\n",
            path.read_text(encoding="utf-8"),
        )
        self.assertIn(_FRESH_PIN, run.stderr)

    def test_a_pin_removed_during_the_fetch_stays_removed(self):
        pin = f'-- @envy sha256sums "{_STALE_PIN}"\n'
        path = self.manifest(f'-- @envy version "0.1.5"\n{pin}')

        run = self.use(path, "--mirror", self.saving_mirror(path, pin, ""))

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertNotIn("sha256sums", path.read_text(encoding="utf-8"))

    def test_a_version_removed_during_the_fetch_is_not_put_back(self):
        path = self.manifest('-- @envy version "0.1.5"\n')
        mirror = self.saving_mirror(path, '-- @envy version "0.1.5"\n', "")

        run = self.use(path, "--mirror", mirror)

        self.assertNotEqual(0, run.returncode)
        self.assertNotIn("@envy version", path.read_text(encoding="utf-8"))

    def test_a_mirror_changed_during_the_fetch_gets_no_pin_from_the_old_one(self):
        header = f'-- @envy version "0.1.5"\n-- @envy sha256sums "{_STALE_PIN}"\n'
        path = self.manifest(header + '-- @envy mirror "@old"\n')
        old = self.saving_mirror(path, "/moved-from", "/moved-to")
        path.write_text(path.read_text(encoding="utf-8").replace("@old", f"{old}/moved-from"),
                        encoding="utf-8")

        run = self.use(path)

        self.assertNotEqual(0, run.returncode)
        self.assertIn("'@envy mirror' changed", run.stderr)
        self.assertIn(header, path.read_text(encoding="utf-8"))

    def test_subproject_edits_the_nearest_manifest(self):
        root = self.manifest('-- @envy version "0.1.5"\n-- @envy root "true"\n')
        nested = self.manifest(
            '-- @envy version "0.1.5"\n-- @envy root "false"\n',
            directory=self.work / "sub",
        )
        root_before = root.read_bytes()

        run = self.run_envy(
            "use",
            "0.1.6",
            "--subproject",
            "--mirror",
            self.mirror_url,
            cwd=nested.parent,
        )

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn('"0.1.6"', nested.read_text(encoding="utf-8"))
        self.assertEqual(root_before, root.read_bytes())

    # -- the failure paths, which must not touch the file -------------------

    def test_unpublished_version_fails_and_leaves_the_manifest_alone(self):
        # Why the fetch happens even with no pin to write: an unpublished version has to fail
        # here, not on the next person's bootstrap.
        path = self.manifest('-- @envy version "0.1.5"\n')
        before = path.read_bytes()

        run = self.run_envy(
            "use", "9.9.9", "--manifest", path, "--mirror", self.mirror_url
        )

        self.assertNotEqual(0, run.returncode)
        self.assertEqual(before, path.read_bytes())
        self.assertIn("9.9.9", run.stderr)

    def test_a_page_in_place_of_the_sums_changes_nothing(self):
        """A captive portal answers any URL with 200: no release was found, and a pin of
        the login page would refuse every later bootstrap."""
        (self.mirror / "v0.1.6" / "SHA256SUMS").write_text("<html>please log in</html>")
        path = self.manifest('-- @envy version "0.1.5"\n')
        before = path.read_bytes()

        for extra in ((), ("--pin-sums",)):
            with self.subTest(extra=extra):
                run = self.use(path, "--mirror", self.mirror_url, *extra)

                self.assertNotEqual(0, run.returncode)
                self.assertEqual(before, path.read_bytes())
                self.assertIn(f"{self.mirror_url}/v0.1.6/SHA256SUMS", run.stderr)

    def test_missing_version_directive_is_fatal(self):
        path = self.manifest('-- @envy bin "tools"\n')
        before = path.read_bytes()

        run = self.use(path, "--mirror", self.mirror_url)

        self.assertNotEqual(0, run.returncode)
        self.assertEqual(before, path.read_bytes())
        self.assertIn("floats to the latest release", run.stderr)

    def test_force_skips_the_fetch(self):
        path = self.manifest('-- @envy version "0.1.5"\n')

        run = self.use(path, "--mirror", _UNREACHABLE, "--force")

        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn('"0.1.6"', path.read_text(encoding="utf-8"))

    def test_force_refuses_to_leave_a_pin_stale(self):
        # A pin comes only from the sums file, so --force here would have to invent a value or
        # silently unpin. It errors instead.
        path = self.manifest(
            f'-- @envy version "0.1.5"\n-- @envy sha256sums "{_STALE_PIN}"\n'
        )
        before = path.read_bytes()

        run = self.use(path, "--mirror", _UNREACHABLE, "--force")

        self.assertNotEqual(0, run.returncode)
        self.assertEqual(before, path.read_bytes())
        self.assertIn("--no-pin-sums", run.stderr)

    def test_invalid_version_is_rejected_before_the_network(self):
        path = self.manifest('-- @envy version "0.1.5"\n')
        before = path.read_bytes()

        run = self.run_envy(
            "use", "../escape", "--manifest", path, "--mirror", self.mirror_url
        )

        self.assertNotEqual(0, run.returncode)
        self.assertEqual(before, path.read_bytes())


if __name__ == "__main__":
    unittest.main()
