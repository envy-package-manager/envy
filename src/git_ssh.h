#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace envy {

// Gives libgit2 its ssh transport: the host's own `ssh`, so ~/.ssh/config, agents, jump
// hosts and every key type work as for git. Call once, after git_libgit2_init.
void git_ssh_register();

struct git_ssh_target {
  std::string host;  // [user@]host, one argument to ssh
  std::string port;  // empty for ssh's own choice
  std::string path;  // as the far end's git-upload-pack takes it
};

// ssh://[user@]host[:port]/path (git+ssh:// and ssh+git:// too) or [user@]host:path, as
// git reads them. Throws for a part that ssh, or the shell behind it, would misread.
git_ssh_target git_ssh_parse(std::string_view url);

// A command line's words, as sh splits and unquotes them. Nothing is expanded.
std::vector<std::string> git_ssh_words(std::string_view command);

// What `program` takes after its name to run git-upload-pack at `target`. An OpenSSH is
// told not to prompt or forward, plink how it spells -p; of a wrapper nothing is assumed.
std::vector<std::string> git_ssh_args(std::string_view program,
                                      git_ssh_target const &target,
                                      std::chrono::milliseconds connect);

// Whether what ssh said before it exited 255 is an answer, which a retry won't change,
// rather than a host that could not be reached.
bool git_ssh_refused(std::string_view said);

}  // namespace envy
