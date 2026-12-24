"""Functional tests for weak dependency resolution."""

from pathlib import Path
import unittest

from . import test_config
from .env import EnvyTestCase
from .trace_parser import TraceParser


class TestEngineWeakDependencies(EnvyTestCase):
    """Weak dependency resolution scenarios."""

    def setUp(self):
        super().setUp()
        self.specs_dir = self.make_temp_dir("specs_dir")

    def write_spec(self, name: str, content: str) -> None:
        """Write a spec file to the temp specs directory."""
        (self.specs_dir / name).write_text(content, encoding="utf-8")

    def run_engine(self, identity, spec_name):
        """Install the spec via a generated manifest; the trace records what resolved."""
        manifest = test_config.write_spec_manifest(
            self.specs_dir, [(identity, self.specs_dir / spec_name)]
        )
        self.trace_file = self.cache_root / "trace.jsonl"
        return test_config.run(
            [
                str(self.envy),
                f"--cache-root={self.cache_root}",
                f"--trace=file:{self.trace_file}",
                "install",
                "--manifest",
                str(manifest),
            ],
            capture_output=True,
            text=True,
        )

    def registered(self):
        """The package set the engine resolved, per spec_registered trace events."""
        return TraceParser(self.trace_file).registered_specs()

    def test_weak_fallback_used_when_no_match(self):
        # Weak dependency with fallback when the target is absent
        weak_consumer_fallback = """-- Weak dependency with fallback when the target is absent
IDENTITY = "local.weak_consumer_fallback@v1"
DEPENDENCIES = {
  { spec = "local.missing_dep", weak = { spec = "local.weak_fallback@v1", source = "weak_fallback.lua" } },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_consumer_fallback.lua", weak_consumer_fallback)

        # Fallback spec used when no provider is found
        weak_fallback = """-- Fallback spec used when no provider is found
IDENTITY = "local.weak_fallback@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_fallback.lua", weak_fallback)

        result = self.run_engine(
            "local.weak_consumer_fallback@v1",
            "weak_consumer_fallback.lua",
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        output = self.registered()
        self.assertIn("local.weak_consumer_fallback@v1", output)
        self.assertIn("local.weak_fallback@v1", output)

    def test_weak_prefers_existing_match(self):
        # Weak dependency with a present strong match and unused fallback
        weak_consumer_existing = """-- Weak dependency with a present strong match and unused fallback
IDENTITY = "local.weak_consumer_existing@v1"
DEPENDENCIES = {
  { spec = "local.existing_dep@v1", source = "weak_existing_dep.lua" },
  { spec = "local.existing_dep", weak = { spec = "local.unused_fallback@v1", source = "weak_unused_fallback.lua" } },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_consumer_existing.lua", weak_consumer_existing)

        # Strong dependency that should satisfy weak queries
        weak_existing_dep = """-- Strong dependency that should satisfy weak queries
IDENTITY = "local.existing_dep@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_existing_dep.lua", weak_existing_dep)

        # Fallback that should be ignored when a strong match exists
        weak_unused_fallback = """-- Fallback that should be ignored when a strong match exists
IDENTITY = "local.unused_fallback@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_unused_fallback.lua", weak_unused_fallback)

        result = self.run_engine(
            "local.weak_consumer_existing@v1",
            "weak_consumer_existing.lua",
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        output = self.registered()
        self.assertIn("local.existing_dep@v1", output)
        self.assertNotIn("local.unused_fallback@v1", output)

    def test_reference_only_resolves_to_existing_recipe(self):
        # Reference-only dependency that is satisfied by an existing provider
        weak_consumer_ref_only = """-- Reference-only dependency that is satisfied by an existing provider
