"""A malformed declaration is an error, never a quiet no-op.

A nil hole in a list, a misspelled platform and a key nothing reads each used to drop what
the author wrote -- an uninstalled package, a SETUP pair that never ran, a product with no
script -- while envy exited 0.
"""

import sys
import unittest

from .env import EnvyTestCase

HOST = {"win32": "windows", "darwin": "darwin"}.get(sys.platform, "linux")

USER_MANAGED_TAIL = """
USER_MANAGED = true
SETUP = { main = { CHECK = function() return true end, INSTALL = function() end } }
"""


class DeclarationCase(EnvyTestCase):
    def spec(self, identity: str, body: str) -> str:
        """Write the spec `identity` names; returns a PACKAGES or DEPENDENCIES entry."""
        path = self.write_spec(
            f"{identity.split('.')[1].split('@')[0]}.lua", f'IDENTITY = "{identity}"\n{body}'
        )
        return f'{{ spec = "{identity}", source = "{self.lua_path(path)}" }}'

    def host(self, identity: str, body: str = "") -> str:
        return self.spec(identity, body + USER_MANAGED_TAIL)

    def install_entry(self, entry: str, prelude: str = ""):
        return self.install(self.write_manifest(f"{prelude}PACKAGES = {{ {entry} }}\n"))

    def refuses(self, entry: str, *needles: str, prelude: str = ""):
        run = self.install_entry(entry, prelude)
        self.assertNotEqual(0, run.returncode, f"accepted: {run.stdout}{run.stderr}")
        for needle in needles:
            self.assertIn(needle, run.stderr)

    def accepts(self, entry: str, prelude: str = ""):
        run = self.install_entry(entry, prelude)
        self.assertEqual(0, run.returncode, run.stderr)
        return run


class TestListHoles(DeclarationCase):
    """`#` may stop at any hole, so entries past one were dropped or not by luck."""

    def test_dependencies(self):
        a, c = self.host("local.a@v1"), self.host("local.c@v1")
        self.refuses(
            self.host("local.top@v1", f"DEPENDENCIES = {{ {a}, nil, {c}, nil, nil }}"),
            "local.top@v1",
            "DEPENDENCIES must not have holes: [2] is nil",
        )

    def test_a_trailing_nil_is_no_hole(self):
        a, c = self.host("local.a@v1"), self.host("local.c@v1")
        run = self.accepts(
            self.host("local.top@v1", f"DEPENDENCIES = {{ {a}, {c}, nil, nil }}")
        )
        self.assertIn("local.c@v1", run.outcomes())

    def test_fetch(self):
        for name in ("one", "three"):
            (self.work / name).write_text(name, encoding="utf-8")
        one, three = (self.lua_path(self.work / n) for n in ("one", "three"))
        for form in (
            f'{{ "{one}", nil, "{three}", nil, nil }}',
            f'{{ {{ source = "{one}" }}, nil, {{ source = "{three}" }}, nil, nil }}',
        ):
            for fetch in (form, f"function() return {form} end"):
                with self.subTest(fetch=fetch):
                    self.refuses(
                        self.spec(
                            "local.f@v1", f"FETCH = {fetch}\nINSTALL = function() end\n"
                        ),
                        "local.f@v1",
                        "FETCH must not have holes: [2] is nil",
                    )

    def test_vendor_selectors_and_setup_selection(self):
        self.refuses(
            self.spec(
                "local.v@v1",
                'FETCH = function() end\nVENDOR = { "a/**", nil, "b/**", nil, nil }\n',
            ),
            "VENDOR must not have holes: [2] is nil",
        )
        a = self.host("local.a@v1").replace(
            " }", ', setup = { "main", nil, "main", nil, nil } }'
        )
        self.refuses(
            self.host("local.top@v1", f"DEPENDENCIES = {{ {a} }}"),
            "setup must not have holes: [2] is nil",
        )

    def test_fetch_prerequisites(self):
        a, c = self.host("local.a@v1"), self.host("local.c@v1")
        source = (
            f"source = {{ dependencies = {{ {a}, nil, {c}, nil, nil }},"
            " fetch = function() end }"
        )
        for entry in (
            f'{{ spec = "local.x@v1", {source} }}',
            f'{{ bundle = "local.x@v1", {source} }}',
        ):
            with self.subTest(entry=entry):
                self.refuses(
                    self.host("local.top@v1", f"DEPENDENCIES = {{ {entry} }}"),
                    "source.dependencies must not have holes: [2] is nil",
                )
        self.refuses(
            '{ spec = "local.m@v1", bundle = "b" }',
            "source.dependencies must not have holes: [2] is nil",
            prelude=f'BUNDLES = {{ b = {{ identity = "local.x@v1", {source} }} }}\n',
        )


