"""`bundle = true`: a bundled spec names a sibling spec from its own bundle.

The sibling resolves through the bundle package the declaring spec already depends on,
so a git-sourced bundle needs no restated `source` or `ref`.
"""

from .env import EnvyTestCase

BUNDLE_ID = "test.js@r0"

USER_MANAGED_TAIL = """USER_MANAGED = true
SETUP = { main = {
  CHECK = function(pkg_dir, options) return true end,
  INSTALL = function(pkg_dir, options) end,
} }
"""


def spec(identity: str, body: str) -> str:
    return f'IDENTITY = "{identity}"\n{body}\n{USER_MANAGED_TAIL}'


def provider(identity: str, product: str, body: str = "") -> str:
    return spec(identity, f'PRODUCTS = {{ {product} = "{identity}" }}\n{body}')


def consumer(identity: str, dependency: str) -> str:
    return spec(identity, f"DEPENDENCIES = {{ {dependency} }}")


def spec_file(identity: str) -> str:
    return f"specs/{identity.split('.')[1].split('@')[0]}.lua"


def weak_node(fallback: str) -> str:
    return f'{{ product = "node", weak = {{ spec = "test.node@r0", {fallback} }} }}'


# A bundle validates each spec's IDENTITY, never its DEPENDENCIES, so a consumer that
# names its sibling wrongly fails only when installed.
SPECS = {
    "test.node@r0": provider(  # spawned as a fallback, it falls back to libuv in turn
        "test.node@r0",
        "node",
        "DEPENDENCIES = {\n"
        '  { product = "uv", weak = { spec = "test.libuv@r0", bundle = true } },\n'
        "}",
    ),
    "test.libuv@r0": provider("test.libuv@r0", "uv"),
    "test.yarn@r0": consumer(
        "test.yarn@r0", weak_node('bundle = true, options = { version = "24" }')
    ),
    "test.npm@r0": consumer(
        "test.npm@r0", '{ spec = "test.node@r0", bundle = true, product = "node" }'
    ),
    "test.named@r0": consumer("test.named@r0", weak_node('bundle = "js"')),
    "test.late@r0": consumer(
        "test.late@r0", weak_node('bundle = true, needed_by = "build"')
    ),
    "test.badopts@r0": consumer(
        "test.badopts@r0", weak_node('bundle = true, options = "24"')
    ),
    "test.badid@r0": consumer(
        "test.badid@r0",
        '{ product = "node", weak = { spec = "node", bundle = true } }',
    ),
    "test.off@r0": consumer("test.off@r0", '{ spec = "test.node@r0", bundle = false }'),
}


class TestBundleSibling(EnvyTestCase):
    def setUp(self):
        super().setUp()
        files = {spec_file(i): body for i, body in SPECS.items()}
        entries = "".join(f'  ["{i}"] = "{spec_file(i)}",\n' for i in SPECS)
        files["envy-bundle.lua"] = f'BUNDLE = "{BUNDLE_ID}"\nSPECS = {{\n{entries}}}\n'
        self.repo = self.make_git_repo(files, "jsbundle")

    def local_entry(self, identity: str, path) -> str:
        return f'  {{ spec = "{identity}", source = "{self.lua_path(path)}" }},'

    def manifest(self, packages: str):
        return self.write_manifest(
            f"""BUNDLES = {{ js = {{ identity = "{BUNDLE_ID}",
                      source = "{self.lua_path(self.repo)}", ref = "main" }} }}
PACKAGES = {{
{packages}
}}
"""
        )

    def install_bundled(self, identity: str):
        entry = f'  {{ spec = "{identity}", bundle = "js" }},'
        return self.install(self.manifest(entry))

    def resolved(self, run, consumer_id: str, product: str):
        [event] = [
            e
            for e in run.events("product_resolved", spec=consumer_id)
            if e.raw["product"] == product
        ]
        return event.raw["provider"], event.raw["via"]

    def test_weak_fallback_spawns_the_sibling(self):
        run = self.install_bundled("test.yarn@r0")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            ("test.node@r0", "fallback"), self.resolved(run, "test.yarn@r0", "node")
        )
        self.assertEqual(
            ['test.node@r0{["version"]="24"}'],
            [e.raw["key"] for e in run.events("spec_registered", spec="test.node@r0")],
        )
        self.assertEqual(
            ("test.libuv@r0", "fallback"), self.resolved(run, "test.node@r0", "uv")
        )

    def test_graph_provider_wins_over_the_sibling(self):
        local_node = self.write_spec("node.lua", provider("local.node@r0", "node"))
        run = self.install(
            self.manifest(
                self.local_entry("local.node@r0", local_node)
                + '\n  { spec = "test.yarn@r0", bundle = "js" },'
            )
        )
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(
            ("local.node@r0", "registry"), self.resolved(run, "test.yarn@r0", "node")
        )
        self.assertNotIn("test.node@r0", run.outcomes())

    def test_strong_sibling_dependency(self):
        run = self.install_bundled("test.npm@r0")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertIn("test.node@r0", run.outcomes())

    def test_bundled_spec_rejects_a_bad_sibling_entry(self):
        for identity, error in (
            ("test.named@r0", "weak fallback 'bundle' field must be true"),
            ("test.late@r0", "weak fallback must not specify 'needed_by'"),
            ("test.badopts@r0", "weak fallback 'options' field must be table"),
            ("test.badid@r0", "Invalid spec identity format: node"),
            ("test.off@r0", "Dependency 'bundle' field must be true, string or table"),
        ):
            with self.subTest(identity):
                run = self.install_bundled(identity)
                self.assertNotEqual(0, run.returncode)
                self.assertIn(error, run.stderr)

    def test_unbundled_spec_rejects_bundle_true(self):
        for name, dependency in (
            ("strong", '{ spec = "test.node@r0", bundle = true }'),
            ("weak", weak_node("bundle = true")),
        ):
            with self.subTest(name):
                path = self.write_spec(
                    f"{name}.lua", consumer("local.app@r0", dependency)
                )
                entry = self.local_entry("local.app@r0", path)
                run = self.install(self.manifest(entry))
                self.assertNotEqual(0, run.returncode)
                self.assertIn(
                    "'bundle = true' requires a spec loaded from a bundle", run.stderr
                )
