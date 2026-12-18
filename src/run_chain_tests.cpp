#include "run_chain.h"

#include "doctest.h"

#include <array>
#include <string>

namespace envy {

namespace {

std::string const kA{ "/p/a/envy.lua" };
std::string const kB{ "/p/b/envy.lua" };

run_marker all() { return { .all = true, .queries = {} }; }
run_marker queries(std::vector<std::string> q) { return { .all = false, .queries = q }; }

}  // namespace

TEST_CASE("run_chain_installed reads back what run_chain_with_installed records") {
  std::string const one{ run_chain_with_installed("", kA, "d1", queries({ "x" })) };
  auto const got{ run_chain_installed(one, kA, "d1") };
  REQUIRE(got);
  CHECK_FALSE(got->all);
  CHECK(got->queries == std::vector<std::string>{ "x" });

  std::string const whole{ run_chain_with_installed(one, kA, "d1", all()) };
  REQUIRE(run_chain_installed(whole, kA, "d1"));
  CHECK(run_chain_installed(whole, kA, "d1")->all);
}

TEST_CASE("run_chain_installed: another digest, another manifest, or junk is no marker") {
  std::string const one{ run_chain_with_installed("", kA, "d1", all()) };
  CHECK_FALSE(run_chain_installed(one, kA, "d2"));
  CHECK_FALSE(run_chain_installed(one, kB, "d1"));
  CHECK_FALSE(run_chain_installed("", kA, "d1"));
  for (std::string const junk : { "",
                                  "[]",
                                  "{",
                                  "{\"/p/a/envy.lua\":1}",
                                  "{\"/p/a/envy.lua\":{\"digest\":\"d1\"}}" }) {
    CAPTURE(junk);
    CHECK_FALSE(run_chain_installed(junk, kA, "d1"));
  }
}

TEST_CASE("run_chain_with_installed keeps other manifests' passes") {
  std::string const a{ run_chain_with_installed("", kA, "da", all()) };
  std::string const ab{ run_chain_with_installed(a, kB, "db", queries({ "y" })) };
  CHECK(run_chain_installed(ab, kA, "da"));
  CHECK(run_chain_installed(ab, kB, "db"));
}

TEST_CASE("run_chain values nested past a few levels count as absent") {
  // picojson recurses per level: a hostile env value must not reach it.
  std::string const deep_array(100000, '[');
  std::string deep_object;
  for (int i{ 0 }; i < 100000; ++i) { deep_object += "{\"a\":"; }
  for (std::string_view raw : std::array<std::string_view, 2>{ deep_array, deep_object }) {
    CHECK_FALSE(run_chain_installed(raw, kA, "d"));
    CHECK_FALSE(run_chain_running(raw, kA, "x"));
    CHECK_FALSE(run_chain_installing(raw, kA));
    CHECK(run_chain_running(run_chain_with_running(raw, kA, "x"), kA, "x"));
  }
}

TEST_CASE("run_marker_covers: all covers anything; queries cover their subsets") {
  CHECK_FALSE(run_marker_covers(std::nullopt, queries({ "a" })));
  CHECK(run_marker_covers(all(), all()));
  CHECK(run_marker_covers(all(), queries({ "a", "b" })));
  CHECK_FALSE(run_marker_covers(queries({ "a" }), all()));
  CHECK(run_marker_covers(queries({ "a", "b" }), queries({ "b" })));
  CHECK_FALSE(run_marker_covers(queries({ "a" }), queries({ "a", "b" })));
}

TEST_CASE("run_marker_merged unions the passes") {
  CHECK(run_marker_merged(std::nullopt, queries({ "a" })).queries ==
        std::vector<std::string>{ "a" });
  auto const ab{ run_marker_merged(queries({ "a" }), queries({ "b", "a" })) };
  CHECK_FALSE(ab.all);
  CHECK(ab.queries == std::vector<std::string>{ "a", "b" });
  CHECK(run_marker_merged(queries({ "a" }), all()).all);
  CHECK(run_marker_merged(all(), queries({ "a" })).all);
}

TEST_CASE("run_chain_running: per manifest, by name") {
  std::string const one{ run_chain_with_running("", kA, "fmt") };
  std::string const two{ run_chain_with_running(one, kB, "fmt") };
  std::string const three{ run_chain_with_running(two, kA, "lint") };
  CHECK(run_chain_running(three, kA, "fmt"));
  CHECK(run_chain_running(three, kA, "lint"));
  CHECK(run_chain_running(three, kB, "fmt"));
  CHECK_FALSE(run_chain_running(three, kB, "lint"));
  CHECK_FALSE(run_chain_running("", kA, "fmt"));
  CHECK(run_chain_with_running(three, kA, "fmt") == three);
}

TEST_CASE("run_chain_installing: the installs above, by manifest") {
  std::string const one{ run_chain_with_installing("", kA) };
  CHECK(run_chain_installing(one, kA));
  CHECK_FALSE(run_chain_installing(one, kB));
  std::string const two{ run_chain_with_installing(one, kB) };
  CHECK(run_chain_installing(two, kA));
  CHECK(run_chain_installing(two, kB));
  CHECK(run_chain_with_installing(two, kA) == two);
  std::string const junk{ "{\"not\":\"an array\"}" };
  CHECK_FALSE(run_chain_installing(junk, kA));
  CHECK(run_chain_installing(run_chain_with_installing(junk, kA), kA));
}

}  // namespace envy
