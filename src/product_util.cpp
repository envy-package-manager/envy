#include "product_util.h"

#include "bootstrap.h"
#include "engine.h"  // pkg_type
#include "lua_envy.h"
#include "pkg.h"
#include "pkg_cfg.h"
#include "pkg_env.h"
#include "shell.h"
#include "util.h"

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>

namespace envy {

namespace {

// A product whose provider has neither renderable type cannot exist -- spec_fetch sets
// the type, and only afterwards parses PRODUCTS -- so reaching this is a spec that
// never finished loading, reported through a reader that saw half of it.
void require_renderable_type(pkg_type type,
                             std::string const &product_name,
                             std::string const &provider) {
  if (type == pkg_type::USER_MANAGED || type == pkg_type::CACHE_MANAGED) { return; }
  throw_runtime_error({ "Product '",
                        product_name,
                        "' provider '",
                        provider,
                        "' has no resolved package type; its spec did not finish "
                        "loading" });
}

// A copy, so rendering never holds deps_mutex across a callback or a recursion.
product_entry entry_of(pkg *p, std::string const &name) {
  std::lock_guard const deps_lock(p->deps_mutex);
  auto const it{ p->products.find(name) };
  if (it == p->products.end()) {
    throw_runtime_error(
        { "Product '", name, "' not found in provider '", p->cfg->identity, "'" });
  }
  return it->second;
}

bool entry_declared(pkg *p, std::string const &name) {
  std::lock_guard const deps_lock(p->deps_mutex);
  return p->products.contains(name);
}

std::string validated_key(pkg *p, std::string const &name) {
  return p->key.canonical() + '\0' + name;
}

using pkg_path_fn = function_ref<std::filesystem::path(pkg *)>;

constexpr auto kInstalled{ [](pkg *p) { return p->pkg_path; } };
constexpr auto kPredicted{ [](pkg *p) { return pkg_predicted_path(p); } };
constexpr auto kNoLeaf{ [](pkg *, std::string const &) { return std::string{}; } };

std::string utf8_preferred(std::filesystem::path path) {
  return util_path_to_utf8(path.make_preferred());
}

// A cache-managed provider's payload per `pkg_path_of`; nullopt when user-managed.
std::optional<std::filesystem::path> provider_dir(pkg *provider,
                                                  std::string const &name,
                                                  pkg_path_fn pkg_path_of) {
  require_renderable_type(provider->type, name, provider->cfg->identity);
  if (provider->type == pkg_type::USER_MANAGED) { return std::nullopt; }
  std::filesystem::path pkg_path{ pkg_path_of(provider) };
  if (pkg_path.empty()) {
    throw_runtime_error({ "Product '",
                          name,
                          "' provider '",
                          provider->cfg->identity,
                          "' missing pkg path" });
  }
  return pkg_path;
}

// A path product's value: a user-managed one raw (Lua's UTF-8), else the payload's path
// under `pkg_path_of(provider)` -- asked only then -- rendered by `spell`.
template <typename Spell>
std::string path_value(pkg *provider,
                       std::string const &name,
                       pkg_path_fn pkg_path_of,
                       Spell spell) {
  product_entry const entry{ entry_of(provider, name) };
  auto const *const value{ std::get_if<std::string>(&entry.value) };
  if (!value) {
    throw_runtime_error({ "Product '",
                          name,
                          "' in provider '",
                          provider->cfg->identity,
                          "' is a command, not a path" });
  }
  if (value->empty()) {
    throw_runtime_error(
        { "Product '", name, "' is empty in provider '", provider->cfg->identity, "'" });
  }
  auto const dir{ provider_dir(provider, name, pkg_path_of) };
  return dir ? spell(*dir / *value) : *value;
}

// Clears the phase context while a command function runs; restores it after.
class phase_context_hidden : unmovable {
 public:
  explicit phase_context_hidden(lua_State *L)
      : lua_{ L }, ctx_{ lua_.registry()[ENVY_PHASE_CTX_RIDX] } {
    lua_.registry()[ENVY_PHASE_CTX_RIDX] = sol::lua_nil;
  }
  ~phase_context_hidden() { lua_.registry()[ENVY_PHASE_CTX_RIDX] = ctx_; }

