#include "product_util.h"

#include "engine.h"
#include "lua_envy.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_env.h"
#include "pkg_key.h"
#include "pkg_state.h"
#include "sol_util.h"

#include "doctest.h"

#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace envy {

namespace {

std::unique_ptr<pkg> make_pkg(std::string identity,
                              pkg_type type,
                              std::string options = "{}") {
  pkg_cfg *cfg{ pkg_cfg::pool()->emplace(std::move(identity),
                                         pkg_cfg::weak_ref{},
                                         std::move(options),
                                         std::nullopt,
                                         nullptr,
                                         nullptr,
                                         std::vector<pkg_cfg *>{},
                                         std::nullopt,
                                         std::filesystem::path{}) };

  return std::unique_ptr<pkg>(new pkg{ .key = pkg_key(*cfg),
                                       .cfg = cfg,
                                       .cache_ptr = nullptr,
                                       .eng = nullptr,
                                       .tui_section = {},
                                       .lua = nullptr,
                                       .lock = nullptr,
                                       .canonical_identity_hash = {},
                                       .pkg_path = {},
                                       .spec_file_path = std::nullopt,
                                       .result_hash = {},
                                       .type = type });
}

}  // namespace

TEST_CASE("product_util_resolve returns joined path for cache-managed provider") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::CACHE_MANAGED) };
  // Drive-qualified on Windows: a leading backslash alone is drive-relative, not
  // absolute. The product value keeps the forward slash a spec author would write, so
  // this also pins that normalization reaches inside the joined-on component.
#ifdef _WIN32
  provider->pkg_path = std::filesystem::path("C:\\tmp\\provider");
#else
  provider->pkg_path = std::filesystem::path("/tmp/provider");
#endif
  provider->products["tool"] = product_entry{ "bin/tool", true };

  auto const value{ product_util_resolve(provider.get(), "tool") };
#ifdef _WIN32
  CHECK(value == "C:\\tmp\\provider\\bin\\tool");
#else
  CHECK(value == "/tmp/provider/bin/tool");
#endif
}

TEST_CASE("product_util_resolve returns raw value for user-managed provider") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::USER_MANAGED) };
  provider->products["tool"] = product_entry{ "raw-tool", true };

  auto const value{ product_util_resolve(provider.get(), "tool") };
  CHECK(value == "raw-tool");
}

TEST_CASE("product_util_resolve throws on missing provider") {
  CHECK_THROWS_WITH_AS(product_util_resolve(nullptr, "tool"),
                       "Product 'tool' has no provider",
                       std::runtime_error);
}

TEST_CASE("product_util_resolve throws on missing product entry") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::CACHE_MANAGED) };
  CHECK_THROWS_WITH_AS(product_util_resolve(provider.get(), "tool"),
                       "Product 'tool' not found in provider 'local.provider@v1'",
                       std::runtime_error);
}

TEST_CASE("product_util_resolve throws on empty product value") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::CACHE_MANAGED) };
  provider->products["tool"] = product_entry{ "", true };
  CHECK_THROWS_WITH_AS(product_util_resolve(provider.get(), "tool"),
                       "Product 'tool' is empty in provider 'local.provider@v1'",
                       std::runtime_error);
}

TEST_CASE("product_util_resolve throws on missing package path for cached provider") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::CACHE_MANAGED) };
  provider->products["tool"] = product_entry{ "bin/tool", true };
  CHECK_THROWS_WITH_AS(product_util_resolve(provider.get(), "tool"),
                       "Product 'tool' provider 'local.provider@v1' missing pkg path",
                       std::runtime_error);
}

// An unresolved type is the state the publication race used to produce: the products
// are readable, the type is not yet. Neither renderer may guess from it -- the wrong
// guess is an absolute path into a package that has no payload at all.

TEST_CASE("product_util_resolve refuses a provider whose type is unresolved") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::UNKNOWN) };
  provider->products["tool"] = product_entry{ "bin/tool", true };
  provider->pkg_path = std::filesystem::path("/tmp/provider");

  CHECK_THROWS_WITH_AS(product_util_resolve(provider.get(), "tool"),
                       "Product 'tool' provider 'local.provider@v1' has no resolved "
                       "package type; its spec did not finish loading",
                       std::runtime_error);
}

TEST_CASE("product_util_predict_argv prints a user-managed value verbatim") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::USER_MANAGED) };
  provider->products["tool"] = product_entry{ "programmatic-tool", true };

  CHECK(product_util_predict_argv(provider.get(), "tool", {}) ==
        std::vector<std::string>{ "programmatic-tool" });
}

TEST_CASE("product_util_predict_argv refuses a product whose type is unresolved") {
  auto provider{ make_pkg("local.provider@v1", pkg_type::UNKNOWN) };
  provider->products["tool"] = product_entry{ "programmatic-tool", true };

  CHECK_THROWS_WITH_AS(product_util_predict_argv(provider.get(), "tool", {}),
                       "Product 'tool' provider 'local.provider@v1' has no resolved "
                       "package type; its spec did not finish loading",
                       std::runtime_error);
}

// Commands render through a stand-in leaf -- `identity:name` for a path product -- so
// these pin the walk, not any platform's path spelling.

