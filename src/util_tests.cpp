#include "util.h"

#include "platform.h"

#include "doctest.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

std::filesystem::path make_temp_path(char const *tag) {
  static std::atomic<int> counter{ 0 };
  auto const id = counter.fetch_add(1, std::memory_order_relaxed);
  auto base{ std::filesystem::temp_directory_path() };
  return base / ("envy-util-test-" + std::string(tag) + "-" + std::to_string(id));
}

void write_dummy_file(std::filesystem::path const &path) {
  std::ofstream out{ path };
  out << "envy-test";
}

}  // namespace

TEST_CASE("match with std::variant of int and string") {
  using var_t = std::variant<int, std::string>;

  var_t v1{ 42 };
  var_t v2{ std::string("hello") };

  auto result1{ envy::visit(
      envy::match{ [](int x) { return x * 2; },
                   [](std::string const &s) { return static_cast<int>(s.size()); } },
      v1) };

  auto result2{ envy::visit(
      envy::match{ [](int x) { return x * 2; },
                   [](std::string const &s) { return static_cast<int>(s.size()); } },
      v2) };

  CHECK(result1 == 84);
  CHECK(result2 == 5);
}

TEST_CASE("match with different return types") {
  using var_t = std::variant<int, double>;

  var_t v1{ 42 };
  var_t v2{ 3.14 };

  auto result1{ envy::visit(envy::match{ [](int x) { return std::to_string(x); },
                                         [](double d) { return std::to_string(d); } },
                            v1) };

  auto result2{ envy::visit(envy::match{ [](int x) { return std::to_string(x); },
                                         [](double d) { return std::to_string(d); } },
                            v2) };

  CHECK(result1 == "42");
  CHECK(result2 == "3.140000");
}

TEST_CASE("match with three alternatives") {
  using var_t = std::variant<int, double, std::string>;

  var_t v1{ 42 };
  var_t v2{ 3.14 };
  var_t v3{ std::string("test") };

  auto visitor{ envy::match{ [](int x) { return 1; },
                             [](double) { return 2; },
                             [](std::string const &) { return 3; } } };

  CHECK(envy::visit(visitor, v1) == 1);
  CHECK(envy::visit(visitor, v2) == 2);
  CHECK(envy::visit(visitor, v3) == 3);
}

TEST_CASE("match with capturing lambdas") {
  using var_t = std::variant<int, double>;

  int multiplier{ 10 };
  double divisor{ 2.0 };

  var_t v1{ 5 };
  var_t v2{ 10.0 };

  auto visitor{ envy::match{ [&](int x) { return x * multiplier; },
                             [&](double d) { return static_cast<int>(d / divisor); } } };

  CHECK(envy::visit(visitor, v1) == 50);
  CHECK(envy::visit(visitor, v2) == 5);
}

TEST_CASE("match with void return") {
  using var_t = std::variant<int, std::string>;

  int int_count{};
  int string_count{};

  var_t v1{ 42 };
  var_t v2{ std::string("test") };

  auto counter{ envy::match{ [&](int) { ++int_count; },
                             [&](std::string const &) { ++string_count; } } };

  envy::visit(counter, v1);
  envy::visit(counter, v2);
  envy::visit(counter, v1);

  CHECK(int_count == 2);
  CHECK(string_count == 1);
}

// Hex conversion tests

TEST_CASE("util_bytes_to_hex converts empty input") {
  std::string result = envy::util_bytes_to_hex("", 0);
  CHECK(result.empty());
}

TEST_CASE("util_bytes_to_hex converts single byte") {
  unsigned char data[] = { 0xab };
  std::string result = envy::util_bytes_to_hex(data, 1);
  CHECK(result == "ab");
}

TEST_CASE("util_bytes_to_hex converts multiple bytes") {
  unsigned char data[] = { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef };
  std::string result = envy::util_bytes_to_hex(data, 8);
  CHECK(result == "0123456789abcdef");
}

TEST_CASE("util_bytes_to_hex produces lowercase") {
  unsigned char data[] = { 0xff, 0xaa, 0xbb, 0xcc };
  std::string result = envy::util_bytes_to_hex(data, 4);
  CHECK(result == "ffaabbcc");
}

TEST_CASE("util_bytes_to_hex handles zero bytes") {
  unsigned char data[] = { 0x00, 0x00, 0x00 };
  std::string result = envy::util_bytes_to_hex(data, 3);
  CHECK(result == "000000");
}

TEST_CASE("util_bytes_to_hex handles all byte values") {
  unsigned char data[256];
  for (int i = 0; i < 256; ++i) { data[i] = static_cast<unsigned char>(i); }
  std::string result = envy::util_bytes_to_hex(data, 256);
  CHECK(result.size() == 512);
  // Spot check a few values
  CHECK(result.substr(0, 2) == "00");
  CHECK(result.substr(2, 2) == "01");
  CHECK(result.substr(254, 2) == "7f");
  CHECK(result.substr(510, 2) == "ff");
}

TEST_CASE("util_hex_to_bytes converts empty string") {
  auto result = envy::util_hex_to_bytes("");
  CHECK(result.empty());
}

TEST_CASE("util_hex_to_bytes converts single byte lowercase") {
  auto result = envy::util_hex_to_bytes("ab");
  REQUIRE(result.size() == 1);
  CHECK(result[0] == 0xab);
}

TEST_CASE("util_hex_to_bytes converts single byte uppercase") {
  auto result = envy::util_hex_to_bytes("AB");
  REQUIRE(result.size() == 1);
  CHECK(result[0] == 0xab);
}

TEST_CASE("util_hex_to_bytes converts single byte mixed case") {
  auto result = envy::util_hex_to_bytes("Ab");
  REQUIRE(result.size() == 1);
  CHECK(result[0] == 0xab);
}

TEST_CASE("util_hex_to_bytes converts multiple bytes") {
  auto result = envy::util_hex_to_bytes("0123456789abcdef");
  REQUIRE(result.size() == 8);
  CHECK(result[0] == 0x01);
  CHECK(result[1] == 0x23);
  CHECK(result[2] == 0x45);
  CHECK(result[3] == 0x67);
  CHECK(result[4] == 0x89);
  CHECK(result[5] == 0xab);
  CHECK(result[6] == 0xcd);
  CHECK(result[7] == 0xef);
}

TEST_CASE("util_hex_to_bytes handles zero bytes") {
  auto result = envy::util_hex_to_bytes("000000");
  REQUIRE(result.size() == 3);
  CHECK(result[0] == 0x00);
  CHECK(result[1] == 0x00);
  CHECK(result[2] == 0x00);
}

TEST_CASE("util_hex_to_bytes handles all uppercase") {
  auto result = envy::util_hex_to_bytes("FFAABBCC");
  REQUIRE(result.size() == 4);
  CHECK(result[0] == 0xff);
  CHECK(result[1] == 0xaa);
  CHECK(result[2] == 0xbb);
  CHECK(result[3] == 0xcc);
}

TEST_CASE("util_hex_to_bytes throws on odd length") {
  CHECK_THROWS_WITH(envy::util_hex_to_bytes("a"),
                    "util_hex_to_bytes: hex string must have even length, got 1");
  CHECK_THROWS_WITH(envy::util_hex_to_bytes("abc"),
                    "util_hex_to_bytes: hex string must have even length, got 3");
}

TEST_CASE("util_hex_to_bytes throws on invalid character") {
  CHECK_THROWS_WITH(envy::util_hex_to_bytes("ag"),
                    "util_hex_to_bytes: invalid character at position 1");
  CHECK_THROWS_WITH(envy::util_hex_to_bytes("0z"),
                    "util_hex_to_bytes: invalid character at position 1");
  CHECK_THROWS_WITH(envy::util_hex_to_bytes("!0"),
                    "util_hex_to_bytes: invalid character at position 0");
  CHECK_THROWS_WITH(envy::util_hex_to_bytes(" 0"),
                    "util_hex_to_bytes: invalid character at position 0");
}

TEST_CASE("util_bytes_to_hex and util_hex_to_bytes round-trip") {
  unsigned char original[] = { 0x00, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xff };
  std::string hex = envy::util_bytes_to_hex(original, 9);
  auto recovered = envy::util_hex_to_bytes(hex);
  REQUIRE(recovered.size() == 9);
  CHECK(std::memcmp(original, recovered.data(), 9) == 0);
}

TEST_CASE("util_hex_to_bytes and util_bytes_to_hex round-trip") {
  std::string original_hex = "0123456789abcdefABCDEF";
  auto bytes = envy::util_hex_to_bytes(original_hex);
  std::string recovered_hex = envy::util_bytes_to_hex(bytes.data(), bytes.size());
  // Result should be lowercase
  CHECK(recovered_hex == "0123456789abcdefabcdef");
}

TEST_CASE("envy::visit dispatches on the held alternative") {
  std::variant<int, std::string, double> v{ std::string{ "abc" } };
  auto const describe{ envy::match{ [](int) { return 'i'; },
                                    [](std::string const &) { return 's'; },
                                    [](double) { return 'd'; } } };
  CHECK(envy::visit(describe, v) == 's');
  v = 2.5;
  CHECK(envy::visit(describe, v) == 'd');
  v = 7;
  CHECK(envy::visit(describe, v) == 'i');
}

constexpr std::variant<int, double> kConstexprVariant{ 2.5 };  // visits at compile time
static_assert(envy::visit(envy::match{ [](int) { return 'i'; },
                                       [](double) { return 'd'; } },
                          kConstexprVariant) == 'd');

TEST_CASE("envy::visit returns references and moves from rvalue variants") {
  std::variant<int, std::string> v{ std::string{ "keep" } };
  std::string &ref{ envy::visit(
      envy::match{ [](int &) -> std::string & { throw std::logic_error("int"); },
                   [](std::string &s) -> std::string & { return s; } },
      v) };
  ref += "!";
  CHECK(std::get<std::string>(v) == "keep!");

  std::string const taken{ envy::visit(
      envy::match{ [](int &&) { return std::string{}; },
                   [](std::string &&s) { return std::move(s); } },
      std::move(v)) };
  CHECK(taken == "keep!");
}

