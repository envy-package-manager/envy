#include "run_chain.h"

#include "util.h"

#include <algorithm>

namespace envy {

namespace {

// Deeper than any value envy writes; picojson recurses per level, so a hostile value
// nested thousands deep would overflow the stack in parse or in the destructor.
constexpr int kMaxDepth{ 8 };

bool shallow(std::string_view text) {
  int depth{ 0 };
  bool quoted{ false };
  for (size_t i{ 0 }; i < text.size(); ++i) {
    char const ch{ text[i] };
    if (quoted) {
      if (ch == '\\') {
        ++i;
      } else if (ch == '"') {
        quoted = false;
      }
    } else if (ch == '"') {
      quoted = true;
    } else if (ch == '[' || ch == '{') {
      if (++depth > kMaxDepth) { return false; }
    } else if (ch == ']' || ch == '}') {
      --depth;
    }
  }
  return true;
}

constexpr char kLeft[]{ "\nleft" };  // ends the key of names a background call is below

template <typename T>
T parsed_as(std::string_view raw) {
  if (auto v{ run_chain_parse(raw) }; v && v->is<T>()) { return v->get<T>(); }
  return {};
}

bool has(picojson::array const &a, std::string const &s) {
  return std::ranges::any_of(a, [&](picojson::value const &v) {
    return v.is<std::string>() && v.get<std::string>() == s;
  });
}

}  // namespace

std::optional<picojson::value> run_chain_parse(std::string_view raw) {
  if (raw.empty() || !shallow(raw)) { return std::nullopt; }
  picojson::value v;
  std::string err;
  picojson::parse(v, raw.begin(), raw.end(), &err);
  return err.empty() ? std::optional{ std::move(v) } : std::nullopt;
}

std::string run_chain_key(std::filesystem::path const &manifest) {
  return util_normalized_path(util_canonical_path(manifest));
}

std::optional<run_marker> run_chain_installed(std::string_view raw,
                                              std::string const &key,
                                              std::string const &digest) {
  auto const all{ parsed_as<picojson::object>(raw) };
  auto const it{ all.find(key) };
  if (it == all.end() || !it->second.is<picojson::object>()) { return std::nullopt; }
  auto const &entry{ it->second };
  auto const &installed{ entry.get("installed") };
  if (!entry.get("digest").is<std::string>() ||
      entry.get("digest").get<std::string>() != digest ||
      !(installed.is<bool>() || installed.is<picojson::array>())) {
    return std::nullopt;
  }
  run_marker r{ .all = installed.is<bool>() && installed.get<bool>(), .queries = {} };
  if (installed.is<picojson::array>()) {
    for (auto const &q : installed.get<picojson::array>()) {
      if (q.is<std::string>()) { r.queries.push_back(q.get<std::string>()); }
    }
  }
  return r;
}

std::string run_chain_with_installed(std::string_view raw,
                                     std::string const &key,
                                     std::string const &digest,
                                     run_marker const &r) {
  picojson::object entry;
  entry["digest"] = picojson::value{ digest };
  if (r.all) {
    entry["installed"] = picojson::value{ true };
  } else {
    picojson::array qs;
    for (auto const &q : r.queries) { qs.emplace_back(q); }
    entry["installed"] = picojson::value{ std::move(qs) };
  }
  auto all{ parsed_as<picojson::object>(raw) };
  all[key] = picojson::value{ std::move(entry) };
  return picojson::value{ std::move(all) }.serialize();
}

std::optional<default_shell_decl> run_chain_shell(std::string_view raw,
                                                  std::string const &key,
                                                  std::string const &digest) {
  auto const all{ parsed_as<picojson::object>(raw) };
  auto const it{ all.find(key) };
  if (it == all.end() || !it->second.is<picojson::object>()) { return std::nullopt; }
  picojson::value const &entry{ it->second };
  auto const text{ [&](char const *name) {
    auto const &v{ entry.get(name) };
    return v.is<std::string>() ? v.get<std::string>() : std::string{};
  } };
  auto const argv{ [&](char const *name) {
    std::vector<std::string> out;
    if (auto const &v{ entry.get(name) }; v.is<picojson::array>()) {
      for (auto const &arg : v.get<picojson::array>()) { out.push_back(arg.to_str()); }
    }
    return out;
  } };
  if (text("digest") != digest) { return std::nullopt; }
  default_shell_decl shell{ .key = text("key") };
  if (auto file{ argv("file") }; !file.empty()) {
    shell.value = custom_shell{ custom_shell_file{ std::move(file), text("ext") } };
  } else if (auto line{ argv("inline") }; !line.empty()) {
    shell.value = custom_shell{ custom_shell_inline{ std::move(line) } };
  } else if (auto const &choice{ entry.get("builtin") }; choice.is<double>()) {
    shell.value = static_cast<shell_choice>(static_cast<int>(choice.get<double>()));
  } else {
    return std::nullopt;
  }
  return shell;
}

std::string run_chain_with_shell(std::string_view raw,
                                 std::string const &key,
                                 std::string const &digest,
                                 default_shell_decl const &shell) {
  auto const array{ [](std::vector<std::string> const &argv) {
    return picojson::value{ picojson::array{ argv.begin(), argv.end() } };
  } };
  picojson::object entry;
  entry["digest"] = picojson::value{ digest };
  entry["key"] = picojson::value{ shell.key };
  envy::visit(match{ [&](shell_choice c) {
                      entry["builtin"] = picojson::value{ static_cast<double>(c) };
                    },
                     [&](custom_shell_file const &f) {
                       entry["file"] = array(f.argv);
                       entry["ext"] = picojson::value{ f.ext };
                     },
                     [&](custom_shell_inline const &i) {
                       entry["inline"] = array(i.argv);
                     } },
              shell_resolve_default(&shell.value));
  auto all{ parsed_as<picojson::object>(raw) };
  all[key] = picojson::value{ std::move(entry) };
  return picojson::value{ std::move(all) }.serialize();
}

bool run_marker_covers(std::optional<run_marker> const &have, run_marker const &want) {
  return have &&
         (have->all || (!want.all && std::ranges::all_of(want.queries, [&](auto &q) {
            return std::ranges::find(have->queries, q) != have->queries.end();
          })));
}

run_marker run_marker_merged(std::optional<run_marker> have, run_marker const &want) {
  if (!have) { return want; }
  have->all = have->all || want.all;
  for (auto const &q : want.queries) {
    if (std::ranges::find(have->queries, q) == have->queries.end()) {
      have->queries.push_back(q);
    }
  }
  return *have;
}

bool run_chain_running(std::string_view raw,
                       std::string const &key,
                       std::string const &name) {
  auto const all{ parsed_as<picojson::object>(raw) };
  auto const it{ all.find(key) };
  return it != all.end() && it->second.is<picojson::array>() &&
         has(it->second.get<picojson::array>(), name);
}

std::string run_chain_with_running(std::string_view raw,
                                   std::string const &key,
                                   std::string const &name) {
  auto all{ parsed_as<picojson::object>(raw) };
  auto &names{ all[key] };
  if (!names.is<picojson::array>()) { names = picojson::value{ picojson::array{} }; }
  if (!has(names.get<picojson::array>(), name)) {
    names.get<picojson::array>().emplace_back(name);
  }
  if (auto const left{ all.find(key + kLeft) };  // this run of it waits, whatever one did
      left != all.end() && left->second.is<picojson::array>()) {
    std::erase_if(left->second.get<picojson::array>(), [&](picojson::value const &v) {
      return v.is<std::string>() && v.get<std::string>() == name;
    });
  }
  return picojson::value{ std::move(all) }.serialize();
}

std::string run_chain_with_left(std::string_view raw) {
  auto const all{ parsed_as<picojson::object>(raw) };
  auto marked{ all };
  for (auto const &[key, names] : all) {
    if (!key.ends_with(kLeft)) { marked[key + kLeft] = names; }
  }
  return picojson::value{ std::move(marked) }.serialize();
}

bool run_chain_left(std::string_view raw,
                    std::string const &key,
                    std::string const &name) {
  return run_chain_running(raw, key + kLeft, name);
}

bool run_chain_installing(std::string_view raw, std::string const &key) {
  return has(parsed_as<picojson::array>(raw), key);
}

std::string run_chain_with_installing(std::string_view raw, std::string const &key) {
  auto keys{ parsed_as<picojson::array>(raw) };
  if (!has(keys, key)) { keys.emplace_back(key); }
  return picojson::value{ std::move(keys) }.serialize();
}

}  // namespace envy
