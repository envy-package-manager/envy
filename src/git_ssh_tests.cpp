#include "git_ssh.h"

#include "doctest.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace envy {
namespace {

using strings = std::vector<std::string>;

void check_target(std::string_view url,
                  std::string_view host,
                  std::string_view port,
                  std::string_view path) {
  CAPTURE(url);
  auto const t{ git_ssh_parse(url) };
  CHECK(t.host == host);
  CHECK(t.port == port);
  CHECK(t.path == path);
}

std::string command_for(std::string_view url) {
  return git_ssh_args("wrapper", git_ssh_parse(url), std::chrono::seconds{ 1 }).back();
}

}  // namespace

TEST_CASE("git_ssh_parse: urls") {
  check_target("ssh://git@host/org/repo.git", "git@host", "", "/org/repo.git");
  check_target("git+ssh://host:2222/r", "host", "2222", "/r");
  check_target("SSH+GIT://host:/r", "host", "", "/r");
  check_target("ssh://host/~/r", "host", "", "~/r");
  check_target("ssh://host/~amy/r", "host", "", "~amy/r");
  check_target("ssh://u@[2001:db8::1]:22/r", "u@2001:db8::1", "22", "/r");
  check_target("ssh://[::1]/r", "::1", "", "/r");
  check_target("ssh://a%40b@host/x%20y/%5Bz%5D", "a@b@host", "", "/x y/[z]");
}

TEST_CASE("git_ssh_parse: scp-style, where the path is taken as written") {
  check_target("git@host:org/repo.git", "git@host", "", "org/repo.git");
  check_target("host:/srv/r", "host", "", "/srv/r");
  check_target("git@host:a:b/%20", "git@host", "", "a:b/%20");
  check_target("[git@host:2222]:r", "git@host", "2222", "r");
  check_target("u@[::1]:r", "u@::1", "", "r");
}

TEST_CASE("git_ssh_parse: refuses what ssh or a shell would misread") {
  for (std::string const url : {
           "ssh://-oProxyCommand=id/r",
           "-oProxyCommand=id:r",
           "ssh://%2DoProxyCommand=id/r",
           "host:--upload-pack=id",
           "ssh://h$(id)/r",
           "ssh://h`id`/r",
           "ssh://h;id/r",
           "ssh://h%20-x/r",
           "ssh://h%0Aid/r",
           "ssh://h/r%0Aid",
           "ssh://h/r%00",
           "ssh://[::1]junk/r",
           "ssh://[::1]%0A/r",
           "ssh://junk[::1]/r",
           "[::1]junk:r",
           "ssh://h:22x/r",
           "ssh://h:-1/r",
           "ssh:///r",
           "ssh://git@/r",
           "ssh://h",
           "ssh://h/",
           "h:",
       }) {
    CAPTURE(url);
    CHECK_THROWS_AS(git_ssh_parse(url), std::runtime_error);
  }
}

TEST_CASE("git_ssh_words: as sh splits them, but nothing is expanded") {
  CHECK(git_ssh_words("ssh -i 'C:/my keys/id'") ==
        strings{ "ssh", "-i", "C:/my keys/id" });
  CHECK(git_ssh_words(R"("/opt/PuTTY Tools/plink" -i key)") ==
        strings{ "/opt/PuTTY Tools/plink", "-i", "key" });
  CHECK(git_ssh_words(R"(/opt/my\ ssh/s"s"'h' a\\b)") ==
        strings{ "/opt/my ssh/ssh", R"(a\b)" });
  CHECK(git_ssh_words(R"("C:\Program Files\ssh.exe" "\"\\\$x")") ==
        strings{ R"(C:\Program Files\ssh.exe)", R"("\$x)" });
  CHECK(git_ssh_words(" \tssh\n '' \"\" ") == strings{ "ssh", "", "" });
  CHECK(git_ssh_words(R"('a\b' $HOME ~/k)") == strings{ R"(a\b)", "$HOME", "~/k" });
  CHECK(git_ssh_words(" \t").empty());
}

TEST_CASE("git_ssh_args: the far end's shell sees one quoted path") {
  CHECK(command_for("h:a b") == "git-upload-pack 'a b'");
  CHECK(command_for("h:a'; id; '") == R"(git-upload-pack 'a'\''; id; '\''')");
  CHECK(command_for("h:a!b") == R"(git-upload-pack 'a'\!'b')");
  CHECK(command_for("ssh://h/$(id)`id`\\") == "git-upload-pack '/$(id)`id`\\'");
}

TEST_CASE("git_ssh_args: options are only what the program is known to take") {
  auto const args{ [](std::string_view program) {
    auto out{ git_ssh_args(program,
                           { .host = "u@h", .port = "22", .path = "r" },
                           std::chrono::milliseconds{ 1500 }) };
    REQUIRE(out.size() >= 2);
    CHECK(out[out.size() - 2] == "u@h");
    CHECK(out.back() == "git-upload-pack 'r'");
    out.resize(out.size() - 2);
    return out;
  } };
  strings const openssh{ "-Tx",
                         "-oBatchMode=yes",
                         "-oClearAllForwardings=yes",
                         "-oControlMaster=no",
                         "-oConnectTimeout=2",
                         "-p",
                         "22" };
  CHECK(args("ssh") == openssh);
  CHECK(args("/usr/bin/ssh") == openssh);
  CHECK(args("C:\\Program Files\\OpenSSH\\SSH.EXE") == openssh);
  CHECK(args("/opt/my ssh/ssh") == openssh);
  CHECK(args("C:/putty/plink.exe") == strings{ "-ssh", "-batch", "-P", "22" });
  CHECK(args("/usr/bin/ssh-wrapper") == strings{ "-p", "22" });
}

TEST_CASE("git_ssh_refused: an answer is final, an unreachable host is not") {
  CHECK(git_ssh_refused("git@h: Permission denied (publickey)."));
  CHECK(git_ssh_refused("Host key verification failed."));
  CHECK(git_ssh_refused("Unable to negotiate with h: no matching host key type found."));
  CHECK_FALSE(git_ssh_refused("ssh: Could not resolve hostname h: Name not known"));
  CHECK_FALSE(git_ssh_refused("ssh: connect to host h port 22: Connection refused"));
  CHECK_FALSE(git_ssh_refused(""));
}

}  // namespace envy