class TestPlatformNames(DeclarationCase):
    def test_spec_platforms(self):
        self.refuses(
            self.host("local.a@v1", 'PLATFORMS = { "macos" }'),
            "local.a@v1",
            "PLATFORMS: unknown platform 'macos'",
        )

    def test_setup_pair_platforms(self):
        pair = (
            "USER_MANAGED = true\nSETUP = { udev = { CHECK = function() return false end,"
            ' INSTALL = function() end, PLATFORMS = { "%s" } } }\n'
        )
        entry = self.spec("local.a@v1", pair % HOST).replace(" }", ', setup = { "udev" } }')
        self.accepts(entry)
        self.spec("local.a@v1", pair % HOST.capitalize())
        self.refuses(
            entry, "udev", f"unknown platform '{HOST.capitalize()}'", "local.a@v1"
        )


class TestProductEntries(DeclarationCase):
    def test_a_field_nothing_reads_is_refused(self):
        for fields, why in (
            ('platforms = { "macos" }', "unknown platform 'macos'"),
            ('platform = { "linux" }', "unknown key 'platform'"),
            ("scirpt = false", "unknown key 'scirpt'"),
            ('script = "no"', "script must be a boolean"),
        ):
            with self.subTest(fields=fields):
                self.refuses(
                    self.host(
                        "local.p@v1",
                        f'PRODUCTS = {{ tool = {{ value = "/bin/x", {fields} }} }}',
                    ),
                    "'tool'",
                    "local.p@v1",
                    why,
                )

    def test_options_are_validated_before_products_reads_them(self):
        self.refuses(
            self.host(
                "local.o@v1",
                "OPTIONS = { version = { required = true } }\n"
                'PRODUCTS = function(o) return { tool = "bin-" .. o.version } end',
            ),
            "option 'version' is required for local.o@v1",
        )


class TestLocalSpecRule(DeclarationCase):
    """A non-local spec may not depend on a local one, whichever field names it."""

    REFUSAL = "non-local spec 'acme.top@v1' cannot depend on local spec 'local.dep@v1'"

    def test_every_way_to_name_the_dependency(self):
        dep = self.host("local.dep@v1", 'PRODUCTS = { foo = "/bin/foo" }')
        source = f"source = {{ dependencies = {{ {dep} }}, fetch = function() end }}"
        for entry in (
            dep,
            f'{{ product = "foo", weak = {dep} }}',
            f'{{ spec = "acme.x@v1", {source} }}',
            f'{{ bundle = "acme.b@v1", {source} }}',
            f'{{ spec = "acme.x@v1", bundle = {{ identity = "acme.b@v1", {source} }} }}',
        ):
            with self.subTest(entry=entry):
                self.refuses(
                    self.host("acme.top@v1", f"DEPENDENCIES = {{ {entry} }}"), self.REFUSAL
                )

    def test_a_local_bundle_may_hold_non_local_specs(self):
        """Only what a spec declares counts: not the bundle it came from."""
        bundle = self.make_temp_dir("bundle")
        (bundle / "envy-bundle.lua").write_text(
            'BUNDLE = "local.b@v1"\n'
            'SPECS = { ["acme.x@v1"] = "x.lua", ["acme.y@v1"] = "y.lua" }\n',
            encoding="utf-8",
        )
        (bundle / "x.lua").write_text(
            'IDENTITY = "acme.x@v1"\n'
            'DEPENDENCIES = { { spec = "acme.y@v1", bundle = true } }\n' + USER_MANAGED_TAIL,
            encoding="utf-8",
        )
        (bundle / "y.lua").write_text(
            'IDENTITY = "acme.y@v1"\n' + USER_MANAGED_TAIL, encoding="utf-8"
        )
        self.accepts(
            '{ spec = "acme.x@v1", bundle = "b" }',
            prelude='BUNDLES = { b = { identity = "local.b@v1", '
            f'source = "{self.lua_path(bundle)}" }} }}\n',
        )


if __name__ == "__main__":
    unittest.main()
