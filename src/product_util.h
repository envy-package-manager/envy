#pragma once

#include "util.h"

#include "sol/sol.hpp"

#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace envy {

struct pkg;

// Compute the rendered product value for a provider pkg.
// Returns pkg_path/value for cache-managed providers, raw value for user-managed.
//
// spec_fetch writes the package type before it writes the products, so every product
// has a provider that is one or the other; any other type means the spec never finished
// loading, and both of these throw naming it rather than guess. Treating "not
// user-managed" as "cache-managed" is what printed an absolute path into a user-managed
// package's non-existent payload.
// `pkg_path` maps a provider to its payload dir; default: the installed one.
std::string product_util_resolve(
    pkg *provider,
    std::string const &product_name,
    function_ref<std::filesystem::path(pkg *provider)> pkg_path = {});

// A path product's value as UTF-8: user-managed raw, else under `pkg_path(provider)`.
std::string product_util_path_utf8(
    pkg *provider,
    std::string const &name,
    function_ref<std::filesystem::path(pkg *provider)> pkg_path);

// Whether `provider` declares `name` as a command rather than a path.
bool product_util_is_command(pkg *provider, std::string const &name);

// One `{{ }}` and its span: a product name, or an escape emitting `literal` as is.
struct product_placeholder {
  std::string name;     // empty for an escape
  std::string literal;  // an escape's text
  std::size_t begin;
  std::size_t end;

  bool escape() const { return name.empty(); }
};

// Whether `c` is allowed in a product key.
bool product_util_key_char(char c);

// Why `name` cannot be a bin-dir file -- a scripted product's key, a COMMANDS name -- or
// nullopt: no path out of the dir, a name Windows can hold on every host (none of
// `:<>|?*`, no device like 'nul.txt') and folds into no other ('tool.' is 'tool'), not
// another name's Windows file, the launcher's, a manifest's, bash (which POSIX scripts
// find on PATH), or envy's temp files'.
std::optional<std::string> product_util_bin_name_error(std::string_view name);

// Finds `{{ }}` in `text`: braces pair by depth within a line; `{{{{a}}}}` escapes
// `{{a}}`; an odd brace run's first `{` is text. Throws on unterminated, empty or invalid
// names.
std::vector<product_placeholder> product_util_placeholders(std::string_view text);

// Whether `p` declares `name` for this host: the entry's platforms and `p`'s admit it.
bool product_util_offers(pkg *p, std::string const &name);

// The package in `root`'s dependency closure, `root` included, that offers `name` here --
// or, with `any_platform`, declares it at all; null if none. The product registry admits
// one provider per name and platform, so at most one offers it.
pkg *product_util_closure_provider(pkg *root,
                                   std::string const &name,
                                   bool any_platform = false);

// The package whose PRODUCTS declares `name` for `consumer`. A product dependency pins it
// to its provider, which must declare it -- unless a weak fallback resolved it, which may
// provide it transitively. Unpinned, `consumer`'s closure decides. Null if nothing offers
// it here; throws "not found in provider" when a pin names a package that does not declare
// it.
pkg *product_util_owner(pkg *consumer, std::string const &name);

// An argv as Lua holds one -- a list of strings, a program first, placeholders parsed --
// for PRODUCTS commands and COMMANDS alike; else calls `fail` (which throws) with why.
std::vector<std::string> product_util_parse_argv(
    sol::object const &obj,
    function_ref<void(std::string_view why)> fail);

// A PRODUCTS command as argv: strings, a program first, placeholders parsed; `what` names
// it in errors. A table is held to this at load, a function's result at each call.
std::vector<std::string> product_util_parse_command(sol::object const &obj,
                                                    std::string const &key,
                                                    std::string const &id,
                                                    bool user_managed,
                                                    std::string_view what = "command");

// What running, predicting and validating differ in: each payload's dir, pkg_state_dir's
// root, and -- for validation and tests -- a stand-in for path products.
struct product_render {
  function_ref<std::filesystem::path(pkg *provider)> pkg_path;  // installed or predicted
  std::filesystem::path state_root;  // the project, a phase's scratch; empty: none
  function_ref<std::string(pkg *provider, std::string const &name)> leaf{};
  function_ref<pkg *(pkg *provider, std::string const &name)> owner{};  // default: closure
  pkg *held_pkg{ nullptr };    // package whose Lua state is `held`
  lua_State *held{ nullptr };  // locked by the caller
};