TEST_CASE("envy::visit throws bad_variant_access on a valueless variant") {
  struct boom {
    boom() = default;
    boom(boom const &) { throw std::runtime_error("copy"); }
  };
  std::variant<int, boom> v{ 1 };
  boom const b;
  CHECK_THROWS(v.emplace<boom>(b));
  REQUIRE(v.valueless_by_exception());
  CHECK_THROWS_AS(envy::visit([](auto const &) {}, v), std::bad_variant_access);
}

TEST_CASE("util_sort orders by operator< by default") {
  std::vector<std::string> v{ "pear", "apple", "fig", "banana" };
  envy::util_sort(v);
  CHECK(v == std::vector<std::string>{ "apple", "banana", "fig", "pear" });
}

TEST_CASE("util_sort keeps equal keys in their original order") {
  std::vector<std::pair<int, char>> v{ { 2, 'a' }, { 1, 'b' }, { 2, 'c' },
                                       { 1, 'd' }, { 0, 'e' }, { 2, 'f' } };
  envy::util_sort(v, [](auto const &a, auto const &b) { return a.first < b.first; });
  std::string order;
  for (auto const &[k, c] : v) { order += c; }
  CHECK(order == "ebdacf");
}

TEST_CASE("util_sort handles empty, single, and reverse-sorted input") {
  std::vector<int> empty;
  envy::util_sort(empty);
  CHECK(empty.empty());
  std::vector<int> one{ 7 };
  envy::util_sort(one);
  CHECK(one == std::vector<int>{ 7 });
  std::vector<int> rev{ 5, 4, 3, 2, 1, 0 };
  envy::util_sort(rev);
  CHECK(rev == std::vector<int>{ 0, 1, 2, 3, 4, 5 });
  envy::util_sort(rev, [](int a, int b) { return a > b; });
  CHECK(rev == std::vector<int>{ 5, 4, 3, 2, 1, 0 });
}

TEST_CASE("function_ref calls the referenced callable with its captures") {
  int total{ 0 };
  auto add{ [&total](int n) { total += n; } };
  envy::function_ref<void(int)> const ref{ add };
  REQUIRE(ref);
  ref(3);
  ref(4);
  CHECK(total == 7);
}

TEST_CASE("function_ref is empty by default and when bound to an empty std::function") {
  CHECK_FALSE(envy::function_ref<void()>{});
  std::function<void()> const none;
  CHECK_FALSE(envy::function_ref<void()>{ none });
  std::function<int()> const some{ [] { return 42; } };
  envy::function_ref<int()> const ref{ some };
  REQUIRE(ref);
  CHECK(ref() == 42);
}

namespace {
int forty_two() { return 42; }
}  // namespace

TEST_CASE("function_ref binds function pointers, null or not, and captureless lambdas") {
  int (*const null_fn)(){ nullptr };
  CHECK_FALSE(envy::function_ref<int()>{ null_fn });
  int (*const fn)(){ &forty_two };
  envy::function_ref<int()> const from_fn{ fn };
  REQUIRE(from_fn);
  CHECK(from_fn() == 42);
  auto const captureless{ [] { return 7; } };  // converts to bool only via a fn pointer
  envy::function_ref<int()> const from_lambda{ captureless };
  REQUIRE(from_lambda);
  CHECK(from_lambda() == 7);
}

TEST_CASE("function_ref with a void signature discards a callable's result") {
  int calls{ 0 };
  auto const counted{ [&calls] { return ++calls; } };
  envy::function_ref<void()> const ref{ counted };
  ref();
  CHECK(calls == 1);
}

// xz (no check, LZMA2) of "helloworld", as embed_resource.py --compress emits.
constexpr unsigned char kHelloWorldXz[]{
  0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0x00, 0x00, 0xff, 0x12, 0xd9, 0x41, 0x02, 0x00, 0x21,
  0x01, 0x00, 0x00, 0x00, 0x00, 0x37, 0x27, 0x97, 0xd6, 0x01, 0x00, 0x09, 0x68, 0x65, 0x6c,
  0x6c, 0x6f, 0x77, 0x6f, 0x72, 0x6c, 0x64, 0x00, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x0a, 0xee,
  0xa6, 0x7e, 0x70, 0x06, 0x72, 0x9e, 0x7a, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x59, 0x5a
};

TEST_CASE("util_unpack_resource returns each slice of the pack") {
  CHECK(envy::util_unpack_resource({ kHelloWorldXz, sizeof(kHelloWorldXz), 0, 5 }) ==
        "hello");
  CHECK(envy::util_unpack_resource({ kHelloWorldXz, sizeof(kHelloWorldXz), 5, 5 }) ==
        "world");
  CHECK(
      envy::util_unpack_resource({ kHelloWorldXz, sizeof(kHelloWorldXz), 3, 0 }).empty());
}

TEST_CASE("util_unpack_resource rejects a slice past the stream's end") {
  CHECK_THROWS_AS(
      envy::util_unpack_resource({ kHelloWorldXz, sizeof(kHelloWorldXz), 5, 6 }),
      std::runtime_error);
}

TEST_CASE("util_unpack_resource rejects a truncated or corrupt pack") {
  CHECK_THROWS_AS(envy::util_unpack_resource({ kHelloWorldXz, 30, 0, 10 }),
                  std::runtime_error);
  unsigned char const garbage[]{
    0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00, 0xde, 0xad, 0xbe, 0xef
  };
  CHECK_THROWS_AS(envy::util_unpack_resource({ garbage, sizeof(garbage), 0, 1 }),
                  std::runtime_error);
}

TEST_CASE("util_format_bytes uses integer for bytes") {
  CHECK(envy::util_format_bytes(0) == "0B");
  CHECK(envy::util_format_bytes(1) == "1B");
  CHECK(envy::util_format_bytes(1023) == "1023B");
}

TEST_CASE("util_format_bytes scales to KB with one decimal") {
  CHECK(envy::util_format_bytes(1024) == "1.00KB");
  CHECK(envy::util_format_bytes(1536) == "1.50KB");
  CHECK(envy::util_format_bytes(10 * 1024) == "10.00KB");
}

TEST_CASE("util_format_bytes scales to MB/GB/TB") {
  constexpr std::uint64_t kMB{ 1024ull * 1024ull };
  constexpr std::uint64_t kGB{ kMB * 1024ull };
  constexpr std::uint64_t kTB{ kGB * 1024ull };

  CHECK(envy::util_format_bytes(kMB) == "1.00MB");
  CHECK(envy::util_format_bytes(static_cast<std::uint64_t>(1.75 * kMB)) == "1.75MB");
  CHECK(envy::util_format_bytes(5 * kGB) == "5.00GB");
  CHECK(envy::util_format_bytes(3 * kTB) == "3.00TB");
}

TEST_CASE("scoped_path_cleanup removes file on destruction") {
  auto path = make_temp_path("cleanup");
  write_dummy_file(path);
  REQUIRE(std::filesystem::exists(path));
  {
    envy::scoped_path_cleanup cleanup{ path };
    CHECK(std::filesystem::exists(path));
  }
  CHECK_FALSE(std::filesystem::exists(path));
}

TEST_CASE("scoped_path_cleanup reset switches targets and cleans previous file") {
  auto first = make_temp_path("first");
  auto second = make_temp_path("second");
  write_dummy_file(first);
  write_dummy_file(second);
  REQUIRE(std::filesystem::exists(first));
  REQUIRE(std::filesystem::exists(second));

  {
    envy::scoped_path_cleanup cleanup{ first };
    CHECK(std::filesystem::exists(first));
    cleanup.reset(second);
    CHECK_FALSE(std::filesystem::exists(first));
    CHECK(std::filesystem::exists(second));
  }

  CHECK_FALSE(std::filesystem::exists(second));
}

TEST_CASE("util_load_file names a directory as one") {
  // Linux opens a directory and seeks to its end at 2^63-1, which no buffer can hold.
  CHECK_THROWS_WITH(envy::util_load_file("test_data/tree_hash"),
                    doctest::Contains("is a directory: test_data/tree_hash"));
}

TEST_CASE("util_load_file loads empty file") {
  auto path = make_temp_path("empty");
  std::ignore = std::ofstream{ path };  // Create empty file
  envy::scoped_path_cleanup cleanup{ path };

  auto data = envy::util_load_file(path);
  CHECK(data.empty());
}

TEST_CASE("util_load_file loads small text file") {
  auto path = make_temp_path("small");
  {
    std::ofstream out{ path, std::ios::binary };
    out << "hello world";
  }
  envy::scoped_path_cleanup cleanup{ path };

  auto data = envy::util_load_file(path);
  REQUIRE(data.size() == 11);
  CHECK(std::memcmp(data.data(), "hello world", 11) == 0);
}

TEST_CASE("util_load_file loads binary data") {
  auto path = make_temp_path("binary");
  unsigned char const test_data[] = { 0x00, 0x01, 0x02, 0xff, 0xfe, 0xfd };
  {
    std::ofstream out{ path, std::ios::binary };
    out.write(reinterpret_cast<char const *>(test_data), sizeof(test_data));
  }
  envy::scoped_path_cleanup cleanup{ path };

  auto data = envy::util_load_file(path);
  REQUIRE(data.size() == 6);
  CHECK(data[0] == 0x00);
  CHECK(data[1] == 0x01);
  CHECK(data[2] == 0x02);
  CHECK(data[3] == 0xff);
  CHECK(data[4] == 0xfe);
  CHECK(data[5] == 0xfd);
}