IDENTITY = "local.weak_consumer_ref_only@v1"
DEPENDENCIES = {
  { spec = "local.weak_provider@v1", source = "weak_provider.lua" },
  { spec = "local.weak_provider" },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_consumer_ref_only.lua", weak_consumer_ref_only)

        # Provides a concrete spec for weak/reference consumers
        weak_provider = """-- Provides a concrete spec for weak/reference consumers
IDENTITY = "local.weak_provider@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_provider.lua", weak_provider)

        result = self.run_engine(
            "local.weak_consumer_ref_only@v1",
            "weak_consumer_ref_only.lua",
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        output = self.registered()
        self.assertIn("local.weak_provider@v1", output)

    def test_ambiguity_reports_all_candidates(self):
        # Reference-only dependency that matches multiple strong candidates
        weak_consumer_ambiguous = """-- Reference-only dependency that matches multiple strong candidates
IDENTITY = "local.weak_consumer_ambiguous@v1"
DEPENDENCIES = {
  { spec = "local.dupe@v1", source = "weak_dupe_v1.lua" },
  { spec = "local.dupe@v2", source = "weak_dupe_v2.lua" },
  { spec = "local.dupe" },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_consumer_ambiguous.lua", weak_consumer_ambiguous)

        # First candidate for ambiguity tests
        weak_dupe_v1 = """-- First candidate for ambiguity tests
IDENTITY = "local.dupe@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_dupe_v1.lua", weak_dupe_v1)

        # Second candidate for ambiguity tests
        weak_dupe_v2 = """-- Second candidate for ambiguity tests
IDENTITY = "local.dupe@v2"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_dupe_v2.lua", weak_dupe_v2)

        result = self.run_engine(
            "local.weak_consumer_ambiguous@v1",
            "weak_consumer_ambiguous.lua",
        )
        self.assertNotEqual(result.returncode, 0, "Ambiguity should fail resolution")
        self.assertIn("ambiguous", result.stderr.lower())
        self.assertIn("local.dupe@v1", result.stderr)
        self.assertIn("local.dupe@v2", result.stderr)

    def test_missing_reference_reports_progress_error(self):
        # Reference-only dependency with no provider anywhere in the graph
        weak_missing_ref = """-- Reference-only dependency with no provider anywhere in the graph
IDENTITY = "local.weak_missing_ref@v1"
DEPENDENCIES = {
  { spec = "local.never_provided" },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_missing_ref.lua", weak_missing_ref)

        result = self.run_engine(
            "local.weak_missing_ref@v1",
            "weak_missing_ref.lua",
        )
        self.assertNotEqual(result.returncode, 0, "Missing reference should fail")
        self.assertIn("never_provided", result.stderr)
        self.assertIn("no progress", result.stderr.lower())

    def test_cascading_weak_resolution(self):
        # Weak reference whose fallback introduces another weak reference (multi-iteration)
        weak_chain_root = """-- Weak reference whose fallback introduces another weak reference (multi-iteration)
IDENTITY = "local.weak_chain_root@v1"
DEPENDENCIES = {
  { spec = "local.chain_missing", weak = { spec = "local.chain_b@v1", source = "weak_chain_b.lua" } },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_chain_root.lua", weak_chain_root)

        # Fallback that itself carries a weak reference
        weak_chain_b = """-- Fallback that itself carries a weak reference
IDENTITY = "local.chain_b@v1"
DEPENDENCIES = {
  { spec = "local.chain_c", weak = { spec = "local.chain_c@v1", source = "weak_chain_c.lua" } },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_chain_b.lua", weak_chain_b)

        # Terminal dependency for the weak chain
        weak_chain_c = """-- Terminal dependency for the weak chain
IDENTITY = "local.chain_c@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_chain_c.lua", weak_chain_c)

        result = self.run_engine(
            "local.weak_chain_root@v1",
            "weak_chain_root.lua",
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        output = self.registered()
        self.assertIn("local.chain_b@v1", output)
        self.assertIn("local.chain_c@v1", output)

    def test_progress_with_flat_unresolved_count(self):
        # Two weak fallbacks that each introduce new weak references; unresolved count stays flat
        weak_progress_flat_root = """-- Two weak fallbacks that each introduce new weak references; unresolved count stays flat
IDENTITY = "local.weak_progress_flat_root@v1"
DEPENDENCIES = {
  { spec = "local.branch_one", weak = { spec = "local.branch_one@v1", source = "weak_branch_one.lua" } },
  { spec = "local.branch_two", weak = { spec = "local.branch_two@v1", source = "weak_branch_two.lua" } },
  { spec = "local.shared" },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_progress_flat_root.lua", weak_progress_flat_root)

        # Fallback that creates a shared dependency
        weak_branch_one = """-- Fallback that creates a shared dependency
IDENTITY = "local.branch_one@v1"
DEPENDENCIES = {
  { spec = "local.shared", weak = { spec = "local.shared@v1", source = "weak_shared.lua" } },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_branch_one.lua", weak_branch_one)

        # Second fallback that depends on the same shared target
        weak_branch_two = """-- Second fallback that depends on the same shared target
IDENTITY = "local.branch_two@v1"
DEPENDENCIES = {
  { spec = "local.shared", weak = { spec = "local.shared@v1", source = "weak_shared.lua" } },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_branch_two.lua", weak_branch_two)

        # Shared dependency produced by fallbacks
        weak_shared = """-- Shared dependency produced by fallbacks
IDENTITY = "local.shared@v1"
DEPENDENCIES = {}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install: no cache artifacts
    end,
  },
}

"""
        self.write_spec("weak_shared.lua", weak_shared)

        result = self.run_engine(
            "local.weak_progress_flat_root@v1",
            "weak_progress_flat_root.lua",
        )
        self.assertEqual(result.returncode, 0, f"stderr: {result.stderr}")

        output = self.registered()
        self.assertIn("local.branch_one@v1", output)
        self.assertIn("local.branch_two@v1", output)
        self.assertIn("local.shared@v1", output)

    def test_nested_weak_fetch_dep_rejected_even_when_helper_exists(self):
        """A weak source.dependencies entry is refused even if a provider is present.

        The tempting reading is that rejection is only needed when nothing could
        satisfy the entry. It is not: satisfaction happens in
        resolve_weak_references(), which runs only once every spec_fetch has
        completed -- including that of the consumer whose fetch function is waiting on
        this entry. So an available provider changes nothing about the ordering, and
        accepting the entry would mean running the fetch function without it. Measured
        before this was enforced: the fetch function ran at seq <=11 while the entry's
        provider had not started its spec_fetch until seq 14.

        Rejection is therefore unconditional, which is what this pins. Both the
        reference-only and `weak = { ... }` forms are covered in
        test_fetch_closure_weak_refs.py.
        """
        root = """IDENTITY = "local.weak_custom_fetch_root_with_helper@v1"

DEPENDENCIES = {
  { spec = "local.helper@v1", source = "weak_helper_strong.lua" },
  {
    spec = "local.custom_fetch_dep@v1",
    source = {
      dependencies = {
        { spec = "local.helper", weak = { spec = "local.helper.fallback@v1", source = "weak_helper_fallback.lua" } },
      },
      fetch = function(tmp_dir, options)
        local f = io.open(tmp_dir .. "/spec.lua", "w")
        f:write('IDENTITY = "local.custom_fetch_dep@v1"\\nUSER_MANAGED = true\\n' ..
                'SETUP = { main = { CHECK = function() return true end, INSTALL = function() end } }\\n')
        f:close()
        envy.commit_fetch("spec.lua")
      end,
    },
  },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options) return true end,
    INSTALL = function(pkg_dir, options) end,
  },
}
"""
        helper = """IDENTITY = "local.helper@v1"
USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options) return true end,
    INSTALL = function(pkg_dir, options) end,
  },
}
"""
        self.write_spec("weak_custom_fetch_root_with_helper.lua", root)
        self.write_spec("weak_helper_strong.lua", helper)
        self.write_spec(
            "weak_helper_fallback.lua", helper.replace("local.helper@v1", "local.helper.fallback@v1")
        )

        result = self.run_engine(
            "local.weak_custom_fetch_root_with_helper@v1",
            "weak_custom_fetch_root_with_helper.lua",
        )

        self.assertNotEqual(result.returncode, 0, f"expected rejection\n{result.stderr}")
        self.assertIn("must be a strong reference", result.stderr)

    def test_weak_resolution_detects_cycles(self):
        """Weak reference resolution must detect cycles introduced after resolution."""
        # Root spec that loads both A and B before weak resolution
        weak_cycle_root = """-- Root spec that loads both A and B before weak resolution
IDENTITY = "local.weak_cycle_root@v1"
DEPENDENCIES = {
  { spec = "local.weak_cycle_a@v1", source = "weak_cycle_a.lua" },
  { spec = "local.foo@v1", source = "weak_cycle_b.lua" },
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install
    end,
  },
}

"""
        self.write_spec("weak_cycle_root.lua", weak_cycle_root)

        # Spec A with weak reference that creates cycle after resolution
        weak_cycle_a = """-- Spec A with weak reference that creates cycle after resolution
IDENTITY = "local.weak_cycle_a@v1"
DEPENDENCIES = {
  { spec = "foo" },  -- Weak ref-only, will match weak_cycle_b
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install
    end,
  },
}