// `name` of `provider` as argv: a path product is one element; a command renders each
// element, every `{{name}}` resolved by product_util_owner, splicing a command that fills
// a whole element. Throws on a name nothing provides, a cycle, a command embedded in part
// of an element, or a NUL, which no exec carries. `program`, if given, receives the
// product whose value or command put argv[0] there -- what a PATH search must not find
// as its own wrapper.
std::vector<std::string> product_util_argv(pkg *provider,
                                           std::string const &name,
                                           product_render const &render,
                                           std::string *program = nullptr);

// The product a list element is exactly `{{name}}` of, which splices a command's argv;
// nullopt for any other element.
std::optional<std::string> product_util_whole_element(std::string const &element);

// Throws if `text`, short of a whole list element, names a command product -- per
// `is_command` -- or holds a NUL: a command fills only a whole element.
void product_util_check_text(std::string const &text,
                             function_ref<bool(std::string const &name)> is_command,
                             std::string_view what);

// A COMMANDS argv: `elements` rendered as a command's are, each `{{name}}` the package
// `owner` names (null: none), splicing a product that fills a whole element. `what`
// prefixes errors; `program`, if given, receives the product that rendered argv[0], or
// nothing when the command spells it.
std::vector<std::string> product_util_render_elements(
    std::vector<std::string> const &elements,
    function_ref<pkg *(std::string const &name)> owner,
    product_render const &render,
    std::string_view what,
    std::string *program = nullptr);

// One element's text with every `{{name}}` a path product's value: a COMMANDS `env` value,
// or an element that does not splice.
std::string product_util_render_text(std::string const &text,
                                     function_ref<pkg *(std::string const &name)> owner,
                                     product_render const &render,
                                     std::string_view what);

// What product_util_argv checks, without expanding: each command walks once, however often
// spliced. `validated` carries the sound ones across calls; functions see predicted paths.
void product_util_validate(pkg *provider,
                           std::string const &name,
                           std::filesystem::path const &state_root,
                           std::unordered_set<std::string> &validated);

// product_util_argv over installed paths, as UTF-8: the encoding of every Lua string, of
// envy.run's script, and of what `envy bin` hands shell_exec.
std::vector<std::string> product_util_run_argv(pkg *provider,
                                               std::string const &name,
                                               std::filesystem::path const &state_root,
                                               std::string *program = nullptr);

// product_util_argv before anything is installed, as UTF-8 for JSON: a user-managed value
// raw, a cache-managed path where the payload *will* land, predicted from the provider's
// cache key. `envy product` lists after resolution but before any payload phase, so no
// pkg_path exists yet.
std::vector<std::string> product_util_predict_argv(
    pkg *provider,
    std::string const &name,
    std::filesystem::path const &state_root);

// What `name`'s command function returns at the predicted path, placeholders intact.
std::vector<std::string> product_util_predict_function(
    pkg *provider,
    std::string const &name,
    std::filesystem::path const &state_root);

// Throws naming each product of cache-managed `p` the host admits that `pkg_dir` lacks
// (path values; command-function args under pkg_dir) -- all, unless `produced`. `held`:
// p's Lua state, locked.
void product_util_check_payload(pkg *p,
                                std::filesystem::path const &pkg_dir,
                                bool produced,
                                std::filesystem::path const &state_root,
                                lua_State *held);

// Where `program` runs from, UTF-8 in and out: absolute as is; relative anchored at
// `root`, the project root, where SETUP runs; bare, searched on `path_list` with relative
// entries anchored at `base` (where it will run) -- past every bin-dir script envy wrote,
// in any project, when it names one of `owners`: such a script would only run envy again.
// nullopt: a bare name found nowhere.
std::optional<std::string> product_util_find_program(
    std::string const &program,
    std::initializer_list<std::string_view> owners,
    std::filesystem::path const &root,
    std::string const &path_list,
    std::filesystem::path const &base);

}  // namespace envy