TEST_CASE("util_load_file loads larger file") {
  auto path = make_temp_path("large");
  std::vector<unsigned char> test_data(10000);
  for (size_t i = 0; i < test_data.size(); ++i) {
    test_data[i] = static_cast<unsigned char>(i % 256);
  }
  {
    std::ofstream out{ path, std::ios::binary };
    out.write(reinterpret_cast<char const *>(test_data.data()), test_data.size());
  }
  envy::scoped_path_cleanup cleanup{ path };

  auto data = envy::util_load_file(path);
  REQUIRE(data.size() == 10000);
  CHECK(std::memcmp(data.data(), test_data.data(), 10000) == 0);
}

TEST_CASE("util_load_file throws on nonexistent file") {
  auto path = make_temp_path("nonexistent");
  CHECK_THROWS_WITH(envy::util_load_file(path), doctest::Contains("failed to open file"));
}

TEST_CASE("util_load_file handles files with null bytes") {
  auto path = make_temp_path("nullbytes");
  unsigned char const test_data[] = { 'a', 'b', 0x00, 'c', 'd', 0x00, 0x00, 'e' };
  {
    std::ofstream out{ path, std::ios::binary };
    out.write(reinterpret_cast<char const *>(test_data), sizeof(test_data));
  }
  envy::scoped_path_cleanup cleanup{ path };

  auto data = envy::util_load_file(path);
  REQUIRE(data.size() == 8);
  CHECK(data[0] == 'a');
  CHECK(data[1] == 'b');
  CHECK(data[2] == 0x00);
  CHECK(data[3] == 'c');
  CHECK(data[4] == 'd');
  CHECK(data[5] == 0x00);
  CHECK(data[6] == 0x00);
  CHECK(data[7] == 'e');
}

TEST_CASE("util_retry_refused outwaits a refusal, no other failure, and not for ever") {
  int calls{ 0 };
  envy::util_retry_refused([&] {
    if (++calls < 3) {
      envy::throw_system_error(EACCES, std::generic_category(), { "held" });
    }
  });
  CHECK(calls == 3);

  calls = 0;
  CHECK_THROWS_AS(envy::util_retry_refused([&] {
                    ++calls;
                    envy::throw_system_error(ENOSPC, std::generic_category(), { "full" });
                  }),
                  std::system_error);
  CHECK(calls == 1);

  calls = 0;
  CHECK_THROWS_AS(envy::util_retry_refused([&] {
                    ++calls;
                    envy::throw_system_error(EACCES, std::generic_category(), { "held" });
                  }),
                  std::system_error);
  CHECK(calls == 8);
}

TEST_CASE("util_temp_sibling names a temp beside its target: prefix, tag, pid, sequence") {
  std::filesystem::path const target{ std::filesystem::path{ "bin" } / "tool.exe" };
  std::string const pid{ std::to_string(envy::platform::get_process_id()) };
  auto const seq_of{ [](std::filesystem::path const &p, std::string const &head) {
    std::string const name{ p.filename().string() };
    REQUIRE(name.starts_with(head));
    std::string const seq{ name.substr(head.size()) };
    CHECK_FALSE(seq.empty());
    CHECK(std::ranges::all_of(seq, [](char c) { return c >= '0' && c <= '9'; }));
    return seq;
  } };

  auto const a{ envy::util_temp_sibling(target, "old-") };
  auto const b{ envy::util_temp_sibling(target, "old-") };
  auto const plain{ envy::util_temp_sibling(target) };
  CHECK(a.parent_path() == target.parent_path());
  CHECK(plain.parent_path() == target.parent_path());
  CHECK(seq_of(a, ".envy-tmp-old-" + pid + ".") !=
        seq_of(b, ".envy-tmp-old-" + pid + "."));
  seq_of(plain, std::string{ envy::kUtilTempPrefix } + pid + ".");  // untagged by default
  CHECK(envy::util_temp_sibling("tool").parent_path().empty());     // beside a bare name
}

TEST_CASE("util_flatten_script_with_semicolons handles empty script") {
  CHECK(envy::util_flatten_script_with_semicolons("") == "");
}

TEST_CASE("util_flatten_script_with_semicolons handles single line") {
  CHECK(envy::util_flatten_script_with_semicolons("python script.py") ==
        "python script.py");
}

TEST_CASE("util_flatten_script_with_semicolons replaces newlines with semicolons") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1\ncmd2\ncmd3") ==
        "cmd1; cmd2; cmd3");
}

TEST_CASE("util_flatten_script_with_semicolons handles no trailing semicolon") {
  std::string const script{ "python build/gen.py\nninja -C out\nout/gn_unittests" };
  CHECK(envy::util_flatten_script_with_semicolons(script) ==
        "python build/gen.py; ninja -C out; out/gn_unittests");
}

TEST_CASE("util_flatten_script_with_semicolons handles carriage returns") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1\rcmd2") == "cmd1; cmd2");
}

TEST_CASE("util_flatten_script_with_semicolons handles windows line endings") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1\r\ncmd2\r\ncmd3") ==
        "cmd1; cmd2; cmd3");
}

TEST_CASE("util_flatten_script_with_semicolons collapses multiple spaces") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd   arg1    arg2") ==
        "cmd arg1 arg2");
}

TEST_CASE("util_flatten_script_with_semicolons collapses tabs") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd\t\targ1\targ2") == "cmd arg1 arg2");
}

TEST_CASE("util_flatten_script_with_semicolons trims leading whitespace per line") {
  CHECK(envy::util_flatten_script_with_semicolons("  cmd1\n  cmd2") == "cmd1; cmd2");
}

TEST_CASE("util_flatten_script_with_semicolons trims trailing whitespace") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1\ncmd2  \n") == "cmd1; cmd2");
}

TEST_CASE("util_flatten_script_with_semicolons handles empty lines") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1\n\ncmd2") == "cmd1; cmd2");
}

TEST_CASE("util_flatten_script_with_semicolons handles multiple empty lines") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1\n\n\ncmd2") == "cmd1; cmd2");
}

TEST_CASE("util_flatten_script_with_semicolons handles mixed whitespace") {
  std::string const script{ "  cmd1 arg1  \n\t cmd2  arg2\t\n  cmd3  " };
  CHECK(envy::util_flatten_script_with_semicolons(script) == "cmd1 arg1; cmd2 arg2; cmd3");
}

TEST_CASE("util_flatten_script_with_semicolons handles real ninja example") {
  std::string const script{
    "python build/gen.py\n"
    "ninja -C out\n"
    "out/gn_unittests"
  };
  CHECK(envy::util_flatten_script_with_semicolons(script) ==
        "python build/gen.py; ninja -C out; out/gn_unittests");
}

TEST_CASE("util_flatten_script_with_semicolons handles complex real-world script") {
  std::string const script{
    "python ./configure.py --bootstrap --gtest-source-dir=googletest\n"
    "./ninja all\n"
    "./ninja_test"
  };
  CHECK(envy::util_flatten_script_with_semicolons(script) ==
        "python ./configure.py --bootstrap --gtest-source-dir=googletest; ./ninja all; "
        "./ninja_test");
}

TEST_CASE("util_flatten_script_with_semicolons preserves internal semicolons") {
  CHECK(envy::util_flatten_script_with_semicolons("cmd1 ; cmd2\ncmd3") ==
        "cmd1 ; cmd2; cmd3");
}

TEST_CASE("util_simplify_cache_paths handles empty command") {
  std::filesystem::path const cache_root{ "/path/to/cache" };
  CHECK(envy::util_simplify_cache_paths("", cache_root) == "");
}

TEST_CASE("util_simplify_cache_paths handles empty cache root") {
  CHECK(envy::util_simplify_cache_paths("python script.py", std::filesystem::path{}) ==
        "python script.py");
}

TEST_CASE("util_simplify_cache_paths preserves command without cache paths") {
  std::filesystem::path const cache_root{ "/path/to/cache" };
  std::string const cmd{ "python script.py --arg value" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == cmd);
}

TEST_CASE("util_simplify_cache_paths replaces single cache path") {
  std::filesystem::path const cache_root{ "/home/user/.cache/envy" };
  std::string const cmd{ "/home/user/.cache/envy/assets/local.python@r0/bin/python" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "python");
}

TEST_CASE("util_simplify_cache_paths replaces cache paths in command with args") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "/cache/assets/python/bin/python /cache/assets/script/run.py" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "python run.py");
}

TEST_CASE("util_simplify_cache_paths preserves non-cache paths") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "/cache/assets/python/bin/python /usr/local/bin/script.sh" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) ==
        "python /usr/local/bin/script.sh");
}

TEST_CASE("util_simplify_cache_paths handles mixed whitespace") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "/cache/bin/tool  \t arg1\n/cache/bin/other" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "tool  \t arg1\nother");
}

TEST_CASE("util_simplify_cache_paths preserves leading/trailing whitespace") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "  /cache/bin/python script.py  " };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "  python script.py  ");
}

TEST_CASE("util_simplify_cache_paths handles partial cache path match") {
  std::filesystem::path const cache_root{ "/home/cache" };
  std::string const cmd{ "/home/cacheother/bin/tool" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "/home/cacheother/bin/tool");
}

TEST_CASE("util_simplify_cache_paths handles complex real-world example") {
  std::filesystem::path const cache_root{ "/Users/charlesnicholson/Library/Caches/envy" };
  std::string const cmd{
    "/Users/charlesnicholson/Library/Caches/envy/assets/local.python@r0/"
    "darwin-arm64-blake3-abc123/assets/installed/bin/python3 ./configure.py --bootstrap"
  };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) ==
        "python3 ./configure.py --bootstrap");
}

// Product matching tests

TEST_CASE("util_simplify_cache_paths matches product by suffix") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "cmake", "bin/cmake" } };
  std::string const cmd{ "/cache/assets/cmake@v1/bin/cmake --version" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "cmake --version");
}

TEST_CASE("util_simplify_cache_paths matches product with .exe suffix") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "cmake", "bin/cmake.exe" } };
  std::string const cmd{ "/cache/assets/cmake@v1/bin/cmake.exe --version" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "cmake --version");
}

