#include "ldconfig.h"

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

bool fails(const char* executable, const std::string& mode,
           const std::string& diagnostic)
{
  try
  {
    pkgcore_detail::run_ldconfig(executable, mode);
  }
  catch (const std::runtime_error& error)
  {
    return std::string(error.what()).find(diagnostic) != std::string::npos;
  }
  return false;
}

} // namespace

int main(int argc, char** argv)
{
  // Act as a controlled substitute for ldconfig. Never run host ldconfig.
  if (argc == 3 && std::string(argv[1]) == "-r")
  {
    const std::string mode(argv[2]);
    if (mode == "success")
      return 0;
    if (mode == "signal")
    {
      raise(SIGKILL);
      return 99;
    }
    return 42;
  }

  pkgcore_detail::run_ldconfig(argv[0], "success");
  if (!fails(argv[0], "failure", "status 42") ||
      !fails(argv[0], "signal", "signal " + std::to_string(SIGKILL)) ||
      !fails("/dev/null/ldconfig", "failure", "status 127"))
  {
    std::cerr << "ldconfig failure was not propagated" << std::endl;
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