namespace {

auto const kLeaf{ [](pkg *p, std::string const &n) {
  return p->cfg->identity + ":" + n;
} };
auto const kPkgPath{ [](pkg *p) {
  return std::filesystem::path{ "pkgs" } / p->cfg->identity;
} };

product_render const kRender{ .pkg_path = kPkgPath, .state_root = "proj", .leaf = kLeaf };

std::vector<std::string> render(pkg *provider, std::string const &name) {
  return product_util_argv(provider, name, kRender);
}

product_entry command(std::vector<std::string> argv) {
  return product_entry{ .value = std::move(argv) };
}

product_entry path(std::string value) {
  return product_entry{ .value = std::move(value), .script = false };
}

void depend(pkg *from, pkg *to) {
  from->dependencies[to->cfg->identity] = { .p = to, .needed_by = pkg_phase::pkg_build };
}

}  // namespace

TEST_CASE("product_util_placeholders finds names and spans") {
  auto const holes{ product_util_placeholders("--a={{node}}:{{ yarn.cjs }}}}") };
  REQUIRE(holes.size() == 2);
  CHECK(holes[0].name == "node");
  CHECK(holes[0].begin == 4);
  CHECK(holes[0].end == 12);
  CHECK(holes[1].name == "yarn.cjs");  // trimmed
  CHECK(holes[1].begin == 13);
  CHECK(holes[1].end == 27);  // the trailing stray "}}" stays literal

  CHECK(product_util_placeholders("plain").empty());
  CHECK_THROWS_WITH_AS(product_util_placeholders("x{{node"),
                       "unterminated '{{' in 'x{{node'; a placeholder ends on its line",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(product_util_placeholders("{{ }}"),
                       "empty placeholder in '{{ }}'; write '{{{{}}}}' for the braces "
                       "themselves",
                       std::runtime_error);
}

TEST_CASE("product_util_placeholders reads escapes and brace runs") {
  auto const holes{ product_util_placeholders(
      "{{{{a}}}} {{ {{b}} }} {{{{range .}}{{.ID}}{{end}}}} {{{x}}} {{{{{y}}}}}") };
  REQUIRE(holes.size() == 5);
  CHECK(holes[0].escape());
  CHECK(holes[0].literal == "{{a}}");
  CHECK(holes[1].literal == "{{b}}");  // trimmed, as a name is
  CHECK(holes[2].literal == "{{range .}}{{.ID}}{{end}}");
  CHECK(holes[3].name == "x");  // three braces: the last two bind, the first is text
  CHECK(holes[3].begin == 53);
  CHECK(holes[4].literal == "{{y}}");  // five: one of text, then an escape

  CHECK_THROWS_WITH_AS(product_util_placeholders("a {{json .}} b"),
                       "'{{json .}}' names no product; write '{{{{json .}}}}' for the "
                       "braces themselves",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(product_util_placeholders("one {{x\n}} two"),
                       "unterminated '{{' in 'one {{x'; a placeholder ends on its line",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(product_util_placeholders("{{{{a}}}"),
                       "unterminated '{{' in '{{{{a}}}'; a placeholder ends on its line",
                       std::runtime_error);
  CHECK_FALSE(product_util_key_char('{'));
  CHECK_FALSE(product_util_key_char('}'));
  CHECK(product_util_key_char('.'));
}

TEST_CASE("product_util_bin_name_error: one file in the bin dir, on every OS") {
  // Bin dirs are committed: a name Windows cannot hold fails on every host.
  std::string_view const oks[]{ "tool",     "g++",    "python3.14", "console",
                                "com10",    "coma",   "LPTx",       "lpt",
                                "aux-tool", "nul2.x", "envy-tool",  "bash5" };
  for (std::string_view const ok : oks) {
    CAPTURE(ok);
    CHECK_FALSE(product_util_bin_name_error(ok));
  }
  for (auto const &[name, why] :
       std::initializer_list<std::pair<char const *, char const *>>{
           { "-x", "starts with '-'" },
           { "--", "starts with '-'" },
           { "lint:fix", "a character Windows file names forbid" },
           { "c:fix", "a character Windows file names forbid" },
           { "a|b", "a character Windows file names forbid" },
           { "a<b", "a character Windows file names forbid" },
           { "a>b", "a character Windows file names forbid" },
           { "a?b", "a character Windows file names forbid" },
           { "a*b", "a character Windows file names forbid" },
           { "a\"b", "shell-unsafe" },
           { "a\tb", "shell-unsafe" },
           { "t\xC3\xB6l", "shell-unsafe" },  // ASCII alone: case folds as NTFS does
           { "", "is empty" },
           { "a.exe", "ends in '.exe', the bin-dir name of another product's Windows" },
           { "TOOL.Bat", "ends in '.bat'" },
           { "sub/tool", "names a path" },
           { "/tool", "names a path" },
           { "tool.", "ends in '.', which Windows drops" },
           { ".", "ends in '.'" },
           { "envy", "is the launcher's name" },
           { "ENVY", "is the launcher's name" },
           { ".envy-tmp-old-1.0", "reserved for envy's temp files" },
           { "con", "the Windows device 'con'" },
           { "PRN", "the Windows device 'PRN'" },
           { "Aux", "the Windows device 'Aux'" },
           { "nul.txt", "the Windows device 'nul'" },
           { "nul.tar.gz", "the Windows device 'nul'" },
           { "COM0", "the Windows device 'COM0'" },
           { "com9.log", "the Windows device 'com9'" },
           { "lpt1", "the Windows device 'lpt1'" },
           { "LPT0", "the Windows device 'LPT0'" },
           { "envy.lua", "which the upward walk takes for a manifest" },
           { "Envy.LUA", "which the upward walk takes for a manifest" },
           { "bash", "every POSIX bin script starts through PATH" },
           { "Bash", "every POSIX bin script starts through PATH" },  // to APFS, NTFS
           { "BASH", "every POSIX bin script starts through PATH" },
       }) {
    CAPTURE(std::string_view{ name });  // a char const * captures as a pointer
    // Each row reports on its own: an accepted name fails here, not the rows after it.
    CHECK(product_util_bin_name_error(name).value_or("accepted").find(why) !=
          std::string::npos);
  }
}

TEST_CASE("product_util_argv keeps an escape as text, never a splice") {
  auto tool{ make_pkg("local.tool@v1", pkg_type::CACHE_MANAGED) };
  tool->products["fmt"] = path("bin/fmt");
  tool->products["ps"] = command({ "{{fmt}}", "{{{{.ID}}}}", "--f={{{{x}}}}{{fmt}}" });
  CHECK(render(tool.get(), "ps") ==
        std::vector<std::string>{ "local.tool@v1:fmt",
                                  "{{.ID}}",
                                  "--f={{x}}local.tool@v1:fmt" });
}

TEST_CASE("product_util_argv renders products of the provider and its closure") {
  auto yarn{ make_pkg("local.yarn@v1", pkg_type::CACHE_MANAGED) };
  auto node{ make_pkg("local.node@v1", pkg_type::CACHE_MANAGED) };
  depend(yarn.get(), node.get());
  node->products["node"] = path("bin/node");
  yarn->products["yarn.cjs"] = path("lib/yarn.cjs");  // its own
  yarn->products["yarn"] =
      command({ "{{node}}", "{{yarn.cjs}}", "--node={{node}}", "-q" });

  CHECK(render(yarn.get(), "yarn") ==
        std::vector<std::string>{ "local.node@v1:node",
                                  "local.yarn@v1:yarn.cjs",
                                  "--node=local.node@v1:node",
                                  "-q" });
  CHECK(render(node.get(), "node") == std::vector<std::string>{ "local.node@v1:node" });
}

TEST_CASE("product_util_argv splices a whole-element command from the closure") {
  auto app{ make_pkg("local.app@v1", pkg_type::CACHE_MANAGED) };
  auto node{ make_pkg("local.node@v1", pkg_type::CACHE_MANAGED) };
  depend(app.get(), node.get());
  node->products["node"] = path("bin/node");
  node->products["npm-cli.js"] = path("lib/npm-cli.js");
  node->products["npm"] = command({ "{{node}}", "{{npm-cli.js}}" });
  app->products["install"] = command({ "{{npm}}", "ci" });

  CHECK(
      render(app.get(), "install") ==
      std::vector<std::string>{ "local.node@v1:node", "local.node@v1:npm-cli.js", "ci" });
}

TEST_CASE("product_util_argv walks the whole closure, from each provider's own") {
  auto app{ make_pkg("local.app@v1", pkg_type::CACHE_MANAGED) };
  auto mid{ make_pkg("local.mid@v1", pkg_type::CACHE_MANAGED) };
  auto leaf{ make_pkg("local.leaf@v1", pkg_type::CACHE_MANAGED) };
  auto sibling{ make_pkg("local.sibling@v1", pkg_type::CACHE_MANAGED) };
  depend(app.get(), mid.get());
  depend(mid.get(), leaf.get());
  depend(app.get(), sibling.get());
  leaf->products["cc"] = path("bin/cc");
  sibling->products["ld"] = path("bin/ld");
  mid->products["build"] = command({ "{{cc}}", "{{cc}}:{{cc}}" });  // two levels down
  app->products["twice"] = command({ "{{build}}", "{{build}}" });   // no false cycle
  mid->products["link"] = command({ "{{ld}}" });                    // app's, not mid's

  CHECK(render(app.get(), "twice") ==
        std::vector<std::string>{ "local.leaf@v1:cc",
                                  "local.leaf@v1:cc:local.leaf@v1:cc",
                                  "local.leaf@v1:cc",
                                  "local.leaf@v1:cc:local.leaf@v1:cc" });
  CHECK_THROWS_WITH_AS(render(mid.get(), "link"),
                       "Product 'link' in spec 'local.mid@v1' runs '{{ld}}', but nothing "
                       "in its dependency closure provides 'ld'",
                       std::runtime_error);
}

TEST_CASE("product_util_argv names the product that supplied argv[0]") {
  auto app{ make_pkg("local.app@v1", pkg_type::USER_MANAGED) };
  app->products["node"] = path("node");
  app->products["node-big"] = command({ "node", "--max-old-space-size=8192" });
  app->products["yarn"] = command({ "{{node}}", "yarn.cjs" });
  app->products["ci"] = command({ "{{node-big}}", "x" });
  app->products["lit"] = command({ "lit", "{{node}}" });

  auto const program_of{ [&](std::string const &name) {
    std::string program;
    auto const bare{ [](pkg *, std::string const &n) { return n; } };
    product_util_argv(app.get(),
                      name,
                      { .pkg_path = kPkgPath, .state_root = {}, .leaf = bare },
                      &program);
    return program;
  } };
  CHECK(program_of("node") == "node");    // a path product supplies itself
  CHECK(program_of("yarn") == "node");    // through a placeholder
  CHECK(program_of("ci") == "node-big");  // a spliced command's literal
  CHECK(program_of("lit") == "lit");      // its own literal
}

TEST_CASE("product_util_argv refuses a self-cycle and a null provider") {
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  p->products["a"] = command({ "{{ a }}" });

  CHECK_THROWS_WITH_AS(render(p.get(), "a"),
                       "Product 'a' in spec 'local.p@v1' is a command cycle: a -> a",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(render(nullptr, "a"),
                       "Product 'a' has no provider",
                       std::runtime_error);
}

TEST_CASE("product_util_owner honors a pin, and only a weak fallback reaches further") {
  auto app{ make_pkg("local.app@v1", pkg_type::CACHE_MANAGED) };
  auto mid{ make_pkg("local.mid@v1", pkg_type::CACHE_MANAGED) };
  auto leaf{ make_pkg("local.leaf@v1", pkg_type::CACHE_MANAGED) };
  depend(app.get(), mid.get());
  depend(mid.get(), leaf.get());
  leaf->products["node"] = path("bin/node");
  mid->products["npm"] = path("bin/npm");

  CHECK(product_util_owner(app.get(), "node") == leaf.get());  // unpinned: the closure
  CHECK(product_util_owner(app.get(), "nope") == nullptr);

  app->product_dependencies["npm"] = { .name = "npm", .provider = mid.get() };
  CHECK(product_util_owner(app.get(), "npm") == mid.get());  // pinned, declared

  app->product_dependencies["node"] = { .name = "node", .provider = mid.get() };
  CHECK_THROWS_WITH_AS(product_util_owner(app.get(), "node"),
                       "Product 'node' not found in provider 'local.mid@v1'",
                       std::runtime_error);
  app->products["run"] = command({ "{{node}}" });  // a placeholder obeys the pin too
  CHECK_THROWS_WITH_AS(render(app.get(), "run"),
                       doctest::Contains("not found in provider 'local.mid@v1'"),
                       std::runtime_error);

  app->weak_references.push_back({ .query = "node",
                                   .fallback = mid->cfg,
                                   .resolved = mid.get(),
                                   .is_product = true });
  CHECK(product_util_owner(app.get(), "node") == leaf.get());  // the fallback's closure
}

TEST_CASE("product_util_validate walks each command once, however often spliced") {
  // c0 splices c1 twice, c1 splices c2 twice, ...: expanded, 2^64 elements.
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  constexpr int kDepth{ 64 };
  p->products["c" + std::to_string(kDepth)] = path("bin/leaf");
  for (int i{ kDepth - 1 }; i >= 0; --i) {
    std::string const next{ "{{c" + std::to_string(i + 1) + "}}" };
    p->products["c" + std::to_string(i)] = command({ next, next });
  }

  std::unordered_set<std::string> validated;
  product_util_validate(p.get(), "c0", {}, validated);
  CHECK(validated.size() == kDepth);
  product_util_validate(p.get(), "c1", {}, validated);  // already sound: no walk at all
  CHECK(validated.size() == kDepth);
}

TEST_CASE("product_util_argv refuses a NUL, which no exec carries") {
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  p->products["tool"] = command({ "x", std::string{ "a\0b", 3 } });

  CHECK_THROWS_WITH_AS(render(p.get(), "tool"),
                       "Product 'tool' in spec 'local.p@v1' renders an argument holding "
                       "a NUL, which no program receives intact",
                       std::runtime_error);
  std::unordered_set<std::string> validated;
  CHECK_THROWS(product_util_validate(p.get(), "tool", {}, validated));
}

TEST_CASE("product_util_argv refuses a name outside the provider's closure") {
  auto yarn{ make_pkg("local.yarn@v1", pkg_type::CACHE_MANAGED) };
  auto stray{ make_pkg("local.node@v1", pkg_type::CACHE_MANAGED) };  // not a dependency
  stray->products["node"] = path("bin/node");
  yarn->products["yarn"] = command({ "{{node}}", "x" });

  CHECK_THROWS_WITH_AS(render(yarn.get(), "yarn"),
                       "Product 'yarn' in spec 'local.yarn@v1' runs '{{node}}', but "
                       "nothing in its dependency closure provides 'node'",
                       std::runtime_error);
}

TEST_CASE("product_util_argv refuses a command cycle") {
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  p->products["a"] = command({ "{{b}}" });
  p->products["b"] = command({ "{{a}}", "x" });

  CHECK_THROWS_WITH_AS(render(p.get(), "a"),
                       "Product 'a' in spec 'local.p@v1' is a command cycle: a -> b -> a",
                       std::runtime_error);
}

TEST_CASE("product_util_argv refuses a command embedded in part of an element") {
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  p->products["tool"] = command({ "tool" });
  p->products["wrap"] = command({ "run", "--with={{tool}}" });

  CHECK_THROWS_WITH_AS(render(p.get(), "wrap"),
                       "Product 'wrap' in spec 'local.p@v1' embeds command product "
                       "'tool' in '--with={{tool}}'; a command can only fill a whole "
                       "element",
                       std::runtime_error);
}

TEST_CASE("a command product is not a path") {
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  p->pkg_path = std::filesystem::path("/tmp/p");
  p->products["tool"] = command({ "{{path}}" });
  p->products["path"] = path("bin/path");

  CHECK(product_util_is_command(p.get(), "tool"));
  CHECK_FALSE(product_util_is_command(p.get(), "path"));
  CHECK_FALSE(product_util_is_command(p.get(), "missing"));
  CHECK_THROWS_WITH_AS(product_util_resolve(p.get(), "tool"),
                       "Product 'tool' in provider 'local.p@v1' is a command, not a path",
                       std::runtime_error);
}

namespace {

// `fns` defines PRODUCTS' command functions by name in p's state, as spec_fetch stashes
// them.
void give_functions(pkg *p, char const *fns) {
  auto lua{ sol_util_make_lua_state() };
  lua->registry()[ENVY_PRODUCT_COMMANDS_RIDX] =
      lua->safe_script(std::string{ "return " } + fns).get<sol::table>();
  p->lua.set(std::move(lua));
}

product_entry function_command() { return product_entry{ .value = product_command_fn{} }; }

}  // namespace

TEST_CASE("a command function gets ENV's arguments and renders like a table") {
  auto yarn{ make_pkg("local.yarn@v1", pkg_type::CACHE_MANAGED, "{ x = 'y' }") };
  auto node{ make_pkg("local.node@v1", pkg_type::CACHE_MANAGED) };
  depend(yarn.get(), node.get());
  node->products["node"] = path("bin/node");
  yarn->products["yarn"] = function_command();
  yarn->products["ci"] = command({ "{{yarn}}", "install" });  // splices the function's
  give_functions(yarn.get(),
                 R"({ yarn = function(pkg_dir, pkg_state_dir, options)
                        local x = options.x
                        options.x = "mutated"  -- a copy: the next call sees 'y' again
                        return { "{{node}}", pkg_dir .. "lib/yarn.cjs",
                                 "--state=" .. pkg_state_dir, "--x=" .. x }
                      end })");

  std::string const pkg_dir{ util_path_to_utf8(kPkgPath(yarn.get()).make_preferred() /
                                               "") };
  std::string const state{ util_path_to_utf8(
      pkg_state_dir(yarn.get(), "proj").make_preferred() / "") };
  std::vector<std::string> const expected{ "local.node@v1:node",
                                           pkg_dir + "lib/yarn.cjs",
                                           "--state=" + state,
                                           "--x=y",
                                           "install" };
  CHECK(render(yarn.get(), "ci") == expected);
  CHECK(render(yarn.get(), "ci") == expected);
  CHECK(product_util_is_command(yarn.get(), "yarn"));
  CHECK_THROWS_WITH_AS(
      product_util_resolve(yarn.get(), "yarn"),
      "Product 'yarn' in provider 'local.yarn@v1' is a command, not a path",
      std::runtime_error);
}

TEST_CASE("a user-managed spec's command function gets a nil pkg_dir") {
  auto um{ make_pkg("local.um@v1", pkg_type::USER_MANAGED) };
  um->products["hi"] = function_command();
  give_functions(um.get(),
                 R"({ hi = function(pkg_dir) return { tostring(pkg_dir) } end })");

  CHECK(render(um.get(), "hi") == std::vector<std::string>{ "nil" });
}

TEST_CASE("a spliced command function sees its own package, not the splicer's") {
  auto app{ make_pkg("local.app@v1", pkg_type::CACHE_MANAGED) };
  auto yarn{ make_pkg("local.yarn@v1", pkg_type::CACHE_MANAGED) };
  depend(app.get(), yarn.get());
  yarn->products["yarn"] = function_command();
  app->products["ci"] = command({ "{{yarn}}", "install" });
  give_functions(yarn.get(), R"({ yarn = function(pkg_dir, pkg_state_dir)
                                    return { "tool", pkg_dir .. "x", pkg_state_dir } end })");

  CHECK(render(app.get(), "ci") ==
        std::vector<std::string>{
            "tool",
            util_path_to_utf8(kPkgPath(yarn.get()).make_preferred() / "x"),
            util_path_to_utf8(pkg_state_dir(yarn.get(), "proj").make_preferred() / ""),
            "install" });
}

TEST_CASE("validation calls a command function once, however often it is spliced") {
  auto p{ make_pkg("local.p@v1", pkg_type::USER_MANAGED) };  // no cache to predict
  p->products["fn"] = function_command();
  p->products["a"] = command({ "{{fn}}", "{{fn}}" });
  p->products["b"] = command({ "{{fn}}" });
  give_functions(p.get(), R"({ fn = function() calls = (calls or 0) + 1
                                 return { "tool" } end })");

  std::unordered_set<std::string> validated;
  product_util_validate(p.get(), "a", "proj", validated);
  product_util_validate(p.get(), "b", "proj", validated);
  auto const lua{ p->lua.lock() };
  CHECK((*lua)["calls"].get<int>() == 1);
}

TEST_CASE("a command function's cycle, missing state, or missing root is refused") {
  auto p{ make_pkg("local.p@v1", pkg_type::USER_MANAGED) };
  p->products["self"] = function_command();
  give_functions(p.get(), R"({ self = function() return { "{{self}}" } end })");
  CHECK_THROWS_WITH_AS(render(p.get(), "self"),
                       "Product 'self' in spec 'local.p@v1' is a command cycle: self -> "
                       "self",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(
      product_util_argv(p.get(), "self", { .pkg_path = kPkgPath, .state_root = {} }),
      "Product 'self' in spec 'local.p@v1' is a command function; this context has no "
      "root for its pkg_state_dir",
      std::runtime_error);

  auto unloaded{ make_pkg("local.u@v1", pkg_type::USER_MANAGED) };
  unloaded->products["fn"] = function_command();
  CHECK_THROWS_WITH_AS(render(unloaded.get(), "fn"),
                       "Product 'fn' provider 'local.u@v1' has no Lua state; its spec did "
                       "not finish loading",
                       std::runtime_error);
}

TEST_CASE("a command function's result is held to a declared table's rules") {
  auto p{ make_pkg("local.p@v1", pkg_type::CACHE_MANAGED) };
  p->products["num"] = function_command();
  p->products["rel"] = function_command();
  p->products["stray"] = function_command();
  give_functions(p.get(), R"({ num = function() return 42 end,
                               rel = function() return { "bin/tool" } end,
                               stray = function() return { "{{nope}}" } end })");

  CHECK_THROWS_WITH_AS(render(p.get(), "num"),
                       "PRODUCTS entry 'num' command function's result must be a list of "
                       "strings in spec "
                       "'local.p@v1'",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(render(p.get(), "rel"),
                       "PRODUCTS entry 'rel' command function's result starts with "
                       "relative path 'bin/tool'; join it to a command function's pkg_dir "
                       "in spec 'local.p@v1'",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(render(p.get(), "stray"),
                       "Product 'stray' in spec 'local.p@v1' runs '{{nope}}', but nothing "
                       "in its dependency closure provides 'nope'",
                       std::runtime_error);
}

// COMMANDS: an argv or text of the project's, rendered against the host graph ----------

namespace {

// node provides node; yarn provides yarn.cjs and the command yarn = node yarn.cjs.
struct project_graph {
  std::unique_ptr<pkg> node{ make_pkg("local.node@v1", pkg_type::CACHE_MANAGED) };
  std::unique_ptr<pkg> yarn{ make_pkg("local.yarn@v1", pkg_type::CACHE_MANAGED) };

  project_graph() {
    depend(yarn.get(), node.get());
    node->products["node"] = path("bin/node");
    yarn->products["yarn.cjs"] = path("lib/yarn.cjs");
    yarn->products["yarn"] = command({ "{{node}}", "{{yarn.cjs}}" });
  }

  // The graph's provider of `name`, as engine::find_product_provider answers.
  pkg *owner(std::string const &name) const {
    if (name == "node") { return node.get(); }
    if (name == "yarn" || name == "yarn.cjs") { return yarn.get(); }
    return nullptr;
  }

  std::vector<std::string> elements(std::vector<std::string> const &argv,
                                    std::string *program = nullptr) const {
    return product_util_render_elements(
        argv,
        [this](std::string const &n) { return owner(n); },
        kRender,
        "COMMANDS[\"c\"]",
        program);
  }

  std::string text(std::string const &t) const {
    return product_util_render_text(
        t,
        [this](std::string const &n) { return owner(n); },
        kRender,
        "COMMANDS[\"c\"].env.E");
  }
};

}  // namespace

TEST_CASE_FIXTURE(
    project_graph,
    "product_util_render_elements: whole elements splice, the rest is text") {
  CHECK(elements({ "{{yarn}}",
                   "--n={{node}}",
                   "{{{{yarn}}}}",
                   "{{ node }}",
                   "lit",
                   "",
                   "{{node}}{{node}}" }) ==
        std::vector<std::string>{ "local.node@v1:node",
                                  "local.yarn@v1:yarn.cjs",
                                  "--n=local.node@v1:node",
                                  "{{yarn}}",  // an escape is text, never a splice
                                  "local.node@v1:node",
                                  "lit",
                                  "",
                                  "local.node@v1:nodelocal.node@v1:node" });
}

TEST_CASE_FIXTURE(project_graph,
                  "product_util_render_elements: names the product behind argv[0]") {
  auto const program_of{ [&](std::vector<std::string> const &argv) {
    std::string program{ "stale" };
    elements(argv, &program);
    return program;
  } };
  CHECK(program_of({ "{{node}}", "x" }) == "node");  // a path product supplies itself
  CHECK(program_of({ "{{yarn}}" }) == "node");       // a spliced command's program
  CHECK(program_of({ "node", "{{yarn}}" }) == "");   // the command spells its own
  CHECK(program_of({ "{{node}}.exe" }) == "");       // spelled around a placeholder
  CHECK(elements({ "{{node}}" }) == std::vector<std::string>{ "local.node@v1:node" });
}

TEST_CASE_FIXTURE(project_graph,
                  "product_util_render_elements: refuses what no run can carry") {
  CHECK_THROWS_WITH_AS(elements({ "x", "--y={{yarn}}" }),
                       "COMMANDS[\"c\"] embeds command product 'yarn' in '--y={{yarn}}'; "
                       "a command can only fill a whole element",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(elements({ "{{nope}}" }),
                       "COMMANDS[\"c\"] runs '{{nope}}', but no package on this host "
                       "provides 'nope'",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(elements({ "x", "--a={{nope}}" }),
                       "COMMANDS[\"c\"] runs '{{nope}}', but no package on this host "
                       "provides 'nope'",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(elements({ "x", std::string{ "a\0b", 3 } }),
                       "COMMANDS[\"c\"] renders an argument holding a NUL, which no "
                       "program receives intact",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(elements({ "x", "{{node" }),
                       doctest::Contains("unterminated '{{' in '{{node'"),
                       std::runtime_error);
  // A spliced command's own faults name that product, not the command.
  yarn->products["yarn"] = command({ "{{node}}", "--z={{yarn}}" });
  CHECK_THROWS_WITH_AS(elements({ "{{yarn}}" }),
                       "Product 'yarn' in spec 'local.yarn@v1' embeds command product "
                       "'yarn' in '--z={{yarn}}'; a command can only fill a whole element",
                       std::runtime_error);
}

TEST_CASE_FIXTURE(project_graph, "product_util_render_text: path products only") {
  CHECK(text("{{node}}:{{yarn.cjs}}:{{{{x}}}}") ==
        "local.node@v1:node:local.yarn@v1:yarn.cjs:{{x}}");
  CHECK(text("") == "");
  CHECK(text("plain") == "plain");
  // A whole value is still text: an env value holds a path, never an argv.
  CHECK_THROWS_WITH_AS(
      text("{{yarn}}"),
      "COMMANDS[\"c\"].env.E embeds command product 'yarn' in '{{yarn}}'; "
      "a command can only fill a whole element",
      std::runtime_error);
  CHECK_THROWS_WITH_AS(text("a{{nope}}"),
                       "COMMANDS[\"c\"].env.E runs '{{nope}}', but no package on this "
                       "host provides 'nope'",
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(text(std::string{ "{{node}}\0", 9 }),
                       doctest::Contains("COMMANDS[\"c\"].env.E renders an argument "
                                         "holding a NUL"),
                       std::runtime_error);
}

TEST_CASE("product_util_whole_element: exactly one unescaped {{name}}") {
  CHECK(product_util_whole_element("{{x}}") == "x");
  CHECK(product_util_whole_element("{{ yarn.cjs }}") == "yarn.cjs");
  for (std::string const e :
       { "", "x", "{{{{x}}}}", "a{{x}}", "{{x}}b", "{{x}}{{y}}", " {{x}}", "{{x}} " }) {
    CAPTURE(e);
    CHECK_FALSE(product_util_whole_element(e));
  }
  CHECK_THROWS(product_util_whole_element("{{x"));
}

TEST_CASE("product_util_check_text: no command product short of a whole element") {
  auto const is_command{ [](std::string const &n) { return n == "cmdp"; } };
  auto const check{ [&](std::string const &text) {
    product_util_check_text(text, is_command, "W");
  } };
  for (std::string const ok :
       { "--y={{pathp}}", "{{{{cmdp}}}}", "--y={{{{cmdp}}}}", "{{nope}}", "plain", "" }) {
    CAPTURE(ok);
    CHECK_NOTHROW(check(ok));
  }
  CHECK_THROWS_WITH_AS(check("--y={{cmdp}}"),
                       "W embeds command product 'cmdp' in '--y={{cmdp}}'; a command can "
                       "only fill a whole element",
                       std::runtime_error);
  // Its callers pass a list's whole elements by; anything it sees is text.
  CHECK_THROWS_WITH_AS(check("{{cmdp}}"),
                       doctest::Contains("W embeds command product 'cmdp'"),
                       std::runtime_error);
  CHECK_THROWS_WITH_AS(check(std::string{ "a\0b", 3 }),
                       "W holds a NUL",
                       std::runtime_error);
}

namespace {

std::filesystem::path find_program_fixture() {
  auto root{ std::filesystem::current_path() / "test_data" };
  if (!std::filesystem::exists(root)) {
    root = std::filesystem::current_path().parent_path().parent_path() / "test_data";
  }
  return std::filesystem::absolute(root / "product_util" / "find_program");
}

#ifdef _WIN32
constexpr char kPathSep{ ';' };
std::filesystem::path const kProjectRoot{ "C:\\proj" };
#else
constexpr char kPathSep{ ':' };
std::filesystem::path const kProjectRoot{ "/proj" };
#endif

}  // namespace

TEST_CASE("product_util_find_program: a path is the project root's, or absolute") {
  auto const find{ [](std::string const &program) {
    return product_util_find_program(program,
                                     { "tool" },
                                     kProjectRoot,
                                     "",
                                     "elsewhere");
  } };
#ifdef _WIN32
  CHECK(find("C:/x/tool.exe") == "C:/x/tool.exe");
  CHECK(find("C:\\x\\tool") == "C:\\x\\tool");
  CHECK(find("scripts/tool") == "C:\\proj\\scripts/tool");
  CHECK(find("scripts\\tool") == "C:\\proj\\scripts\\tool");
  CHECK(find("./tool") == "C:\\proj\\./tool");
  CHECK(find("../up/tool") == "C:\\proj\\../up/tool");
  CHECK(find("scripts/t\xC3\xA9l") == "C:\\proj\\scripts/t\xC3\xA9l");  // UTF-8 kept
#else
  CHECK(find("/x/tool") == "/x/tool");
  CHECK(find("scripts/tool") == "/proj/scripts/tool");
  CHECK(find("./tool") == "/proj/./tool");
  CHECK(find("../up/tool") == "/proj/../up/tool");
  CHECK(find("scripts/t\xC3\xA9l") == "/proj/scripts/t\xC3\xA9l");
#endif
  CHECK_FALSE(find("tool"));  // bare, on an empty PATH: nowhere
}

TEST_CASE("product_util_find_program: a bare name skips its owners' bin-dir scripts") {
  std::filesystem::path const fixture{ find_program_fixture() };
  std::filesystem::path const bin{ fixture / "bin" };
  std::filesystem::path const bin2{ fixture / "bin2" };  // another project's
  std::filesystem::path const real{ fixture / "real" };
  REQUIRE(std::filesystem::is_directory(bin));
  std::string const both{ util_path_to_utf8(bin) + kPathSep + util_path_to_utf8(real) };
  std::string const three{ util_path_to_utf8(bin2) + kPathSep + both };
  // Which directory a hit came from; empty for none.
  auto const dir_of{ [](std::optional<std::string> const &found) {
    return found ? util_path_from_utf8(*found).parent_path().filename().string()
                 : std::string{};
  } };
  auto const find{ [&](std::string const &program,
                       std::initializer_list<std::string_view> owners,
                       std::string const &path_list,
                       std::filesystem::path const &base) {
    return dir_of(
        product_util_find_program(program, owners, kProjectRoot, path_list, base));
  } };

  CHECK(find("tool", { "tool" }, both, "x") == "real");      // its own entry: next
  CHECK(find("tool", { "", "tool" }, both, "x") == "real");  // any owner counts
  CHECK(find("tool", { "other" }, both, "x") == "bin");      // another name's: found
  // Another project's script of that name would run `tool` too, and so on forever.
  CHECK(find("tool", { "tool" }, three, "x") == "real");
  CHECK(find("tool", { "other" }, three, "x") == "bin2");
  CHECK(find("tool", { "Tool" }, both, "x") == "real");  // APFS finds bin/Tool, too
  CHECK(find("tool", { "tool" }, util_path_to_utf8(bin), "x") == "");
  // Relative entries are the base's, where the tool runs; empty ones, never the cwd's.
  std::string const relative{ std::string{ kPathSep } + "bin" + kPathSep + kPathSep +
                              "real" + kPathSep };
  CHECK(find("tool", { "tool" }, relative, fixture) == "real");
  CHECK(find("tool", { "other" }, relative, fixture) == "bin");
  CHECK(find("tool", { "tool" }, relative, fixture.parent_path()) == "");
#ifdef _WIN32
  // The shim answers to any case, and to its .exe name.
  CHECK(find("TOOL", { "tool" }, both, "x") == "real");
  CHECK(find("tool.bat", { "tool" }, both, "x") == "bin");  // not the shim's name
  // cmd takes a quoted entry, as `"C:\Program Files\x"` often is.
  CHECK(find("tool", { "other" }, "\"" + util_path_to_utf8(real) + "\"", "x") == "real");
#endif
}

TEST_CASE("product_util_check_payload: each file pkg/ lacks, for host products only") {
  std::filesystem::path const payload{ find_program_fixture() };  // bin/tool, real/
  bool const windows{ platform::os_name() == "windows" };
  auto p{ make_pkg("local.s@r0", pkg_type::CACHE_MANAGED) };
  p->products["tool"] = path("bin/tool");
  p->products["dir"] = path("real");
  p->products["typo"] = path("bin/typo");
  p->products["off"] = product_entry{ .value = std::string{ "bin/off" },
                                      .script = false,
                                      .platforms = { windows ? "linux" : "windows" } };
  p->products["table"] = command({ "{{tool}}", "missing" });  // pkg/ only via {{tool}}
  p->products["cmd"] = function_command();
  std::string const fns{ [&] {  // '|' becomes the host's path-list separator
    std::string out{ R"({ cmd = function(pkg_dir, pkg_state_dir) return {
      "{{tool}}", "--x", pkg_dir, pkg_dir .. "real/tool", pkg_dir .. "/bin/tool",
      pkg_dir .. "lib/*", pkg_dir .. "a.jar|b", pkg_state_dir .. "nope",
      pkg_dir .. "gone.sh" } end })" };
    std::ranges::replace(out, '|', windows ? ';' : ':');
    return out;
  }() };
  give_functions(p.get(), fns.c_str());

  CHECK_THROWS_WITH_AS(
      product_util_check_payload(p.get(), payload, true, "proj", nullptr),
      "local.s@r0: product 'cmd' runs <pkg>/gone.sh, which INSTALL did not produce\n"
      "local.s@r0: product 'typo' names bin/typo, which INSTALL did not produce",
      std::runtime_error);
  p->products.erase("cmd");
  p->products.erase("typo");
  CHECK_NOTHROW(product_util_check_payload(p.get(), payload, true, "proj", nullptr));
  CHECK_THROWS_WITH_AS(  // no payload: pkg/, empty, is no product's
      product_util_check_payload(p.get(), payload, false, "proj", nullptr),
      doctest::Contains("product 'dir' names real, which INSTALL did not produce"),
      std::runtime_error);

  CHECK(path("x").admits(platform::host(), {}));
  CHECK_FALSE(p->products["off"].admits(platform::host(), {}));
  CHECK_FALSE(product_entry{ .value = std::string{ "x" },
                             .script = false,
                             .platforms = { "linux" } }
                  .admits(platform::host(), { "windows" }));
}

}  // namespace envy