"""
        self.write_spec("weak_cycle_a.lua", weak_cycle_a)

        # Spec B (matches "foo" query) that depends on A, creating cycle
        weak_cycle_b = """-- Spec B (matches "foo" query) that depends on A, creating cycle
IDENTITY = "local.foo@v1"
DEPENDENCIES = {
  { spec = "local.weak_cycle_a@v1", source = "weak_cycle_a.lua" }
}

USER_MANAGED = true
SETUP = {
  main = {
    CHECK = function(pkg_dir, options)
      return false
    end,
    INSTALL = function(pkg_dir, options)
      -- Programmatic install
    end,
  },
}

"""
        self.write_spec("weak_cycle_b.lua", weak_cycle_b)

        result = self.run_engine(
            "local.weak_cycle_root@v1",
            "weak_cycle_root.lua",
        )
        self.assertNotEqual(result.returncode, 0, "Expected cycle to cause failure")
        self.assertIn("cycle", result.stderr.lower())
        self.assertIn("local.weak_cycle_a@v1", result.stderr)
        self.assertIn("local.foo@v1", result.stderr)


class TestWeakResolutionIsAFunctionOfTheGraph(EnvyTestCase):
    """What a weak reference resolves to never depends on which spec loaded first."""

    envy_watchdog_timeout = 60

    def spec(self, name: str, body: str = "", rev: str = "v1") -> None:
        self.write_spec(
            f"{name}-{rev}.lua",
            f'IDENTITY = "local.{name}@{rev}"\n{body}\nUSER_MANAGED = true\n'
            "SETUP = { main = { CHECK = function() return true end,"
            " INSTALL = function() end } }\n",
        )

    @staticmethod
    def entry(name: str, rev: str = "v1") -> str:
        return f'{{ spec = "local.{name}@{rev}", source = "{name}-{rev}.lua" }}'

    def manifest(self, *names: str) -> Path:
        return self.write_manifest(
            "PACKAGES = { " + ", ".join(self.entry(n) for n in names) + " }\n"
        )

    def test_fallback_options_do_not_depend_on_load_order(self):
        """Consumers behind differently slow roots share the fallback of the first by name."""
        variants = "dbca"
        self.spec("tool")
        for v in variants:
            fallback = self.entry("tool")[:-2] + f', options = {{ v = "{v}" }} }}'
            self.spec(
                f"use_{v}",
                f'DEPENDENCIES = {{ {{ spec = "local.tool", weak = {fallback} }} }}',
            )
            self.spec(
                f"root_{v}",
                f'local t0 = os.clock()\nwhile os.getenv("SLOW") == "{v}" and'
                " os.clock() - t0 < 0.15 do end\n"
                f"DEPENDENCIES = {{ {self.entry('use_' + v)} }}",
            )
        m = self.manifest(*(f"root_{v}" for v in variants))
        for slow in variants:
            run = self.install(m, "--sync-only", env=dict(test_config.get_test_env(), SLOW=slow))
            self.assertEqual(0, run.returncode, run.stderr)
            keys = [e.raw["key"] for e in run.events("spec_registered", "local.tool@v1")]
            self.assertEqual(['local.tool@v1{["v"]="a"}'], keys, f"slow={slow}")

    def test_consumers_of_a_missing_package_share_the_first_fallback(self):
        """A later reference sees the fallback an earlier one just added, whatever its
        options, source or revision; a second copy would clash over `node`."""
        for rev in ("v1", "v2"):
            self.spec("node", 'PRODUCTS = { node = "/bin/sh" }', rev=rev)
        (self.work / "copy.lua").write_text((self.work / "node-v1.lua").read_text())
        fallback = self.entry("node")
        for name, query, fallbacks in (
            ("options", "local.node@v1",
             [fallback[:-2] + f', options = {{ v = "{v}" }} }}' for v in "ab"]),
            ("source", "local.node@v1", [fallback, fallback.replace("node-v1", "copy")]),
            ("revision", "local.node", [fallback, self.entry("node", "v2")]),
        ):
            with self.subTest(differs=name):
                for user, fb in zip(("yarn", "npm"), fallbacks):
                    self.spec(
                        user, f'DEPENDENCIES = {{ {{ spec = "{query}", weak = {fb} }} }}')
                self.spec("plain", 'DEPENDENCIES = { { spec = "local.node" } }')
                m = self.manifest("yarn", "npm", "plain")
                for cmd in (["--sync-only"], []):
                    run = self.install(m, *cmd)
                    self.assertEqual(0, run.returncode, run.stderr)
                    keys = {e.raw["key"] for rev in ("v1", "v2")
                            for e in run.events("spec_registered", f"local.node@{rev}")}
                    self.assertEqual(1, len(keys), keys)

    def test_by_name_and_by_product_share_one_fallback(self):
        """A fallback answers a name at once, a product only when loaded: neither
        consumer's key nor its row makes a second copy."""
        self.spec("node", 'PRODUCTS = { node = "/bin/sh" }')
        weak = lambda v: self.entry("node")[:-2] + f', options = {{ v = "{v}" }} }}'
        for by_name, by_product in (("lint", "yarn"), ("yarn", "lint")):
            self.spec(
                by_name,
                f'DEPENDENCIES = {{ {{ spec = "local.node", weak = {weak("name")} }} }}',
            )
            self.spec(
                by_product,
                f'DEPENDENCIES = {{ {{ product = "node", weak = {weak("product")} }} }}',
            )
            for rows in ((by_name, by_product), (by_product, by_name)):
                with self.subTest(by_name=by_name, rows=rows):
                    run = self.install(self.manifest(*rows))
                    self.assertEqual(0, run.returncode, run.stderr)
                    keys = [e.raw["key"]
                            for e in run.events("spec_registered", "local.node@v1")]
                    first = "name" if by_name < by_product else "product"
                    self.assertEqual([f'local.node@v1{{["v"]="{first}"}}'], keys)

    def test_products_that_depend_on_options_each_get_their_variant(self):
        """`local.x` makes the product its option names, so one variant does not answer for
        another, and the reference by name takes the first, whichever row or key it has."""
        self.spec("x", "PRODUCTS = function(o) return { [o.c] = '/bin/sh' } end")
        weak = lambda c: self.entry("x")[:-2] + f', options = {{ c = "{c}" }} }}'
        for by_name in ("a", "z"):
            self.spec(by_name, f'DEPENDENCIES = {{ {{ spec = "local.x", weak = {weak("n")} }} }}')
            for user, c in (("b", "p"), ("c", "q")):
                self.spec(user, f'DEPENDENCIES = {{ {{ product = "{c}", weak = {weak(c)} }} }}')
            for rows in ((by_name, "b", "c"), ("c", "b", by_name)):
                with self.subTest(rows=rows):
                    run = self.install(self.manifest(*rows))
                    self.assertEqual(0, run.returncode, run.stderr)

    def test_a_reference_found_late_sees_every_variant_started_before_it(self):
        """`lib`, brought in by a fallback, wants what a variant of `chain` provides: that one
        has loaded by then, though the first variant's products had to be known first."""
        self.spec("chain", "PRODUCTS = function(o) return o.with == 'gcc' and"
                           " { gcc = '/bin/sh' } or { gdb = '/bin/sh', dump = '/bin/sh' } end")
        self.spec("binutils", "PRODUCTS = { dump = '/bin/sh' }")
        self.spec("lib", f'DEPENDENCIES = {{ {{ product = "dump", weak = {self.entry("binutils")} }} }}')
        self.spec("ninja", f'PRODUCTS = {{ ninja = "/bin/sh" }}\nDEPENDENCIES = {{ {self.entry("lib")} }}')
        chain = lambda w: self.entry("chain")[:-2] + f', options = {{ with = "{w}" }} }}'
        for user, product, weak in (("app", "gcc", chain("gcc")), ("board", "gdb", chain("gdb")),
                                    ("cfg", "ninja", self.entry("ninja"))):
            self.spec(user, f'DEPENDENCIES = {{ {{ product = "{product}", weak = {weak} }} }}')
        for rows in (("app", "board", "cfg"), ("cfg", "board", "app")):
            with self.subTest(rows=rows):
                run = self.install(self.manifest(*rows))
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual([], run.events("spec_registered", "local.binutils@v1"))

    def test_two_products_of_one_missing_spec_share_its_fallback(self):
        """The same product from two variants of one spec: the first variant serves both."""
        self.spec("node", 'PRODUCTS = { node = "/bin/sh", npm = "/bin/sh" }')
        for user, product, v in (("a", "node", "a"), ("b", "npm", "b")):
            fb = self.entry("node")[:-2] + f', options = {{ v = "{v}" }} }}'
            self.spec(user, f'DEPENDENCIES = {{ {{ product = "{product}", weak = {fb} }} }}')
        run = self.install(self.manifest("b", "a"))
        self.assertEqual(0, run.returncode, run.stderr)
        keys = [e.raw["key"] for e in run.events("spec_registered", "local.node@v1")]
        self.assertEqual(['local.node@v1{["v"]="a"}'], keys)

    def test_colliding_variants_of_one_spec_are_told_apart(self):
        self.spec("node", 'PRODUCTS = { node = "/bin/sh" }')
        for user, v in (("yarn", "a"), ("npm", "b")):
            dep = self.entry("node")[:-2] + f', options = {{ v = "{v}" }} }}'
            self.spec(user, f"DEPENDENCIES = {{ {dep} }}")
        run = self.install(self.manifest("yarn", "npm"))
        self.assertNotEqual(0, run.returncode)
        self.assertIn(
            "Product 'node' provided by multiple specs: "
            'local.node@v1{["v"]="a"}, local.node@v1{["v"]="b"}',
            run.stderr,
        )

    def test_conflicting_product_fallbacks_always_collide(self):
        """Whether one fallback registered before the next consumer looked decided it."""
        names = []
        for i in range(8):
            for side in "ab":
                self.spec(f"py_{i}{side}", f'PRODUCTS = {{ p{i} = "/bin/sh" }}')
                names.append(f"use_{i}{side}")
                self.spec(
                    names[-1],
                    f'DEPENDENCIES = {{ {{ product = "p{i}",'
                    f" weak = {self.entry(f'py_{i}{side}')} }} }}",
                )
        m = self.manifest(*names)
        for _ in range(4):
            run = self.install(m, "--sync-only")
            self.assertNotEqual(0, run.returncode)
            for i in range(8):
                self.assertIn(
                    f"Product 'p{i}' provided by multiple specs: "
                    f"local.py_{i}a@v1, local.py_{i}b@v1",
                    run.stderr,
                )

    def test_a_reference_never_matches_its_own_package(self):
        """tool@v2 bootstraps from any other revision; it used to be a self-cycle."""
        self.spec("tool")
        self.spec(
            "tool",
            f'DEPENDENCIES = {{ {{ spec = "local.tool", weak = {self.entry("tool")} }} }}',
            rev="v2",
        )
        m = self.write_manifest(f"PACKAGES = {{ {self.entry('tool', 'v2')} }}\n")
        run = self.install(m)
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual({"local.tool@v1", "local.tool@v2"}, set(run.outcomes()))


