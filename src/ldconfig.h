#pragma once

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

namespace pkgcore_detail {

// The child must not run inherited C++ destructors or flush parent streams.
static inline void run_ldconfig(const char* executable, const std::string& root)
{
  const pid_t pid = fork();
  if (pid == -1)
    throw std::runtime_error(std::string("fork() failed: ") + strerror(errno));

  if (pid == 0)
  {
    execl(executable, executable, "-r", root.c_str(),
          static_cast<char*>(nullptr));
    _exit(127);
  }

  int status;
  pid_t waited;
  do
  {
    waited = waitpid(pid, &status, 0);
  }
  while (waited == -1 && errno == EINTR);

  if (waited == -1)
    throw std::runtime_error(std::string("waitpid() failed: ") + strerror(errno));

  const std::string command(executable);
  if (WIFEXITED(status))
  {
    const int code = WEXITSTATUS(status);
    if (code == 0)
      return;
    throw std::runtime_error(command + " exited with status " +
                             std::to_string(code));
  }
  if (WIFSIGNALED(status))
    throw std::runtime_error(command + " terminated by signal " +
                             std::to_string(WTERMSIG(status)));

  throw std::runtime_error(command + " did not exit normally");
}

} // namespace pkgcore_detail