 private:
  sol::state_view lua_;
  sol::object ctx_;
};

// Runs `name`'s command function and parses its argv; on `held` (locked by the caller)
// instead of locking, with the phase context hidden.
std::vector<std::string> call_command_fn(pkg *provider,
                                         std::string const &name,
                                         pkg_path_fn pkg_path_of,
                                         std::filesystem::path const &state_root,
                                         lua_State *held) {
  std::string const &id{ provider->cfg->identity };
  if (state_root.empty()) {  // DEFAULT_SHELL's function runs in no package's scratch dir
    throw_runtime_error({ "Product '",
                          name,
                          "' in spec '",
                          id,
                          "' is a command function; this context has no root for its "
                          "pkg_state_dir" });
  }
  auto const dir{ provider_dir(provider, name, pkg_path_of) };
  auto const call{ [&](sol::state_view lua) {
    sol::object const fn{ lua.registry()[ENVY_PRODUCT_COMMANDS_RIDX][name] };
    sol::object const result{
      pkg_env_call(provider, lua, fn, "PRODUCTS['" + name + "'].command", dir, state_root)
    };
    return product_util_parse_command(result, name, id, !dir, "command function's result");
  } };
  if (held) {
    phase_context_hidden const hidden{ held };
    return call(sol::state_view{ held });
  }
  auto const lua_acc{ provider->lua.lock() };
  if (!lua_acc) {
    throw_runtime_error({ "Product '",
                          name,
                          "' provider '",
                          id,
                          "' has no Lua state; its spec did not finish loading" });
  }
  return call(sol::state_view{ *lua_acc });
}

std::string product_what(pkg *provider, std::string const &name) {
  return "Product '" + name + "' in spec '" + provider->cfg->identity + "'";
}

// Whether `holes`, those of `e`, are one `{{name}}` filling it.
bool fills(std::vector<product_placeholder> const &holes, std::string const &e) {
  return holes.size() == 1 && !holes[0].escape() && holes[0].begin == 0 &&
         holes[0].end == e.size();
}

// `e` with each hole replaced by `fill(hole)`.
std::string fill_holes(std::string const &e,
                       std::vector<product_placeholder> const &holes,
                       function_ref<std::string(product_placeholder const &)> fill) {
  std::string out;
  std::size_t at{ 0 };
  for (auto const &h : holes) {
    out.append(e, at, h.begin - at).append(fill(h));
    at = h.end;
  }
  return out.append(e, at);
}

[[noreturn]] void throw_embedded(std::string_view what,
                                 std::string const &name,
                                 std::string const &text) {
  throw_runtime_error({ what,
                        " embeds command product '",
                        name,
                        "' in '",
                        text,
                        "'; a command can only fill a whole element" });
}

struct argv_builder {
  product_render const &render;
  std::unordered_set<std::string> *validated;        // set: check only, each command once
  std::vector<std::pair<pkg *, std::string>> stack;  // products being rendered: cycles
  std::vector<std::string> out;
  std::string program;  // the product that rendered out[0]

  // `from`: the product whose text `arg` is; empty for a COMMANDS literal.
  void push(std::string arg, std::string_view what, std::string const &from) {
    if (arg.find('\0') != std::string::npos) {
      throw_runtime_error(
          { what,
            " renders an argument holding a NUL, which no program receives intact" });
    }
    if (out.empty()) { program = from; }
    out.push_back(std::move(arg));
  }

  // The package providing `name` for `provider`'s product `of`; throws if none.
  pkg *owner(pkg *provider, std::string const &of, std::string const &name) {
    if (pkg *const q{ render.owner ? render.owner(provider, name)
                                   : product_util_owner(provider, name) }) {
      return q;
    }
    throw_runtime_error({ "Product '",
                          of,
                          "' in spec '",
                          provider->cfg->identity,
                          "' runs '{{",
                          name,
                          "}}', but nothing in its dependency closure provides '",
                          name,
                          "'" });
  }

  std::string leaf(pkg *provider, std::string const &name) const {
    return render.leaf ? render.leaf(provider, name)
                       : path_value(provider, name, render.pkg_path, utf8_preferred);
  }