TEST_CASE("util_simplify_cache_paths matches multiple products") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "cmake", "bin/cmake.exe" },
                                      { "ninja", "bin/ninja.exe" } };
  std::string const cmd{
    "/cache/cmake@v1/bin/cmake.exe -G Ninja /cache/ninja@v1/bin/ninja.exe"
  };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) ==
        "cmake -G Ninja ninja");
}

TEST_CASE("util_simplify_cache_paths product takes precedence over cache fallback") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "my-cmake", "bin/cmake.exe" } };
  std::string const cmd{ "/cache/cmake@v1/bin/cmake.exe" };
  // Product match should return "my-cmake", not filename "cmake.exe"
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "my-cmake");
}

TEST_CASE("util_simplify_cache_paths falls back to filename when no product match") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "ninja", "bin/ninja.exe" } };
  std::string const cmd{ "/cache/cmake@v1/bin/cmake.exe" };
  // No product match for cmake, should fall back to filename extraction
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "cmake.exe");
}

TEST_CASE("util_simplify_cache_paths handles Windows backslash paths with products") {
  std::filesystem::path const cache_root{ "C:\\Users\\test\\.cache\\envy" };
  envy::product_map_t const products{ { "cmake", "bin\\cmake.exe" } };
  std::string const cmd{
    "C:\\Users\\test\\.cache\\envy\\cmake@v1\\bin\\cmake.exe --version"
  };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "cmake --version");
}

TEST_CASE("util_simplify_cache_paths handles mixed slash styles") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "cmake", "bin/cmake.exe" } };
  // Command uses backslashes but product uses forward slashes
  std::string const cmd{ "/cache/cmake@v1\\bin\\cmake.exe --version" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "cmake --version");
}

TEST_CASE("util_simplify_cache_paths Windows cache_root with forward slash command") {
  std::filesystem::path const cache_root{ "C:\\cache" };
  // Command uses forward slashes (common in scripts)
  std::string const cmd{ "C:/cache/assets/python/bin/python.exe script.py" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "python.exe script.py");
}

TEST_CASE("util_simplify_cache_paths product with nested path") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "arm-gcc",
                                        "arm-none-eabi/bin/arm-none-eabi-gcc" } };
  std::string const cmd{
    "/cache/toolchain@v1/arm-none-eabi/bin/arm-none-eabi-gcc -c foo.c"
  };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "arm-gcc -c foo.c");
}

TEST_CASE("util_simplify_cache_paths empty products behaves like before") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{};
  std::string const cmd{ "/cache/python@v1/bin/python3 script.py" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) == "python3 script.py");
}

// key=value tests

TEST_CASE("util_simplify_cache_paths simplifies key=value RHS with cache path") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "python --gtest-dir=/cache/gtest@v1/lib/gtest" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "python --gtest-dir=gtest");
}

TEST_CASE("util_simplify_cache_paths simplifies key=value RHS with product") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "googletest", "lib/googletest" } };
  std::string const cmd{ "python --gtest=/cache/gtest@v1/lib/googletest" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) ==
        "python --gtest=googletest");
}

TEST_CASE("util_simplify_cache_paths preserves key=value when RHS is not cache path") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "cmake -DCMAKE_BUILD_TYPE=Release" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) ==
        "cmake -DCMAKE_BUILD_TYPE=Release");
}

TEST_CASE("util_simplify_cache_paths handles multiple key=value pairs") {
  std::filesystem::path const cache_root{ "/cache" };
  envy::product_map_t const products{ { "ninja", "bin/ninja" }, { "cmake", "bin/cmake" } };
  std::string const cmd{
    "-DCMAKE_MAKE_PROGRAM=/cache/ninja@v1/bin/ninja "
    "-DCMAKE_C_COMPILER=/cache/gcc@v1/bin/gcc"
  };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) ==
        "-DCMAKE_MAKE_PROGRAM=ninja -DCMAKE_C_COMPILER=gcc");
}

TEST_CASE("util_simplify_cache_paths handles Windows backslash in key=value") {
  std::filesystem::path const cache_root{ "C:\\cache" };
  envy::product_map_t const products{ { "ninja", "bin\\ninja.exe" } };
  std::string const cmd{ "-DCMAKE_MAKE_PROGRAM=C:\\cache\\ninja@v1\\bin\\ninja.exe" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) ==
        "-DCMAKE_MAKE_PROGRAM=ninja");
}

TEST_CASE("util_simplify_cache_paths handles = at start or end of token") {
  std::filesystem::path const cache_root{ "/cache" };
  // = at start (no key)
  CHECK(envy::util_simplify_cache_paths("=/cache/foo", cache_root) == "=/cache/foo");
  // = at end (no value)
  CHECK(envy::util_simplify_cache_paths("KEY=", cache_root) == "KEY=");
  // Just =
  CHECK(envy::util_simplify_cache_paths("=", cache_root) == "=");
}

TEST_CASE("util_simplify_cache_paths real-world ninja configure example") {
  std::filesystem::path const cache_root{ "/Users/test/Library/Caches/envy" };
  envy::product_map_t const products{ { "gtest", "lib/gtest" } };
  std::string const cmd{
    "python3 configure.py --bootstrap "
    "--gtest-source-dir=/Users/test/Library/Caches/envy/assets/gtest@v1/abc123/lib/gtest"
  };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root, products) ==
        "python3 configure.py --bootstrap --gtest-source-dir=gtest");
}

TEST_CASE("util_simplify_cache_paths handles trailing slash in key=value") {
  std::filesystem::path const cache_root{ "/cache" };
  // Path with trailing slash (common from util_path_with_separator)
  std::string const cmd{ "./configure --prefix=/cache/pkg@v1/install/" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) ==
        "./configure --prefix=install");
}

TEST_CASE("util_simplify_cache_paths handles trailing slash standalone path") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "/cache/pkg@v1/install/ --flag" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "install --flag");
}

TEST_CASE("util_simplify_cache_paths treats semicolon as separator") {
  std::filesystem::path const cache_root{ "/cache" };
  // Semicolons separate commands after flattening; must not be included in path
  std::string const cmd{ "./configure --prefix=/cache/pkg@v1/install/; make -j" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) ==
        "./configure --prefix=install; make -j");
}

TEST_CASE("util_simplify_cache_paths handles multiple semicolon-separated commands") {
  std::filesystem::path const cache_root{ "/cache" };
  std::string const cmd{ "/cache/bin/cmd1; /cache/bin/cmd2; /cache/bin/cmd3" };
  CHECK(envy::util_simplify_cache_paths(cmd, cache_root) == "cmd1; cmd2; cmd3");
}

// util_path_with_separator tests

// util_absolute_path tests

#ifdef _WIN32
TEST_CASE("util_absolute_path resolves relative path") {
  CHECK(envy::util_absolute_path("foo\\bar.txt", "C:\\anchor\\dir") ==
        "C:\\anchor\\dir\\foo\\bar.txt");
}

TEST_CASE("util_absolute_path normalizes parent refs") {
  CHECK(envy::util_absolute_path("..\\sibling\\file.txt", "C:\\anchor\\dir") ==
        "C:\\anchor\\sibling\\file.txt");
}

TEST_CASE("util_absolute_path normalizes dot refs") {
  CHECK(envy::util_absolute_path(".\\foo\\..\\bar.txt", "C:\\anchor\\dir") ==
        "C:\\anchor\\dir\\bar.txt");
}

TEST_CASE("util_absolute_path throws on absolute path") {
  CHECK_THROWS_WITH(envy::util_absolute_path("C:\\abs\\path", "D:\\anchor"),
                    doctest::Contains("path must be relative"));
}

TEST_CASE("util_absolute_path throws on relative anchor") {
  CHECK_THROWS_WITH(envy::util_absolute_path("foo.txt", "relative\\anchor"),
                    doctest::Contains("anchor must be absolute"));
}

TEST_CASE("util_absolute_path handles empty relative") {
  CHECK(envy::util_absolute_path("", "C:\\anchor\\dir") == "C:\\anchor\\dir\\");
}
#else
TEST_CASE("util_absolute_path resolves relative path") {
  CHECK(envy::util_absolute_path("foo/bar.txt", "/anchor/dir") ==
        "/anchor/dir/foo/bar.txt");
}

TEST_CASE("util_absolute_path normalizes parent refs") {
  CHECK(envy::util_absolute_path("../sibling/file.txt", "/anchor/dir") ==
        "/anchor/sibling/file.txt");
}

TEST_CASE("util_absolute_path normalizes dot refs") {
  CHECK(envy::util_absolute_path("./foo/../bar.txt", "/anchor/dir") ==
        "/anchor/dir/bar.txt");
}

TEST_CASE("util_absolute_path throws on absolute path") {
  CHECK_THROWS_WITH(envy::util_absolute_path("/abs/path", "/anchor"),
                    doctest::Contains("path must be relative"));
}

TEST_CASE("util_absolute_path throws on relative anchor") {
  CHECK_THROWS_WITH(envy::util_absolute_path("foo.txt", "relative/anchor"),
                    doctest::Contains("anchor must be absolute"));
}

TEST_CASE("util_absolute_path handles empty relative") {
  CHECK(envy::util_absolute_path("", "/anchor/dir") == "/anchor/dir/");
}
#endif

// util_normalized_path tests
//
// envy assembles paths from a cache root, manifest text and Lua fragments, so a join
// can mix separators — "C:/cache/pkg" / "file" is "C:/cache/pkg\\file". Anything a
// spec sees goes through util_normalized_path, so envy.package and envy.product agree
// on spelling and no path envy emits is mixed.

TEST_CASE("util_normalized_path leaves an empty path empty") {
  CHECK(envy::util_normalized_path(std::filesystem::path{}).empty());
}