class TestWhatAConsumerBuildsAgainst(EnvyTestCase):
    """The provider of a weak or reference-only dependency, read back from the payload."""

    envy_watchdog_timeout = 60
    TOOL = 'BUILD = function(i, s, f, t, o) envy.write(i .. "v", o.v or "none") end\n'

    def setUp(self):
        super().setUp()
        self.spec("tool", self.TOOL)

    def spec(self, name: str, body: str) -> None:
        self.write_spec(f"{name}.lua", f'IDENTITY = "local.{name}@v1"\nFETCH = function() end\n{body}')

    def consumer(self, name: str, dependency: str, more: str = "") -> None:
        self.spec(name, f"DEPENDENCIES = {{ {dependency} }}\n{more}"
                        "BUILD = function(i) envy.copy(envy.package('local.tool') .. '/v', i .. 'saw') end\n")

    @staticmethod
    def entry(name: str, more: str = "") -> str:
        return f'{{ spec = "local.{name}@v1", source = "{name}.lua"{more} }}'

    def tool(self, v: str) -> str:
        return self.entry("tool", f', options = {{ v = "{v}" }}')

    def manifest(self, *entries: str) -> Path:
        return self.write_manifest("PACKAGES = { " + ", ".join(entries) + " }\n")

    def saw(self, name: str) -> list[str]:
        return sorted((e / "pkg" / "saw").read_text() for e in self.pkg_entries(f"local.{name}@v1"))

    # -- options ---------------------------------------------------------------

    def test_options_pick_the_variant(self):
        for name, dependency in (
            ("byname", '{ spec = "tool", options = { v = "2" } }'),
            ("byspec", '{ spec = "local.tool@v1", options = { v = "2" } }'),
            ("weak", f'{{ spec = "tool", options = {{ v = "2" }}, weak = {self.tool("2")} }}'),
        ):
            with self.subTest(name):
                self.consumer(name, dependency)
                run = self.install(self.manifest(self.entry(name), self.tool("1"), self.tool("2")))
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual(["2"], self.saw(name))

    def test_another_variant_is_not_the_one_asked_for(self):
        self.consumer("refonly", '{ spec = "tool", options = { v = "2" } }')
        run = self.install(self.manifest(self.entry("refonly"), self.tool("1")))
        self.assertEqual(1, run.returncode)
        self.assertIn("Reference 'tool{[\"v\"]=\"2\"}' in spec 'local.refonly@v1' was not found",
                      run.stderr)

        self.consumer("weak", f'{{ spec = "tool", options = {{ v = "2" }}, weak = {self.tool("2")} }}')
        run = self.install(self.manifest(self.entry("weak"), self.tool("1")))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["2"], self.saw("weak"))

    def test_without_options_any_variant_will_do(self):
        self.consumer("any", f'{{ spec = "tool", weak = {self.tool("2")} }}')
        run = self.install(self.manifest(self.entry("any"), self.tool("1")))
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual(["1"], self.saw("any"))

    def test_options_hold_a_products_provider_too(self):
        self.spec("tool", 'PRODUCTS = { toolx = "v" }\n' + self.TOOL)
        self.consumer("user", '{ product = "toolx", spec = "local.tool@v1", options = { v = "2" } }')
        run = self.install(self.manifest(self.entry("user"), self.tool("2")))
        self.assertEqual(0, run.returncode, run.stderr)
        run = self.install(self.manifest(self.entry("user"), self.tool("1")))
        self.assertEqual(1, run.returncode)
        self.assertIn("must come from 'local.tool@v1{[\"v\"]=\"2\"}', but provider is "
                      "'local.tool@v1{[\"v\"]=\"1\"}'", run.stderr)

    def test_a_fallback_must_be_what_the_entry_asks_for(self):
        for fallback in (self.tool("3"), self.entry("tool")):
            self.consumer("bad", f'{{ spec = "tool", options = {{ v = "2" }}, weak = {fallback} }}')
            run = self.install(self.manifest(self.entry("bad")))
            self.assertEqual(1, run.returncode)
            self.assertIn("weak fallback's 'options' must match", run.stderr)

    # -- a query's closure -----------------------------------------------------

    def test_a_query_builds_what_a_whole_install_does(self):
        """tool's v=1 is only the fallback: the manifest's v=2 answers, named or not."""
        self.consumer("c", f'{{ spec = "tool", weak = {self.tool("1")} }}', "EXPORTABLE = true\n")
        self.consumer("r", '{ spec = "tool" }')
        m = self.manifest(self.entry("c", ', vendor = "vend"'), self.entry("r"), self.tool("2"))
        out = self.make_temp_dir("out")
        for cmd in (["install", "local.c"], ["export", "-o", out, "local.c"], ["vendor", "c"],
                    ["install", "local.r"], ["export", "-o", out, "local.r"], ["install"]):
            with self.subTest(cmd=cmd):
                run = self.run_envy(cmd[0], "--manifest", m, *cmd[1:])
                self.assertEqual(0, run.returncode, run.stderr)
                self.assertEqual(["2"], self.saw(cmd[-1].split(".")[-1] if cmd[1:] else "c"))
        self.assertEqual("2", (self.work / "vend" / "saw").read_text())

    def test_a_query_leaves_out_what_only_answers_nothing(self):
        """The rest of the manifest is read for a weak reference, and still not built."""
        self.spec("other", "BUILD = function(i) envy.write(i .. 'x', 'x') end\n")
        self.consumer("c", '{ spec = "tool" }')
        run = self.install(self.manifest(self.entry("c"), self.entry("other"), self.tool("2")), "c")
        self.assertEqual(0, run.returncode, run.stderr)
        self.assertEqual([], self.pkg_entries("local.other@v1"))

        self.write_spec("broken.lua", "this is not Lua")
        self.consumer("strong", self.tool("2"))
        run = self.install(self.manifest(self.entry("strong"), self.entry("broken")), "strong")
        self.assertEqual(0, run.returncode, run.stderr)


if __name__ == "__main__":
    unittest.main()
