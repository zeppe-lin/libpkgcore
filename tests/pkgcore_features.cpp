#include <libpkgcore/pkgutil.h>

#include <cstdlib>
#include <iostream>
#include <string>

int main(int argc, char** argv)
{
  if (argc != 3)
    return EXIT_FAILURE;

  unsigned int expected = PKGCORE_FEAT_NONE;
  if (std::string(argv[1]) == "true")
    expected |= PKGCORE_FEAT_ACL;
  if (std::string(argv[2]) == "true")
    expected |= PKGCORE_FEAT_XATTR;

  const unsigned int actual = pkgcore_features();
  if (actual != expected)
  {
    std::cerr << "feature mask: expected " << expected
              << ", got " << actual << std::endl;
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