TEST_CASE("util_normalized_path emits only the preferred separator") {
  char const sep{ static_cast<char>(std::filesystem::path::preferred_separator) };
  char const other{ sep == '/' ? '\\' : '/' };

  // A joined path is where mixing appears: the base keeps whatever spelling it was
  // given, and operator/ appends the preferred separator.
  std::filesystem::path base{ std::string{ "a" } + other + "b" };
  std::string const joined{ envy::util_normalized_path(base / "c") };

  // On Windows both characters are separators, so all three components are joined by
  // the preferred one. On POSIX a backslash is an ordinary filename character, so the
  // base is one component and there is nothing to convert.
#ifdef _WIN32
  CHECK(joined == "a\\b\\c");
  CHECK(joined.find('/') == std::string::npos);
#else
  CHECK(joined == std::string{ "a" } + other + "b/c");
#endif
}

// Narrow strings are UTF-8 on every platform -- on Windows because windows_utf8.manifest
// makes it the code page -- so a path a spec sees round-trips through envy.* and plain
// Lua.
TEST_CASE("a narrow path string is UTF-8, as every Lua string is") {
  std::string const utf8{ "caf\xC3\xA9/\xE6\x97\xA5\xE6\x9C\xAC" };  // café/日本
  std::filesystem::path const p{ envy::util_path_from_utf8(utf8) };
  CHECK(p.string() == envy::util_path_to_utf8(p));
  CHECK(std::filesystem::path{ p.string() } == p);
  CHECK(envy::util_normalized_path(p) ==
        envy::util_path_to_utf8(std::filesystem::path{ p }.make_preferred()));
#ifdef _WIN32
  CHECK(GetACP() == CP_UTF8);
#endif
}

TEST_CASE("util_normalized_path is idempotent") {
  std::filesystem::path const p{ std::filesystem::path{ "x" } / "y" / "z" };
  std::string const once{ envy::util_normalized_path(p) };
  CHECK(envy::util_normalized_path(std::filesystem::path{ once }) == once);
}

#ifdef _WIN32
TEST_CASE("util_normalized_path converts forward slashes on Windows") {
  CHECK(envy::util_normalized_path("C:/cache/pkg/file") == "C:\\cache\\pkg\\file");
}

TEST_CASE("util_path_with_separator normalizes before appending") {
  CHECK(envy::util_path_with_separator("C:/cache/pkg") == "C:\\cache\\pkg\\");
  // Already separator-terminated, in the other spelling: normalized, not doubled.
  CHECK(envy::util_path_with_separator("C:/cache/pkg/") == "C:\\cache\\pkg\\");
}
#endif

// util_path_with_separator tests

TEST_CASE("util_path_with_separator handles empty path") {
  CHECK(envy::util_path_with_separator(std::filesystem::path{}) == "");
}

TEST_CASE("util_path_with_separator adds separator to path without one") {
  std::filesystem::path const p{ "path/to/dir" };
  std::string const result{ envy::util_path_with_separator(p) };
  CHECK(!result.empty());
  // Result should end with preferred separator
  char const sep{ static_cast<char>(std::filesystem::path::preferred_separator) };
  CHECK(result.back() == sep);
  // Content preserved, in normalized spelling — p.string() keeps whatever separators
  // it was constructed with, which on Windows is not what a spec is handed.
  CHECK(result.substr(0, result.size() - 1) == envy::util_normalized_path(p));
}

TEST_CASE("util_path_with_separator normalizes a trailing separator without doubling") {
  // Where '/' is already the preferred separator this is a no-op; on Windows the
  // trailing '/' is a separator too, so it is converted rather than appended to.
  std::filesystem::path const p{ "path/to/dir/" };
  std::string const result{ envy::util_path_with_separator(p) };
  char const sep{ static_cast<char>(std::filesystem::path::preferred_separator) };
  CHECK(result.size() == p.string().size());
  CHECK(result.back() == sep);
  CHECK(result.find(sep == '/' ? '\\' : '/') == std::string::npos);
}

#ifdef _WIN32
TEST_CASE("util_path_with_separator preserves path already ending with backslash") {
  std::filesystem::path const p{ "C:\\path\\to\\dir\\" };
  std::string const result{ envy::util_path_with_separator(p) };
  CHECK(result.back() == '\\');
}

TEST_CASE("util_path_with_separator adds backslash on Windows") {
  std::filesystem::path const p{ "C:\\path\\to\\dir" };
  std::string const result{ envy::util_path_with_separator(p) };
  CHECK(result.back() == '\\');
  CHECK(result == "C:\\path\\to\\dir\\");
}
#else
TEST_CASE("util_path_with_separator adds forward slash on POSIX") {
  std::filesystem::path const p{ "/path/to/dir" };
  std::string const result{ envy::util_path_with_separator(p) };
  CHECK(result.back() == '/');
  CHECK(result == "/path/to/dir/");
}
#endif

TEST_CASE("util_path_with_separator enables correct Lua concatenation") {
  // This test verifies the primary use case: Lua's `dir .. "filename"` produces correct
  // paths
  std::filesystem::path const fetch_dir{ "/some/fetch/dir" };
  std::string const fetch_dir_str{ envy::util_path_with_separator(fetch_dir) };
  std::string const filename{ "test.tar.gz" };

  // Simulating Lua's .. operator
  std::string const full_path{ fetch_dir_str + filename };

  // The result should be a valid path with separator between dir and filename
  CHECK(full_path.find("dirtest") == std::string::npos);  // No missing separator
  // Should have either /test.tar.gz or \test.tar.gz (platform-dependent)
  bool const has_forward_slash{ full_path.find("/test.tar.gz") != std::string::npos };
  bool const has_backslash{ full_path.find("\\test.tar.gz") != std::string::npos };
  CHECK((has_forward_slash || has_backslash));
}

// --- util_escape_json_string tests ---

TEST_CASE("util_escape_json_string handles empty string") {
  CHECK(envy::util_escape_json_string("") == "");
}

TEST_CASE("util_escape_json_string passes through plain ASCII") {
  CHECK(envy::util_escape_json_string("hello world") == "hello world");
}

TEST_CASE("util_escape_json_string passes through digits and punctuation") {
  CHECK(envy::util_escape_json_string("abc123!@#$%^&*()") == "abc123!@#$%^&*()");
}

TEST_CASE("util_escape_json_string escapes backslash") {
  CHECK(envy::util_escape_json_string("a\\b") == "a\\\\b");
  CHECK(envy::util_escape_json_string("\\") == "\\\\");
  CHECK(envy::util_escape_json_string("\\\\") == "\\\\\\\\");
}

TEST_CASE("util_escape_json_string escapes double quote") {
  CHECK(envy::util_escape_json_string("say \"hi\"") == "say \\\"hi\\\"");
  CHECK(envy::util_escape_json_string("\"") == "\\\"");
}

TEST_CASE("util_escape_json_string escapes newline") {
  CHECK(envy::util_escape_json_string("line1\nline2") == "line1\\nline2");
  CHECK(envy::util_escape_json_string("\n") == "\\n");
}

TEST_CASE("util_escape_json_string escapes carriage return") {
  CHECK(envy::util_escape_json_string("line1\rline2") == "line1\\rline2");
  CHECK(envy::util_escape_json_string("\r\n") == "\\r\\n");
}

TEST_CASE("util_escape_json_string escapes tab") {
  CHECK(envy::util_escape_json_string("col1\tcol2") == "col1\\tcol2");
}

TEST_CASE("util_escape_json_string escapes backspace") {
  CHECK(envy::util_escape_json_string("a\bb") == "a\\bb");
}

TEST_CASE("util_escape_json_string escapes form feed") {
  CHECK(envy::util_escape_json_string("a\fb") == "a\\fb");
}

TEST_CASE("util_escape_json_string escapes null byte via unicode") {
  std::string input{ "a" };
  input += '\0';
  input += 'b';
  CHECK(envy::util_escape_json_string(input) == "a\\u0000b");
}

TEST_CASE("util_escape_json_string escapes other control chars via unicode") {
  // \x01 through \x1f (excluding named escapes) should produce \u00xx
  CHECK(envy::util_escape_json_string(std::string(1, '\x01')) == "\\u0001");
  CHECK(envy::util_escape_json_string(std::string(1, '\x02')) == "\\u0002");
  CHECK(envy::util_escape_json_string(std::string(1, '\x1f')) == "\\u001f");
  CHECK(envy::util_escape_json_string(std::string(1, '\x1e')) == "\\u001e");
  CHECK(envy::util_escape_json_string(std::string(1, '\x11')) == "\\u0011");
}

TEST_CASE("util_escape_json_string does not escape 0x20 (space)") {
  CHECK(envy::util_escape_json_string(" ") == " ");
  CHECK(envy::util_escape_json_string("a b") == "a b");
}

TEST_CASE("util_escape_json_string handles multiple escapes in sequence") {
  std::string input;
  input += '"';
  input += '\\';
  input += '\n';
  input += '\r';
  input += '\t';
  CHECK(envy::util_escape_json_string(input) == "\\\"\\\\\\n\\r\\t");
}

TEST_CASE("util_escape_json_string handles path-like strings") {
  CHECK(envy::util_escape_json_string("/usr/bin/tool") == "/usr/bin/tool");
  CHECK(envy::util_escape_json_string("C:\\Users\\foo") == "C:\\\\Users\\\\foo");
}

TEST_CASE("util_escape_json_string handles Windows backslash paths") {
  // Double-check Windows-style paths produce doubled backslashes
  std::string const input{ "D:\\a\\envy\\envy" };
  std::string const expected{ "D:\\\\a\\\\envy\\\\envy" };
  CHECK(envy::util_escape_json_string(input) == expected);
}

TEST_CASE("util_escape_json_string handles UTF-8 pass-through") {
  // UTF-8 multibyte sequences (bytes >= 0x80) should pass through unmodified
  CHECK(envy::util_escape_json_string("café") == "café");
  CHECK(envy::util_escape_json_string("日本語") == "日本語");
}

