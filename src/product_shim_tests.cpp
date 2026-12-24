#include "product_shim.h"

#include "bootstrap.h"
#include "doctest.h"

#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using argv_t = std::vector<std::string>;

argv_t split(char const *cmdline) { return envy::product_shim_split(cmdline); }

}  // namespace

TEST_CASE("product_shim_split: blanks separate; runs of them and trailing ones vanish") {
  CHECK(split("tool a b") == argv_t{ "tool", "a", "b" });
  CHECK(split("tool\ta \t b  ") == argv_t{ "tool", "a", "b" });
  CHECK(split("tool") == argv_t{ "tool" });
  CHECK(split("") == argv_t{ "" });
}

TEST_CASE("product_shim_split: argv[0] toggles quotes and escapes nothing") {
  CHECK(split(R"("C:\Program Files\bin\tool.exe" a)") ==
        argv_t{ R"(C:\Program Files\bin\tool.exe)", "a" });
  CHECK(split(R"("C:\bin\"x y)") == argv_t{ R"(C:\bin\x)", "y" });
  CHECK(split(R"(C:\bin\tool.exe "a b")") == argv_t{ R"(C:\bin\tool.exe)", "a b" });
}

TEST_CASE("product_shim_split: quotes group, and vanish mid-argument") {
  CHECK(split(R"(t "a b" c)") == argv_t{ "t", "a b", "c" });
  CHECK(split(R"(t a"b c"d)") == argv_t{ "t", "ab cd" });
  CHECK(split(R"(t "" "")") == argv_t{ "t", "", "" });
  CHECK(split(R"(t "unterminated arg)") == argv_t{ "t", "unterminated arg" });
}

TEST_CASE("product_shim_split: \"\" inside quotes is a literal quote, still quoted") {
  CHECK(split(R"(t "a""b c")") == argv_t{ "t", R"(a"b c)" });
  CHECK(split(R"(t """")") == argv_t{ "t", R"(")" });
}

TEST_CASE("product_shim_split: backslashes are literal unless a quote follows") {
  CHECK(split(R"(t a\\b c\)") == argv_t{ "t", R"(a\\b)", R"(c\)" });
  CHECK(split(R"(t a\"b)") == argv_t{ "t", R"(a"b)" });            // 1: literal quote
  CHECK(split(R"(t "a\\" b)") == argv_t{ "t", R"(a\)", "b" });     // 2: one, quote ends
  CHECK(split(R"(t a\\\"b)") == argv_t{ "t", R"(a\"b)" });         // 3: one and a quote
  CHECK(split(R"(t "C:\dir\\")") == argv_t{ "t", R"(C:\dir\)" });  // a quoted dir
}

TEST_CASE("product_shim_split: cmd's metacharacters are ordinary bytes") {
  CHECK(split(R"(t a&b %PATH% ^x !y! "<|>")") ==
        argv_t{ "t", "a&b", "%PATH%", "^x", "!y!", "<|>" });
}

TEST_CASE("product_shim_split: UTF-8 passes through whole") {
  CHECK(split("t \"h\xc3\xa9llo w\xc3\xb6rld\" \xe2\x82\xac") ==
        argv_t{ "t", "h\xc3\xa9llo w\xc3\xb6rld", "\xe2\x82\xac" });
}

TEST_CASE("product_shim_argv: envy.bat's bare --project becomes `bin <name>`") {
  std::string const cmdline{ R"("C:\p\bin\gn.exe" gen "" "out dir")" };
  auto const out{
    envy::product_shim_argv({ "envy.exe", "--project", R"(C:\p\bin\.)" }, "gn", &cmdline)
  };
  REQUIRE(out.has_value());
  CHECK(*out == argv_t{ "envy.exe",
                        "--project",
                        R"(C:\p\bin\.)",
                        "bin",
                        "gn",
                        "--",
                        "gen",
                        "",
                        "out dir" });
}

TEST_CASE("product_shim_argv: a command line of the shim alone, or none, has no args") {
  for (char const *cmdline : { "gn.exe", "" }) {
    std::string const text{ cmdline };
    auto const out{
      envy::product_shim_argv({ "envy.exe", "--project", "bin" }, "gn", &text)
    };
    REQUIRE(out.has_value());
    CHECK(*out == argv_t{ "envy.exe", "--project", "bin", "bin", "gn", "--" });
  }
}

TEST_CASE("product_shim_argv: any other argv is not the shim's") {
  // envy.bat's cold path runs `cache --self-deploy` under the shim's environment.
  std::string const cmdline{ "gn" };
  auto const shim{ [&](argv_t const &argv, char const *product) {
    return envy::product_shim_argv(argv, product, &cmdline).has_value();
  } };
  CHECK_FALSE(shim({ "envy.exe", "--project", "bin", "cache", "--self-deploy" }, "gn"));
  CHECK_FALSE(shim({ "envy.exe", "--manifest", "x" }, "gn"));
  CHECK_FALSE(shim({ "envy.exe" }, "gn"));
  CHECK_FALSE(shim({ "envy.exe", "--project", "bin" }, ""));
  CHECK_FALSE(
      envy::product_shim_argv({ "envy.exe", "--project", "bin", "cache" }, "gn", nullptr)
          .has_value());  // nor needs its command line
  CHECK_FALSE(envy::product_shim_argv({ "envy.exe", "--project", "bin" }, "", nullptr)
                  .has_value());  // no name, no shim: nothing would run without its args
}

TEST_CASE("product_shim_argv: the shim's argv without its command line is an error") {
  // Never an empty argv in place of the caller's: the tool must not run at all.
  CHECK_THROWS_WITH_AS(
      envy::product_shim_argv({ "envy.exe", "--project", "bin" }, "gn", nullptr),
      "ENVY_SHIM_CMDLINE is not set: 'gn' would run without its arguments",
      std::runtime_error);
}

// What marks a bin-dir file envy's, the shim included: install replaces only those.

TEST_CASE("bootstrap_head_is_envy_managed: the shim's line follows MZ in its DOS header") {
  std::string shim{ "MZ\n# envy-managed schema \"8\" source \"0123456789ab\"\n" };
  shim.resize(0x3C, '\0');
  shim.append(std::string_view{ "\x80\0\0\0PE\0\0", 8 });
  CHECK(envy::bootstrap_head_is_envy_managed(shim));

  std::string other{ "MZ\x90\0\x03\0\0\0\x04\0\0\0\xff\xff", 14 };
  other += "This program cannot be run in DOS mode.\r\r\n$";
  CHECK_FALSE(envy::bootstrap_head_is_envy_managed(other));  // anyone else's exe
}

TEST_CASE("bootstrap_head_is_envy_managed: a comment in the first three lines claims") {
  for (char const *head : { "# envy-managed\n",
                            "@echo off\r\nrem envy-managed schema \"7\"\r\n",
                            "@echo off\r\nREM envy-managed\r\n",
                            "\t:: envy-managed\n",
                            "@rem envy-managed\n",
                            "#!/bin/sh\n#\n  # envy-managed\n" }) {
    CAPTURE(head);
    CHECK(envy::bootstrap_head_is_envy_managed(head));
  }
  for (char const *head : { "#!/bin/sh\n#\n#\n# envy-managed\n",  // the fourth line
                            "local marker = 'envy-managed'\n",    // no comment
                            "echo envy-managed\n",
                            "remark envy-managed\n",
                            // A mention: the marker opens the comment, or is no claim.
                            "#!/bin/sh\n# NOT envy-managed: hand-written\n",
                            "rem the rest here is envy-managed\r\n",
                            "# not-envy-managed\n" }) {
    CAPTURE(head);
    CHECK_FALSE(envy::bootstrap_head_is_envy_managed(head));
  }
}

TEST_CASE("bootstrap_head_is_envy_managed: nothing past the bounded head counts") {
  // As bootstrap_is_envy_managed reads a file: a marker it would cut off is no claim.
  auto const head_with_marker_at{ [](std::size_t at) {
    return std::string(at - 1, 'x') + "\n# envy-managed\n";
  } };
  std::size_t const fits{ envy::kBootstrapManagedHead - sizeof "# envy-managed" + 1 };
  CHECK(envy::bootstrap_head_is_envy_managed(head_with_marker_at(fits)));
  CHECK_FALSE(envy::bootstrap_head_is_envy_managed(head_with_marker_at(fits + 1)));
}