  void append(pkg *provider, std::string const &name) {
    envy::visit(match{ [&](std::string const &) {
                        push(leaf(provider, name), product_what(provider, name), name);
                      },
                       [&](std::vector<std::string> const &argv) {
                         walk(provider, name, [&] { return argv; });
                       },
                       [&](product_command_fn) {
                         walk(provider, name, [&] {
                           lua_State *const held{ provider == render.held_pkg ? render.held
                                                                              : nullptr };
                           return call_command_fn(provider,
                                                  name,
                                                  render.pkg_path,
                                                  render.state_root,
                                                  held);
                         });
                       } },
                entry_of(provider, name).value);
  }

  // One argv element: exactly `{{x}}` splices x (a command's argv, a path's value);
  // anything else is text(). `owner_of` throws for a name nothing provides.
  void element(std::string const &e,
               function_ref<pkg *(std::string const &name)> owner_of,
               std::string_view what,
               std::string const &from) {
    auto const holes{ product_util_placeholders(e) };
    if (fills(holes, e)) {
      append(owner_of(holes[0].name), holes[0].name);
      return;
    }
    text(e, holes, owner_of, what, from);
  }

  // `e` with each hole a path product's value, pushed as one argument.
  void text(std::string const &e,
            std::vector<product_placeholder> const &holes,
            function_ref<pkg *(std::string const &name)> owner_of,
            std::string_view what,
            std::string const &from) {
    push(fill_holes(e,
                    holes,
                    [&](product_placeholder const &h) {
                      if (h.escape()) { return h.literal; }
                      pkg *const q{ owner_of(h.name) };
                      if (entry_of(q, h.name).is_command()) {
                        throw_embedded(what, h.name, e);
                      }
                      return leaf(q, h.name);
                    }),
         what,
         from);
  }