TEST_CASE("util_escape_json_string all named escapes are distinct") {
  // Verify each named escape produces its specific output
  CHECK(envy::util_escape_json_string(std::string(1, '\b')) == "\\b");
  CHECK(envy::util_escape_json_string(std::string(1, '\f')) == "\\f");
  CHECK(envy::util_escape_json_string(std::string(1, '\n')) == "\\n");
  CHECK(envy::util_escape_json_string(std::string(1, '\r')) == "\\r");
  CHECK(envy::util_escape_json_string(std::string(1, '\t')) == "\\t");
  CHECK(envy::util_escape_json_string(std::string(1, '"')) == "\\\"");
  CHECK(envy::util_escape_json_string(std::string(1, '\\')) == "\\\\");
}

TEST_CASE("util_escape_json_string all control chars below 0x20 are escaped") {
  for (int i{ 0 }; i < 0x20; ++i) {
    std::string input(1, static_cast<char>(i));
    std::string const result{ envy::util_escape_json_string(input) };
    // Every control char must produce an escape sequence (starts with backslash)
    CHECK(result.size() >= 2);
    CHECK(result[0] == '\\');
  }
}

// --- util_parse_archive_filename tests ---

TEST_CASE("util_parse_archive_filename: basic valid filenames") {
  SUBCASE("standard darwin arm64") {
    auto const r{ envy::util_parse_archive_filename(
        "local.pkg@v1-darwin-arm64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "local.pkg@v1");
    CHECK(r->platform == "darwin");
    CHECK(r->arch == "arm64");
    CHECK(r->hash_prefix == "abcdef0123456789");
  }

  SUBCASE("linux x86_64") {
    auto const r{ envy::util_parse_archive_filename(
        "arm.gcc@r2-linux-x86_64-blake3-1234567890abcdef") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "arm.gcc@r2");
    CHECK(r->platform == "linux");
    CHECK(r->arch == "x86_64");
    CHECK(r->hash_prefix == "1234567890abcdef");
  }

  SUBCASE("windows x86_64") {
    auto const r{ envy::util_parse_archive_filename(
        "local.uv@r0-windows-x86_64-blake3-deadbeef12345678") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "local.uv@r0");
    CHECK(r->platform == "windows");
    CHECK(r->arch == "x86_64");
    CHECK(r->hash_prefix == "deadbeef12345678");
  }
}

TEST_CASE("util_parse_archive_filename: identity edge cases") {
  SUBCASE("multi-segment namespace") {
    auto const r{ envy::util_parse_archive_filename(
        "org.team.tool@v3-darwin-arm64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "org.team.tool@v3");
  }

  SUBCASE("revision with digits") {
    auto const r{ envy::util_parse_archive_filename(
        "tool@r123-linux-x86_64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "tool@r123");
  }

  SUBCASE("single-char namespace") {
    auto const r{ envy::util_parse_archive_filename(
        "a.b@r0-darwin-arm64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "a.b@r0");
  }

  SUBCASE("hyphenated names") {
    auto const r{ envy::util_parse_archive_filename(
        "my-tool.sub-pkg@v1-darwin-arm64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->identity == "my-tool.sub-pkg@v1");
  }
}

TEST_CASE("util_parse_archive_filename: a DISPLAY label is split off the identity") {
  auto const r{ envy::util_parse_archive_filename(
      "fi.github~libusb-hidapi@r1-darwin-arm64-blake3-abcdef0123456789") };
  REQUIRE(r.has_value());
  CHECK(r->identity == "fi.github@r1");
  CHECK(r->label == "libusb-hidapi");
  CHECK(r->platform == "darwin");
  CHECK(r->arch == "arm64");
  CHECK(r->hash_prefix == "abcdef0123456789");

  auto const bare{ envy::util_parse_archive_filename("a.b@r2-darwin-arm64-blake3-ab") };
  REQUIRE(bare.has_value());
  CHECK(bare->label.empty());

  CHECK_FALSE(envy::util_parse_archive_filename("a.b~@r1-darwin-arm64-blake3-ab"));
}

TEST_CASE("util_parse_archive_filename: platform/arch variants") {
  SUBCASE("unknown platform (forward compatibility)") {
    auto const r{ envy::util_parse_archive_filename(
        "tool@r0-freebsd-arm64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->platform == "freebsd");
  }

  SUBCASE("unknown arch (forward compatibility)") {
    auto const r{ envy::util_parse_archive_filename(
        "tool@r0-linux-riscv64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->arch == "riscv64");
  }
}

TEST_CASE("util_parse_archive_filename: invalid filenames return nullopt") {
  CHECK_FALSE(
      envy::util_parse_archive_filename("local.pkg-darwin-arm64-blake3-ab").has_value());

  CHECK_FALSE(envy::util_parse_archive_filename("local.pkg@v1").has_value());

  CHECK_FALSE(envy::util_parse_archive_filename("local.pkg@v1-darwin-arm64-sha256-ab")
                  .has_value());

  CHECK_FALSE(
      envy::util_parse_archive_filename("local.pkg@v1--arm64-blake3-ab").has_value());

  CHECK_FALSE(
      envy::util_parse_archive_filename("local.pkg@v1-darwin--blake3-ab").has_value());

  CHECK_FALSE(
      envy::util_parse_archive_filename("local.pkg@v1-darwin-arm64-blake3-").has_value());

  CHECK_FALSE(
      envy::util_parse_archive_filename("local.pkg@v1-darwin-arm64-blake3").has_value());

  CHECK_FALSE(envy::util_parse_archive_filename("").has_value());

  CHECK_FALSE(envy::util_parse_archive_filename("@").has_value());

  CHECK_FALSE(envy::util_parse_archive_filename("garbage-nonsense").has_value());
}

TEST_CASE("util_parse_archive_filename: empty revision after @") {
  auto const r{ envy::util_parse_archive_filename(
      "pkg@-darwin-arm64-blake3-abcdef0123456789") };
  // An empty revision is unusual but parseable.
  REQUIRE(r.has_value());
  CHECK(r->identity == "pkg@");
  CHECK(r->platform == "darwin");
}

TEST_CASE("util_parse_archive_filename: multiple @ signs") {
  auto const r{ envy::util_parse_archive_filename(
      "a@b@v1-darwin-arm64-blake3-abcdef0123456789") };
  // The first '@' ends the name; a second one is part of the revision.
  REQUIRE(r.has_value());
  CHECK(r->identity == "a@b@v1");
  CHECK(r->platform == "darwin");
  CHECK(r->arch == "arm64");
}

TEST_CASE("util_parse_archive_filename: no content before @") {
  auto const r{ envy::util_parse_archive_filename(
      "@v1-darwin-arm64-blake3-abcdef0123456789") };
  // Empty namespace before '@', but the parser doesn't reject it
  REQUIRE(r.has_value());
  CHECK(r->identity == "@v1");
  CHECK(r->platform == "darwin");
}

TEST_CASE("util_parse_archive_filename: a revision may hold hyphens") {
  for (std::string const &identity :
       { "tool@rc-1", "local.foo@1.0-rc1", "a.b@1-2-3", "a.b@-", "a.b@x-blake3-ab" }) {
    CAPTURE(identity);
    auto const r{ envy::util_parse_archive_filename(
        identity + "-darwin-arm64-blake3-abcdef0123456789") };
    REQUIRE(r.has_value());
    CHECK(r->identity == identity);
    CHECK(r->platform == "darwin");
    CHECK(r->arch == "arm64");
    CHECK(r->hash_prefix == "abcdef0123456789");
  }

  auto const labelled{ envy::util_parse_archive_filename(
      "a.b~my-label@1.0-rc1-linux-x86_64-blake3-ab") };
  REQUIRE(labelled.has_value());
  CHECK(labelled->identity == "a.b@1.0-rc1");
  CHECK(labelled->label == "my-label");
}

TEST_CASE("util_parse_archive_filename: the hash is lowercase hex, whole") {
  std::string const stem{ "local.pkg@v1-darwin-arm64-blake3-abcdef0123456789" };
  CHECK(envy::util_parse_archive_filename(stem).has_value());
  for (std::string const &renamed : { " (1)", "_1", " copy", ".1", "X", "A" }) {
    CAPTURE(renamed);
    CHECK_FALSE(envy::util_parse_archive_filename(stem + renamed).has_value());
  }
}

TEST_CASE("util_parse_platforms names each script platform set") {
  using envy::platform_id;
  CHECK(envy::util_parse_platforms("posix") == std::vector{ platform_id::POSIX });
  CHECK(envy::util_parse_platforms("windows") == std::vector{ platform_id::WINDOWS });
  CHECK(envy::util_parse_platforms("all") ==
        std::vector{ platform_id::POSIX, platform_id::WINDOWS });
}

TEST_CASE("util_parse_platforms rejects everything else, the host included") {
  for (auto const *v : { "", "linux", "darwin", "All", "both", "posix,windows" }) {
    CAPTURE(v);
    CHECK_FALSE(envy::util_parse_platforms(v).has_value());
  }
}

TEST_CASE("util_apply_script_eol: WINDOWS expands every LF, POSIX leaves them alone") {
  std::string win{ "@echo off\nrem x\n" };
  envy::util_apply_script_eol(win, envy::platform_id::WINDOWS);
  CHECK(win == "@echo off\r\nrem x\r\n");

  std::string posix{ "#!/usr/bin/env bash\nexec x\n" };
  envy::util_apply_script_eol(posix, envy::platform_id::POSIX);
  CHECK(posix == "#!/usr/bin/env bash\nexec x\n");
}

TEST_CASE("util_apply_script_eol: idempotent, and a leading LF still converts") {
  std::string s{ "\na\r\nb\n" };
  envy::util_apply_script_eol(s, envy::platform_id::WINDOWS);
  CHECK(s == "\r\na\r\nb\r\n");
  envy::util_apply_script_eol(s, envy::platform_id::WINDOWS);
  CHECK(s == "\r\na\r\nb\r\n");
}

TEST_CASE("util_apply_script_eol: no newlines is a no-op") {
  std::string s{ "@echo off" };
  envy::util_apply_script_eol(s, envy::platform_id::WINDOWS);
  CHECK(s == "@echo off");

  std::string empty;
  envy::util_apply_script_eol(empty, envy::platform_id::WINDOWS);
  CHECK(empty.empty());
}

TEST_CASE("util_parse_archive_filename: simple identity") {
  auto const r{ envy::util_parse_archive_filename(
      "arm.gcc@r2-darwin-arm64-blake3-abcdef0123456789") };
  REQUIRE(r.has_value());
  CHECK(r->identity == "arm.gcc@r2");
  CHECK(r->platform == "darwin");
  CHECK(r->arch == "arm64");
  CHECK(r->hash_prefix == "abcdef0123456789");
}

TEST_CASE("util_parse_archive_filename: hyphenated name") {
  auto const r{ envy::util_parse_archive_filename(
      "ns.my-tool@r10-linux-x86_64-blake3-0123456789abcdef") };
  REQUIRE(r.has_value());
  CHECK(r->identity == "ns.my-tool@r10");
  CHECK(r->platform == "linux");
  CHECK(r->arch == "x86_64");
  CHECK(r->hash_prefix == "0123456789abcdef");
}

TEST_CASE("util_parse_archive_filename: windows platform") {
  auto const r{ envy::util_parse_archive_filename(
      "core.python@r1-windows-x86_64-blake3-deadbeef") };
  REQUIRE(r.has_value());
  CHECK(r->identity == "core.python@r1");
  CHECK(r->platform == "windows");
  CHECK(r->arch == "x86_64");
  CHECK(r->hash_prefix == "deadbeef");
}

TEST_CASE("util_parse_archive_filename: missing @ returns nullopt") {
  CHECK_FALSE(envy::util_parse_archive_filename("arm.gcc-r2-darwin-arm64-blake3-abcdef")
                  .has_value());
}

TEST_CASE("util_parse_archive_filename: missing variant returns nullopt") {
  CHECK_FALSE(envy::util_parse_archive_filename("arm.gcc@r2").has_value());
}

TEST_CASE("util_parse_archive_filename: wrong hash tag returns nullopt") {
  CHECK_FALSE(envy::util_parse_archive_filename("arm.gcc@r2-darwin-arm64-sha256-abcdef")
                  .has_value());
}

TEST_CASE("util_parse_archive_filename: empty hash prefix returns nullopt") {
  CHECK_FALSE(
      envy::util_parse_archive_filename("arm.gcc@r2-darwin-arm64-blake3-").has_value());
}

TEST_CASE("util_parse_archive_filename: empty platform returns nullopt") {
  CHECK_FALSE(
      envy::util_parse_archive_filename("arm.gcc@r2--arm64-blake3-abcdef").has_value());
}

TEST_CASE("util_parse_archive_filename: empty arch returns nullopt") {
  CHECK_FALSE(
      envy::util_parse_archive_filename("arm.gcc@r2-darwin--blake3-abcdef").has_value());
}

// --- util_platform_matches ---

TEST_CASE("util_platform_matches: empty constraints match everything") {
  CHECK(envy::util_platform_matches({}, "darwin", "arm64"));
  CHECK(envy::util_platform_matches({}, "linux", "x86_64"));
  CHECK(envy::util_platform_matches({}, "windows", "x86_64"));
}

TEST_CASE("util_platform_matches: OS-only match") {
  CHECK(envy::util_platform_matches({ "linux" }, "linux", "x86_64"));
  CHECK(envy::util_platform_matches({ "linux" }, "linux", "arm64"));
  CHECK_FALSE(envy::util_platform_matches({ "linux" }, "darwin", "arm64"));
}

TEST_CASE("util_platform_matches: OS-arch match") {
  CHECK(envy::util_platform_matches({ "darwin-arm64" }, "darwin", "arm64"));
  CHECK_FALSE(envy::util_platform_matches({ "darwin-arm64" }, "darwin", "x86_64"));
  CHECK_FALSE(envy::util_platform_matches({ "darwin-arm64" }, "linux", "arm64"));
}

TEST_CASE("util_platform_matches: multiple constraints") {
  std::vector<std::string> const constraints{ "linux", "darwin-arm64" };
  CHECK(envy::util_platform_matches(constraints, "linux", "x86_64"));
  CHECK(envy::util_platform_matches(constraints, "darwin", "arm64"));
  CHECK_FALSE(envy::util_platform_matches(constraints, "darwin", "x86_64"));
  CHECK_FALSE(envy::util_platform_matches(constraints, "windows", "x86_64"));
}

// --- util_platform_intersect ---

namespace {

// Every list of up to `max` distinct tokens, in alphabet order: the inputs a sweep tries.
std::vector<std::vector<std::string>> platform_lists(
    std::vector<std::string> const &alphabet,
    std::size_t max) {
  std::vector<std::vector<std::string>> out{ {} };
  for (std::size_t i{ 0 }; i < out.size(); ++i) {
    if (out[i].size() == max) { continue; }
    for (auto j{ out[i].empty()
                     ? std::size_t{ 0 }
                     : static_cast<std::size_t>(
                           std::ranges::find(alphabet, out[i].back()) - alphabet.begin()) +
                           1 };
         j < alphabet.size();
         ++j) {
      auto grown{ out[i] };
      grown.push_back(alphabet[j]);
      out.push_back(std::move(grown));
    }
  }
  return out;
}

struct platform_host {
  std::string os, arch;
};

// Every host a token can single out: each OS named (and the real three) under each arch
// named, plus one nobody named. A token's arch is everything after its first '-'.
std::vector<platform_host> platform_hosts(std::vector<std::string> const &alphabet) {
  std::vector<std::string> oses{ "darwin", "linux", "windows" }, arches{ "unnamed" };
  for (auto const &t : alphabet) {
    auto const dash{ t.find('-') };
    if (auto const os{ t.substr(0, dash) }; std::ranges::find(oses, os) == oses.end()) {
      oses.push_back(os);
    }
    if (dash == std::string::npos) { continue; }
    if (auto const arch{ t.substr(dash + 1) };
        std::ranges::find(arches, arch) == arches.end()) {
      arches.push_back(arch);
    }
  }
  std::vector<platform_host> hosts;
  for (auto const &os : oses) {
    for (auto const &arch : arches) { hosts.push_back({ os, arch }); }
  }
  return hosts;
}

std::string platform_list_str(std::vector<std::string> const &v) {
  std::string s{ "{" };
  for (auto const &t : v) { s += (s.size() > 1 ? "," : "") + t; }
  return s + "}";
}

std::optional<envy::platform_id> platform_family(std::string const &os) {
  if (os == "darwin" || os == "linux") { return envy::platform_id::POSIX; }
  if (os == "windows") { return envy::platform_id::WINDOWS; }
  return std::nullopt;
}

// What deploy builds on: the hosts a list matches, and the script families it yields. A
// result must match exactly the hosts every input matches, and yield a family's script
// exactly when one of that family's hosts is among them. Returns the first violation.
std::optional<std::string> platform_violation(
    std::vector<std::vector<std::string>> const &inputs,
    std::vector<std::string> const &result,
    std::vector<platform_host> const &hosts) {
  std::string const where{ [&] {
    std::string w;
    for (auto const &in : inputs) { w += platform_list_str(in) + " "; }
    return w + "-> " + platform_list_str(result);
  }() };
  bool family_hit[2]{ false, false };
  for (auto const &[os, arch] : hosts) {
    bool const want{ std::ranges::all_of(inputs, [&](auto const &in) {
      return envy::util_platform_matches(in, os, arch);
    }) };
    if (envy::util_platform_matches(result, os, arch) != want) {
      return where + (want ? " misses " : " admits ") + os + "-" + arch;
    }
    if (auto const fam{ platform_family(os) }; want && fam) {
      family_hit[*fam == envy::platform_id::POSIX ? 0 : 1] = true;
    }
  }
  for (auto const fam : { envy::platform_id::POSIX, envy::platform_id::WINDOWS }) {
    if (bool const want{ family_hit[fam == envy::platform_id::POSIX ? 0 : 1] };
        envy::util_platform_matches_platform_id(result, fam) != want) {
      return where + (want ? " drops the " : " adds a ") +
             (fam == envy::platform_id::POSIX ? "posix" : "windows") + " script";
    }
  }
  // Empty reads as every platform: a constrained set must never come out empty.
  if (bool const constrained{
          std::ranges::any_of(inputs, [](auto const &in) { return !in.empty(); }) };
      constrained == result.empty()) {
    return where +
           (constrained ? " reads as every platform" : " constrains an unconstrained set");
  }
  for (std::size_t i{ 0 }; i < result.size(); ++i) {
    if (std::ranges::count(result, result[i]) > 1) {
      return where + " repeats " + result[i];
    }
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("util_platform_intersect: an OS covers its arches; the more specific survives") {
  struct row {
    std::vector<std::string> a, b, want;
  };
  std::string const none{ envy::kPlatformNone };
  for (auto const &[a, b, want] : std::vector<row>{
           { {}, {}, {} },
           { { "linux", "darwin" }, {}, { "linux", "darwin" } },
           { {}, { "linux", "darwin" }, { "linux", "darwin" } },
           { { "linux" }, { "linux" }, { "linux" } },
           { { "linux-x86_64" }, { "linux-x86_64" }, { "linux-x86_64" } },
           { { "linux" }, { "linux-x86_64" }, { "linux-x86_64" } },
           { { "linux-x86_64" }, { "linux" }, { "linux-x86_64" } },
           { { "linux" },
             { "linux-x86_64", "linux-arm64" },
             { "linux-x86_64", "linux-arm64" } },
           { { "darwin", "linux" },
             { "darwin-arm64", "linux-x86_64" },
             { "darwin-arm64", "linux-x86_64" } },
           { { "darwin", "linux-x86_64" },
             { "darwin-arm64", "linux" },
             { "darwin-arm64", "linux-x86_64" } },
           { { "linux", "darwin" }, { "darwin", "windows" }, { "darwin" } },
           { { "linux", "linux-x86_64" }, { "linux-x86_64" }, { "linux-x86_64" } },
           { { "linux", "linux" }, { "linux" }, { "linux" } },
           { { "linux" }, { "darwin" }, { none } },
           { { "linux" }, { "darwin-arm64" }, { none } },
           { { "linux-x86_64" }, { "linux-arm64" }, { none } },
           { { "linux-x86" }, { "linux-x86-musl" }, { none } },  // arch: all after the '-'
           { { "lin" }, { "linux-x86_64" }, { none } },  // a name's prefix is no OS
           { { none }, { "linux" }, { none } },
           { { none }, {}, { none } },
       }) {
    CHECK_MESSAGE(envy::util_platform_intersect(a, b) == want,
                  platform_list_str(a),
                  " & ",
                  platform_list_str(b));
  }
}

TEST_CASE(
    "util_platform_intersect: every pair of lists matches exactly the hosts both do") {
  std::vector<std::string> const alphabet{
    "darwin",      "linux",          "windows",   "darwin-arm64",   "linux-x86_64",
    "linux-arm64", "windows-x86_64", "linux-x86", "linux-x86-musl", "lin"
  };
  auto const lists{ platform_lists(alphabet, 3) };
  auto const hosts{ platform_hosts(alphabet) };
  REQUIRE(lists.size() == 176);  // 1 + 10 + 45 + 120

  std::size_t violations{ 0 };
  std::optional<std::string> first;
  for (auto const &a : lists) {
    for (auto const &b : lists) {
      if (auto v{
              platform_violation({ a, b }, envy::util_platform_intersect(a, b), hosts) }) {
        ++violations;
        if (!first) { first = std::move(v); }
      }
    }
  }
  CHECK_MESSAGE(violations == 0, violations, " violations; first: ", first.value_or(""));
}

TEST_CASE(
    "util_platform_intersect: manifest, spec and product chain as deploy chains them") {
  // engine: product & (manifest & spec). Chaining feeds a result, sentinel included, back
  // in.
  std::vector<std::string> const alphabet{ "darwin",       "linux",        "windows",
                                           "darwin-arm64", "linux-x86_64", "linux-arm64" };
  auto const lists{ platform_lists(alphabet, 2) };
  auto const hosts{ platform_hosts(alphabet) };
  REQUIRE(lists.size() == 22);  // 1 + 6 + 15

  std::size_t violations{ 0 };
  std::optional<std::string> first;
  for (auto const &manifest : lists) {
    for (auto const &spec : lists) {
      auto const resolved{ envy::util_platform_intersect(manifest, spec) };
      for (auto const &product : lists) {
        if (auto v{ platform_violation({ manifest, spec, product },
                                       envy::util_platform_intersect(product, resolved),
                                       hosts) }) {
          ++violations;
          if (!first) { first = std::move(v); }
        }
      }
    }
  }
  CHECK_MESSAGE(violations == 0, violations, " violations; first: ", first.value_or(""));
}

// --- util_platform_matches_platform_id ---

TEST_CASE("util_platform_matches_platform_id: empty constraints match all") {
  CHECK(envy::util_platform_matches_platform_id({}, envy::platform_id::POSIX));
  CHECK(envy::util_platform_matches_platform_id({}, envy::platform_id::WINDOWS));
}

TEST_CASE("util_platform_matches_platform_id: POSIX covers darwin and linux") {
  CHECK(envy::util_platform_matches_platform_id({ "darwin" }, envy::platform_id::POSIX));
  CHECK(envy::util_platform_matches_platform_id({ "linux" }, envy::platform_id::POSIX));
  CHECK_FALSE(
      envy::util_platform_matches_platform_id({ "windows" }, envy::platform_id::POSIX));
}

TEST_CASE("util_platform_matches_platform_id: WINDOWS covers windows") {
  CHECK(
      envy::util_platform_matches_platform_id({ "windows" }, envy::platform_id::WINDOWS));
  CHECK_FALSE(
      envy::util_platform_matches_platform_id({ "darwin" }, envy::platform_id::WINDOWS));
  CHECK_FALSE(
      envy::util_platform_matches_platform_id({ "linux" }, envy::platform_id::WINDOWS));
}

TEST_CASE("util_platform_matches_platform_id: OS-arch constraint extracts OS") {
  CHECK(envy::util_platform_matches_platform_id({ "linux-x86_64" },
                                                envy::platform_id::POSIX));
  CHECK_FALSE(envy::util_platform_matches_platform_id({ "linux-x86_64" },
                                                      envy::platform_id::WINDOWS));
}

TEST_CASE("util_is_safe_path_component") {
  CHECK(envy::util_is_safe_path_component("tools.gcc@14.2"));
  CHECK(envy::util_is_safe_path_component("a-b_c.d@1"));
  CHECK(envy::util_is_safe_path_component("..."));  // odd but a plain filename
  CHECK(envy::util_is_safe_path_component("a..b"));

  CHECK_FALSE(envy::util_is_safe_path_component(""));
  CHECK_FALSE(envy::util_is_safe_path_component("."));
  CHECK_FALSE(envy::util_is_safe_path_component(".."));
  CHECK_FALSE(envy::util_is_safe_path_component("a/b"));
  CHECK_FALSE(envy::util_is_safe_path_component("a\\b"));
  CHECK_FALSE(envy::util_is_safe_path_component("../evil@1.0"));
  CHECK_FALSE(envy::util_is_safe_path_component("foo.bar/../../../evil@1.0"));
  CHECK_FALSE(envy::util_is_safe_path_component("C:evil"));
  CHECK_FALSE(envy::util_is_safe_path_component("a b"));
  CHECK_FALSE(envy::util_is_safe_path_component("a\tb"));

  // Non-ASCII bytes must be rejected regardless of locale (std::isalnum could
  // otherwise accept high-bit UTF-8 bytes under a non-"C" locale).
  CHECK_FALSE(envy::util_is_safe_path_component("caf\xc3\xa9"));   // "café" (UTF-8)
  CHECK_FALSE(envy::util_is_safe_path_component("\xe4\xbd\xa0"));  // "你" (UTF-8)
  CHECK_FALSE(envy::util_is_safe_path_component(std::string_view{ "\xff\xfe", 2 }));
}

TEST_CASE("util_ascii_is_alpha/alnum are locale-independent ASCII only") {
  CHECK(envy::util_ascii_is_alpha('a'));
  CHECK(envy::util_ascii_is_alpha('Z'));
  CHECK(envy::util_ascii_is_alnum('0'));
  CHECK_FALSE(envy::util_ascii_is_alpha('0'));
  CHECK_FALSE(envy::util_ascii_is_alpha('_'));
  CHECK_FALSE(envy::util_ascii_is_alnum(' '));
  CHECK_FALSE(envy::util_ascii_is_alpha(static_cast<char>(0xc3)));  // UTF-8 lead byte
  CHECK_FALSE(envy::util_ascii_is_alnum(static_cast<char>(0xe9)));
}

namespace {

// The CWD as util_canonical_path would render it. current_path() is the raw spelling the
// process was started with -- Windows keeps a symlink or junction in it, and comparing a
// resolved result against an unresolved expectation fails on such a checkout.
std::filesystem::path canonical_cwd() {
  std::error_code ec;
  auto const resolved{ std::filesystem::weakly_canonical(std::filesystem::current_path(),
                                                         ec) };
  return ec ? std::filesystem::current_path() : resolved;
}

}  // namespace

TEST_CASE("util_canonical_path makes a relative path absolute") {
  auto const abs{ envy::util_canonical_path(std::filesystem::path{ "." }) };
  CHECK(abs.is_absolute());
  CHECK(abs == canonical_cwd());
}

TEST_CASE("util_canonical_path normalizes dot segments away") {
  namespace fs = std::filesystem;
  // discover() walks upward with parent_path(); a surviving "." or ".." would make it
  // revisit the same directory or skip one. The '.' shape is what envy.bat's "%~dp0."
  // hands in.
  auto const cwd{ canonical_cwd() };
  REQUIRE(fs::exists(cwd / "test_data"));
  CHECK(envy::util_canonical_path(cwd / ".") == cwd);
  CHECK(envy::util_canonical_path(cwd / "test_data" / "..") == cwd);
}

TEST_CASE("util_canonical_path keeps a path whose tail does not exist") {
  // weakly_canonical resolves the existing prefix and leaves the rest alone, so the
  // expectation has to start from the resolved CWD too.
  auto const missing{ canonical_cwd() / "no-such-dir-9d3f" / "deeper" };
  CHECK(envy::util_canonical_path(missing) == missing);
}

TEST_CASE("util_canonical_path is idempotent") {
  auto const once{ envy::util_canonical_path(std::filesystem::path{ "." }) };
  CHECK(envy::util_canonical_path(once) == once);
}

TEST_CASE("util_canonical_path_keep_leaf normalizes like util_canonical_path") {
  // A symlinked leaf staying a link is covered by test_spec_cache_key.py: no fs writes.
  auto const cwd{ canonical_cwd() };
  REQUIRE(std::filesystem::exists(cwd / "test_data"));
  CHECK(envy::util_canonical_path_keep_leaf(cwd / "test_data" / ".." / "test_data") ==
        cwd / "test_data");
  CHECK(envy::util_canonical_path_keep_leaf(cwd / "test_data" / "") == cwd / "test_data");
  CHECK(envy::util_canonical_path_keep_leaf(cwd / "no-such-9d3f") == cwd / "no-such-9d3f");
  CHECK(envy::util_canonical_path_keep_leaf(std::filesystem::path{ "test_data" }) ==
        cwd / "test_data");
}

TEST_CASE("an exception the C++ runtime throws from its own code is a std::exception") {
  // Under -fno-rtti, macOS code can't match libc++.dylib's typeinfo: envy builds with
  // RTTI.
  CHECK_THROWS_AS(static_cast<void>(std::stoi("not a number")), std::exception);
}
