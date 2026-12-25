#include "run_chain.h"

#include "doctest.h"

#include <array>
#include <string>
#include <vector>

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

TEST_CASE("run_chain_shell reads back what run_chain_with_shell records") {
  auto const same{ [](default_shell_cfg_t const &a, default_shell_cfg_t const &b) {
    return run_chain_with_shell("", "", "", { .value = a }) ==
           run_chain_with_shell("", "", "", { .value = b });
  } };
  std::array<default_shell_cfg_t, 3> const shells{
    shell_choice::sh,
    custom_shell{ custom_shell_file{ { "/opt/J\xC3\xB6rg/tcl", "a b", "" }, ".tcl" } },
    custom_shell{ custom_shell_inline{ { "/bin/sh", "-c" } } }
  };
  std::string raw;
  for (std::size_t i{ 0 }; i < shells.size(); ++i) {
    CAPTURE(i);
    raw = run_chain_with_shell(raw, kA, "d1", { .value = shells[i], .key = "k" });
    raw = run_chain_with_shell(raw, kB, "d2", { .value = shells[0] });
    auto const got{ run_chain_shell(raw, kA, "d1") };
    REQUIRE(got);
    CHECK(got->key == "k");
    CHECK(same(got->value, shells[i]));
    CHECK_FALSE(same(got->value, shells[(i + 1) % shells.size()]));
    CHECK(run_chain_shell(raw, kB, "d2"));
    CHECK_FALSE(run_chain_shell(raw, kA, "d2"));
  }
  for (std::string const junk :
       { "", "[]", "{\"/p/a/envy.lua\":1}", "{\"/p/a/envy.lua\":{\"digest\":\"d1\"}}" }) {
    CAPTURE(junk);
    CHECK_FALSE(run_chain_shell(junk, kA, "d1"));
  }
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

TEST_CASE("run_chain values nest eight levels, no more") {
  auto const nested{ [](int n) { return std::string(n, '[') + std::string(n, ']'); } };
  CHECK(run_chain_parse(nested(8)));
  CHECK_FALSE(run_chain_parse(nested(9)));
  CHECK(run_chain_parse("{\"a\":{\"b\":[[[[[[]]]]]]}}"));
  CHECK_FALSE(run_chain_parse("{\"a\":{\"b\":[[[[[[[]]]]]]]}}"));
}

TEST_CASE("run_chain keys round trip, brackets and quotes in their strings uncounted") {
  // A manifest path may hold `[`, `{`, `"` or `\`, and any Unicode: none is nesting.
  for (std::string const key : { "/p/[[[[[[[[[[/envy.lua",
                                 "C:\\p\\{{{{{{{{{{\\envy.lua",
                                 "/p/a\\\"[[[[[[[[[[/envy.lua",
                                 "/p/\"q\"{{{{{{{{{{/envy.lua",
                                 "/p/h\xC3\xA9llo w\xC3\xB6rld \xE2\x82\xAC/envy.lua" }) {
    CAPTURE(key);
    auto const got{ run_chain_installed(
        run_chain_with_installed("", key, "d", queries({ "q" })),
        key,
        "d") };
    REQUIRE(got);
    CHECK(got->queries == std::vector<std::string>{ "q" });
    CHECK(run_chain_running(run_chain_with_running("", key, "fmt"), key, "fmt"));
    CHECK(run_chain_installing(run_chain_with_installing("", key), key));
  }
}

TEST_CASE("run_chain_with_installed replaces the manifest's pass, and junk") {
  std::string const one{ run_chain_with_installed("", kA, "d1", all()) };
  std::string const again{ run_chain_with_installed(one, kA, "d2", queries({ "x" })) };
  CHECK_FALSE(run_chain_installed(again, kA, "d1"));
  REQUIRE(run_chain_installed(again, kA, "d2"));
  CHECK_FALSE(run_chain_installed(again, kA, "d2")->all);
  for (std::string const junk : { "[]", "{", "\"s\"", "[1]", "{\"/p/a/envy.lua\":1}" }) {
    CAPTURE(junk);
    CHECK(run_chain_installed(run_chain_with_installed(junk, kA, "d", all()), kA, "d"));
  }
}

TEST_CASE("run_chain_installed: false installs nothing; queries keep their strings") {
  std::string const none{ "{\"/p/a/envy.lua\":{\"digest\":\"d\",\"installed\":false}}" };
  REQUIRE(run_chain_installed(none, kA, "d"));
  CHECK_FALSE(run_marker_covers(run_chain_installed(none, kA, "d"), queries({ "a" })));
  std::string const mixed{
    "{\"/p/a/envy.lua\":{\"digest\":\"d\",\"installed\":[\"a\",1,null,\"b\"]}}"
  };
  REQUIRE(run_chain_installed(mixed, kA, "d"));
  CHECK(run_chain_installed(mixed, kA, "d")->queries ==
        std::vector<std::string>{ "a", "b" });
}

TEST_CASE("run_chain_with_running replaces a junk entry and keeps the others") {
  std::string const junk{ "{\"/p/a/envy.lua\":1,\"/p/b/envy.lua\":[\"lint\"]}" };
  CHECK_FALSE(run_chain_running(junk, kA, "fmt"));
  std::string const fixed{ run_chain_with_running(junk, kA, "fmt") };
  CHECK(run_chain_running(fixed, kA, "fmt"));
  CHECK(run_chain_running(fixed, kB, "lint"));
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

TEST_CASE("run_chain_left: only what ran above the call left in the background") {
  std::string const above{
    run_chain_with_running(run_chain_with_running("", kA, "own"), kB, "far")
  };
  CHECK_FALSE(run_chain_left(above, kA, "own"));
  std::string const left{ run_chain_with_left(above) };
  CHECK(run_chain_left(left, kA, "own"));
  CHECK(run_chain_left(left, kB, "far"));  // whatever the manifest
  CHECK(run_chain_running(left, kA, "own"));

  std::string const below{ run_chain_with_running(left, kA, "build") };
  CHECK(run_chain_running(below, kA, "build"));
  CHECK_FALSE(run_chain_left(below, kA, "build"));  // which does wait
  CHECK(run_chain_left(run_chain_with_left(below), kA, "build"));
  CHECK(run_chain_left(run_chain_with_left(below), kA, "own"));

  // Run again below that call, it does wait for what it starts; the others still don't.
  std::string const again{ run_chain_with_running(run_chain_with_left(below), kA, "own") };
  CHECK(run_chain_running(again, kA, "own"));
  CHECK_FALSE(run_chain_left(again, kA, "own"));
  CHECK(run_chain_left(again, kA, "build"));
  CHECK(run_chain_left(again, kB, "far"));
  CHECK(run_chain_left(run_chain_with_left(again), kA, "own"));

  CHECK_FALSE(run_chain_left(run_chain_with_left(""), kA, "own"));
  CHECK_FALSE(run_chain_left(run_chain_with_left("[1]"), kA, "own"));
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