  // A command's elements, asked of `argv_of` only once the walk is known to be needed.
  void walk(pkg *provider,
            std::string const &name,
            function_ref<std::vector<std::string>()> argv_of) {
    if (validated && validated->contains(validated_key(provider, name))) { return; }

    std::pair<pkg *, std::string> self{ provider, name };
    if (std::ranges::find(stack, self) != stack.end()) {
      std::string chain;
      for (auto const &[_, n] : stack) { chain += n + " -> "; }
      throw_runtime_error({ "Product '",
                            name,
                            "' in spec '",
                            provider->cfg->identity,
                            "' is a command cycle: ",
                            chain,
                            name });
    }
    stack.push_back(std::move(self));

    std::string const what{ product_what(provider, name) };
    auto const owner_of{ [&](std::string const &n) { return owner(provider, name, n); } };
    for (auto const &e : argv_of()) { element(e, owner_of, what, name); }
    stack.pop_back();
    if (validated) { validated->insert(validated_key(provider, name)); }
  }
};

// Whether `program` names `supplier`'s own bin-dir file, which runs the product again: in
// any case, as APFS and NTFS look names up; a Windows shim answers to 'python.exe' too.
bool names_own_file(std::string_view program, std::string_view supplier) {
#ifdef _WIN32
  constexpr std::string_view kExe{ ".exe" };
  if (program.size() == supplier.size() + kExe.size() &&
      util_iequals_ascii(program.substr(supplier.size()), kExe)) {
    program.remove_suffix(kExe.size());
  }
#endif
  return util_iequals_ascii(program, supplier);
}

}  // namespace

std::string product_util_resolve(pkg *provider,
                                 std::string const &product_name,
                                 pkg_path_fn pkg_path) {
  if (!provider) {
    throw_runtime_error({ "Product '", product_name, "' has no provider" });
  }
  return path_value(provider,
                    product_name,
                    pkg_path ? pkg_path : pkg_path_fn{ kInstalled },
                    util_normalized_path);
}

std::string product_util_path_utf8(pkg *provider,
                                   std::string const &name,
                                   pkg_path_fn pkg_path) {
  return path_value(provider, name, pkg_path, utf8_preferred);
}

bool product_util_is_command(pkg *provider, std::string const &name) {
  std::lock_guard const deps_lock(provider->deps_mutex);
  auto const it{ provider->products.find(name) };
  return it != provider->products.end() && it->second.is_command();
}

bool product_util_key_char(char c) {
  return c > 0x20 && c < 0x7f && c != '"' && c != '\'' && c != '$' && c != '`' &&
         c != '%' && c != '\\' && c != '!' && c != '{' && c != '}';
}

std::optional<std::string> product_util_bin_name_error(std::string_view name) {
  if (name.empty()) { return "is empty"; }
  if (!std::ranges::all_of(name, product_util_key_char)) {
    return "contains shell-unsafe character";
  }
  // On every host: a bin dir is committed, and Windows checks it out. ':' names a stream
  // or, after one letter, a drive -- a path out of the dir.
  if (name.find_first_of(":<>|?*") != std::string_view::npos) {
    return "contains a character Windows file names forbid";
  }
  // A device whatever follows its first '.': 'nul.txt' opens NUL too.
  std::string_view const stem{ name.substr(0, name.find('.')) };
  auto const is{ [&](std::string_view dev) {
    return util_iequals_ascii(stem.substr(0, 3), dev);
  } };
  if ((stem.size() == 3 && (is("con") || is("prn") || is("aux") || is("nul"))) ||
      (stem.size() == 4 && stem[3] >= '0' && stem[3] <= '9' && (is("com") || is("lpt")))) {
    return "is the Windows device '" + std::string{ stem } + "'";
  }
  // tool.exe is tool's Windows shim; tool.bat its script before the shim, which install
  // prunes. A POSIX script so named would be taken for either.
  for (std::string_view const ext : { ".exe", ".bat" }) {
    if (name.size() > ext.size() &&
        util_iequals_ascii(name.substr(name.size() - ext.size()), ext)) {
      return "ends in '" + std::string{ ext } +
             "', the bin-dir name of another product's Windows file";
    }
  }
  if (name.starts_with('-')) { return "starts with '-', which envy reads as an option"; }
  if (name.find('/') != std::string_view::npos) { return "names a path"; }
  if (name.ends_with('.')) { return "ends in '.', which Windows drops"; }
  if (util_iequals_ascii(name, "envy")) { return "is the launcher's name"; }
  if (util_iequals_ascii(name, "envy.lua")) {  // replacing it, or ahead of it
    return "is envy.lua, which the upward walk takes for a manifest";
  }
  // POSIX bin scripts, the launcher and a bash COMMANDS string all start `env bash`, which
  // the bin dir ahead on PATH would answer with this entry, forever -- spelled any way
  // where the file system folds case, as macOS's and Windows' do.
  if (util_iequals_ascii(name, "bash")) {
    return "is bash, which every POSIX bin script starts through PATH; declare it with "
           "script = false and run it as {{bash}}";
  }
  if (name.starts_with(kUtilTempPrefix)) {  // the sweep never touches these
    return "starts with '" + std::string{ kUtilTempPrefix } +
           "', reserved for envy's temp files";
  }
  return std::nullopt;
}

std::vector<product_placeholder> product_util_placeholders(std::string_view text) {
  constexpr auto npos{ std::string_view::npos };
  auto const line_of{ [&](std::size_t at) {  // the line holding `at`, for messages
    std::size_t const b{ text.find_last_of("\r\n", at) };
    std::size_t const start{ b == npos ? 0 : b + 1 };
    return text.substr(start, text.find_first_of("\r\n", at) - start);
  } };
  auto const close_of{ [&](std::size_t at) {  // end of the matching `}}` on the line
    for (std::size_t i{ at }, depth{ 0 };
         i < text.size() && text[i] != '\n' && text[i] != '\r';) {
      if (text.substr(i, 2) == "{{") {
        ++depth;
        i += 2;
      } else if (text.substr(i, 2) == "}}") {
        i += 2;
        if (--depth == 0) { return i; }
      } else {
        ++i;
      }
    }
    return npos;
  } };

  std::vector<product_placeholder> out;
  for (std::size_t at{ text.find("{{") }; at != npos; at = text.find("{{", at)) {
    at += (std::min(text.find_first_not_of('{', at), text.size()) - at) % 2;  // odd run
    std::size_t const close{ close_of(at) };
    if (close == npos) {
      throw_runtime_error(
          { "unterminated '{{' in '", line_of(at), "'; a placeholder ends on its line" });
    }
    std::string_view const inner{ [&] {
      std::string_view v{ text.substr(at + 2, close - at - 4) };
      v.remove_prefix(std::min(v.find_first_not_of(" \t"), v.size()));
      return v.substr(0, v.find_last_not_of(" \t") + 1);
    }() };
    if (inner.empty()) {
      throw_runtime_error({ "empty placeholder in '",
                            line_of(at),
                            "'; write '{{{{}}}}' for the braces themselves" });
    }
    if (inner.size() >= 4 && inner.starts_with("{{") && inner.ends_with("}}")) {
      out.push_back(
          { .name = {}, .literal = std::string{ inner }, .begin = at, .end = close });
    } else if (std::ranges::all_of(inner, product_util_key_char)) {
      out.push_back(
          { .name = std::string{ inner }, .literal = {}, .begin = at, .end = close });
    } else {
      throw_runtime_error({ "'",
                            text.substr(at, close - at),
                            "' names no product; write '{{",
                            text.substr(at, close - at),
                            "}}' for the braces themselves" });
    }
    at = close;
  }
  return out;
}

namespace {

// product_util_offers under `p`'s lock.
bool offers(pkg const &p, std::string const &name) {
  auto const it{ p.products.find(name) };
  return it != p.products.end() &&
         it->second.admits(platform::host(), p.resolved_platforms);
}

}  // namespace

bool product_util_offers(pkg *p, std::string const &name) {
  std::lock_guard const deps_lock(p->deps_mutex);
  return offers(*p, name);
}

pkg *product_util_closure_provider(pkg *root, std::string const &name, bool any_platform) {
  std::vector<pkg *> work{ root };
  std::unordered_set<pkg const *> visited{ root };

  while (!work.empty()) {
    pkg *const p{ work.back() };
    work.pop_back();

    std::lock_guard const deps_lock(p->deps_mutex);
    if (any_platform ? p->products.contains(name) : offers(*p, name)) { return p; }
    for (auto const &[_, dep_info] : p->dependencies) {
      if (visited.insert(dep_info.p).second) { work.push_back(dep_info.p); }
    }
  }

  return nullptr;
}

pkg *product_util_owner(pkg *consumer, std::string const &name) {
  auto const [pinned, via_fallback]{ [&]() -> std::pair<pkg *, bool> {
    std::lock_guard const deps_lock(consumer->deps_mutex);
    auto const it{ consumer->product_dependencies.find(name) };
    if (it == consumer->product_dependencies.end() || !it->second.provider) {
      return { nullptr, false };
    }
    pkg *const p{ it->second.provider };
    return { p, std::ranges::any_of(consumer->weak_references, [&](auto const &wr) {
               return wr.is_product && wr.fallback && wr.query == name && wr.resolved == p;
             }) };
  }() };
  if (!pinned) { return product_util_closure_provider(consumer, name); }
  if (via_fallback) { return product_util_closure_provider(pinned, name); }
  if (product_util_offers(pinned, name)) { return pinned; }
  if (entry_declared(pinned, name)) { return nullptr; }
  throw_runtime_error(  // as entry_of words it: the pin names the provider
      { "Product '", name, "' not found in provider '", pinned->cfg->identity, "'" });
}

std::vector<std::string> product_util_parse_argv(
    sol::object const &obj,
    function_ref<void(std::string_view why)> fail) {
  if (obj.get_type() != sol::type::table) { fail("must be a list of strings"); }
  sol::table const t{ obj.as<sol::table>() };
  std::size_t entries{ 0 };
  std::size_t last{ 0 };  // not `#t`, which stops at whichever hole it likes
  for (auto const &kv : t) {
    if (!kv.first.is<std::size_t>() || !kv.second.is<std::string>()) {
      fail("must be a list of strings");
    }
    ++entries;
    last = std::max(last, kv.first.as<std::size_t>());
  }
  if (entries != last) { fail("must not have holes"); }

  std::vector<std::string> out;
  out.reserve(entries);
  for (std::size_t i{ 1 }; i <= entries; ++i) {
    std::string s{ t.get<std::string>(i) };
    try {
      product_util_placeholders(s);
    } catch (std::exception const &e) { fail(e.what()); }
    out.push_back(std::move(s));
  }
  if (out.empty() || out.front().empty()) {
    fail("must be a non-empty list starting with a program");
  }
  return out;
}

std::vector<std::string> product_util_parse_command(sol::object const &obj,
                                                    std::string const &key,
                                                    std::string const &id,
                                                    bool user_managed,
                                                    std::string_view what) {
  auto const fail{ [&](std::string_view why) {
    throw_runtime_error(
        { "PRODUCTS entry '", key, "' ", what, " ", why, " in spec '", id, "'" });
  } };
  auto out{ product_util_parse_argv(obj, fail) };
  // A literal relative program anchors at the project root, in `bin` and phases alike, but
  // a cache-managed spec's own programs are pkg_dir's: it must join them to pkg_dir.
  std::filesystem::path const program{ out.front() };
  if (!user_managed &&
      std::ranges::all_of(product_util_placeholders(out.front()),
                          [](product_placeholder const &h) { return h.escape(); }) &&
      program.has_parent_path() && !program.has_root_directory()) {  // `/usr/bin/env`
                                                                     // on Windows too
    fail("starts with relative path '" + out.front() +
         "'; join it to a command function's pkg_dir");
  }
  return out;
}

std::vector<std::string> product_util_argv(pkg *provider,
                                           std::string const &name,
                                           product_render const &render,
                                           std::string *program) {
  if (!provider) { throw_runtime_error({ "Product '", name, "' has no provider" }); }
  argv_builder b{ .render = render,
                  .validated = nullptr,
                  .stack = {},
                  .out = {},
                  .program = {} };
  b.append(provider, name);
  if (program) { *program = std::move(b.program); }
  return std::move(b.out);
}

std::optional<std::string> product_util_whole_element(std::string const &element) {
  auto holes{ product_util_placeholders(element) };
  return fills(holes, element) ? std::optional{ std::move(holes[0].name) } : std::nullopt;
}

void product_util_check_text(std::string const &text,
                             function_ref<bool(std::string const &name)> is_command,
                             std::string_view what) {
  for (auto const &h : product_util_placeholders(text)) {
    if (!h.escape() && is_command(h.name)) { throw_embedded(what, h.name, text); }
  }
  if (text.find('\0') != std::string::npos) {
    throw_runtime_error({ what, " holds a NUL" });
  }
}

namespace {

// A COMMANDS owner: the host graph's provider of a name, or an error naming `what`.
auto project_owner(function_ref<pkg *(std::string const &name)> owner,
                   std::string_view what) {
  return [=](std::string const &name) {
    if (pkg *const q{ owner(name) }) { return q; }
    throw_runtime_error({ what,
                          " runs '{{",
                          name,
                          "}}', but no package on this host provides '",
                          name,
                          "'" });
  };
}

}  // namespace

std::string product_util_render_text(std::string const &text,
                                     function_ref<pkg *(std::string const &name)> owner,
                                     product_render const &render,
                                     std::string_view what) {
  argv_builder b{ .render = render,
                  .validated = nullptr,
                  .stack = {},
                  .out = {},
                  .program = {} };
  auto const owner_of{ project_owner(owner, what) };
  b.text(text, product_util_placeholders(text), owner_of, what, {});
  return std::move(b.out.front());
}

std::vector<std::string> product_util_render_elements(
    std::vector<std::string> const &elements,
    function_ref<pkg *(std::string const &name)> owner,
    product_render const &render,
    std::string_view what,
    std::string *program) {
  argv_builder b{ .render = render,
                  .validated = nullptr,
                  .stack = {},
                  .out = {},
                  .program = {} };
  auto const owner_of{ project_owner(owner, what) };
  for (auto const &e : elements) { b.element(e, owner_of, what, {}); }
  if (program) { *program = std::move(b.program); }
  return std::move(b.out);
}

void product_util_validate(pkg *provider,
                           std::string const &name,
                           std::filesystem::path const &state_root,
                           std::unordered_set<std::string> &validated) {
  product_render const render{ .pkg_path = kPredicted,
                               .state_root = state_root,
                               .leaf = kNoLeaf };
  argv_builder b{ .render = render,
                  .validated = &validated,
                  .stack = {},
                  .out = {},
                  .program = {} };
  b.append(provider, name);
}

std::vector<std::string> product_util_run_argv(pkg *provider,
                                               std::string const &name,
                                               std::filesystem::path const &state_root,
                                               std::string *program) {
  return product_util_argv(provider,
                           name,
                           { .pkg_path = kInstalled, .state_root = state_root },
                           program);
}

std::vector<std::string> product_util_predict_argv(
    pkg *provider,
    std::string const &name,
    std::filesystem::path const &state_root) {
  return product_util_argv(provider,
                           name,
                           { .pkg_path = kPredicted, .state_root = state_root });
}

std::vector<std::string> product_util_predict_function(
    pkg *provider,
    std::string const &name,
    std::filesystem::path const &state_root) {
  if (!provider) { throw_runtime_error({ "Product '", name, "' has no provider" }); }
  return call_command_fn(provider, name, kPredicted, state_root, nullptr);
}

void product_util_check_payload(pkg *p,
                                std::filesystem::path const &pkg_dir,
                                bool produced,
                                std::filesystem::path const &state_root,
                                lua_State *held) {
  auto const here{ [&] {  // copy: no deps_mutex across Lua; sorted for stable errors
    std::vector<std::pair<std::string, product_value>> out;
    std::lock_guard const deps_lock(p->deps_mutex);
    for (auto const &[name, entry] : p->products) {
      if (entry.admits(platform::host(), p->resolved_platforms)) {
        out.emplace_back(name, entry.value);
      }
    }
    util_sort(out, [](auto const &a, auto const &b) { return a.first < b.first; });
    return out;
  }() };

  // A glob or a path list (`-cp lib/*`, `a.jar:b.jar`) is no one file to find.
#ifdef _WIN32
  constexpr char kNotOnePath[]{ "*?[;" };
#else
  constexpr char kNotOnePath[]{ "*?[:" };
#endif
  auto const pkg_path{ [&](pkg *) { return pkg_dir; } };
  std::string const dir{ util_path_with_separator(pkg_dir) };  // as a command fn gets it
  std::string errors;
  // `utf8`, the path as consumers get it, must exist; `what` names it as the spec did.
  auto const check{
    [&](std::string const &name, std::string const &what, std::string const &utf8) {
      namespace fs = std::filesystem;
      std::error_code ec;
      fs::file_status const st{ produced ? fs::status(util_path_from_utf8(utf8), ec)
                                         : fs::file_status{ fs::file_type::not_found } };
      if (fs::exists(st)) { return; }
      errors += errors.empty() ? "" : "\n";
      errors += p->cfg->identity + ": product '" + name + "' " + what +
                (st.type() == fs::file_type::not_found
                     ? std::string{ ", which INSTALL did not produce" }
                     : ": " + ec.message());
    }
  };
  // An argument as rendered, escapes decoded; nullopt when it names a product.
  auto const rendered{ [](std::string const &arg) -> std::optional<std::string> {
    auto const holes{ product_util_placeholders(arg) };
    if (!std::ranges::all_of(holes, &product_placeholder::escape)) { return std::nullopt; }
    return fill_holes(arg, holes, [](product_placeholder const &h) { return h.literal; });
  } };
  for (auto const &[name, value] : here) {
    envy::visit(
        match{ [&](std::string const &path) {
                check(name, "names " + path, product_util_path_utf8(p, name, pkg_path));
              },
               [](std::vector<std::string> const &) {},  // pkg/ only via {{x}}
               [&](product_command_fn) {
                 for (auto const &arg :
                      call_command_fn(p, name, pkg_path, state_root, held)) {
                   auto const text{ rendered(arg) };
                   if (!text || !text->starts_with(dir)) { continue; }
                   std::string const rel{ text->substr(dir.size()) };
                   if (rel.find_first_of(kNotOnePath) == std::string::npos) {
                     check(name, "runs <pkg>/" + rel, *text);
                   }
                 }
               } },
        value);
  }
  if (!errors.empty()) { throw_runtime_error({ errors }); }
}

std::optional<std::string> product_util_find_program(
    std::string const &program,
    std::initializer_list<std::string_view> owners,
    std::filesystem::path const &root,
    std::string const &path_list,
    std::filesystem::path const &base) {
  if (std::filesystem::path const named{ util_path_from_utf8(program) };
      named.has_parent_path()) {
    return named.is_absolute() ? program : util_path_to_utf8(root / named);
  }
  bool const own{ std::ranges::any_of(owners, [&](std::string_view o) {
    return names_own_file(program, o);
  }) };
  // Any project's: two that each skipped only their own would run each other forever.
  auto const skip{ [own](std::filesystem::path const &found) {
    return own && bootstrap_is_envy_managed(found);
  } };
  auto const found{
    shell_find_executable(util_path_from_utf8(program).string(), path_list, base, skip)
  };
  return found ? std::optional{ util_path_to_utf8(*found) } : std::nullopt;
}

}  // namespace envy
