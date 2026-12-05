#include <libpkgcore/db_lock.h>
#include <libpkgcore/pkgutil.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

static_assert(!std::is_copy_constructible<db_lock>::value,
              "database lock must not be copyable");
static_assert(!std::is_copy_assignable<db_lock>::value,
              "database lock must not be copy-assignable");

namespace {

void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

struct fixture
{
  std::string root;
  std::vector<std::string> directories;

  explicit fixture(const char* record)
  {
    char path[] = "/tmp/libpkgcore-db-XXXXXX";
    require(mkdtemp(path) != nullptr, "mkdtemp failed");
    root = path;
    try
    {
      const std::string directory(pkgutil::PKG_DIR);
      require(!directory.empty() && directory.front() != '/',
              "package directory must be root-relative");
      for (std::size_t pos = 0;;)
      {
        pos = directory.find('/', pos);
        const std::string current = root + "/" + directory.substr(0, pos);
        require(mkdir(current.c_str(), 0700) == 0, "mkdir failed");
        directories.push_back(current);
        if (pos == std::string::npos)
          break;
        ++pos;
      }
      std::ofstream db(filename());
      db << record;
      db.close();
      require(static_cast<bool>(db), "could not write fixture database");
    }
    catch (...)
    {
      cleanup();
      throw;
    }
  }

  std::string filename() const { return root + "/" + pkgutil::PKG_DB; }

  void cleanup() const
  {
    unlink(filename().c_str());
    unlink((filename() + ".backup").c_str());
    unlink((filename() + ".incomplete_transaction").c_str());
    for (auto i = directories.rbegin(); i != directories.rend(); ++i)
      rmdir(i->c_str());
    rmdir(root.c_str());
  }

  ~fixture() { cleanup(); }
};

bool exclusive_blocked(const std::string& root)
{
  try
  {
    db_lock writer(root, true);
  }
  catch (const std::runtime_error& error)
  {
    return std::string(error.what()).find("currently locked") != std::string::npos;
  }
  return false;
}

} // namespace

int main(int argc, char** argv)
{
  try
  {
    require(argc == 3, "expected configured state and config directories");
    const std::string state(argv[1]);
    const std::string config(argv[2]);
    require(std::string(pkgutil::PKG_DIR) == (state.empty() ? "pkg" : state + "/pkg"),
            "incorrect package state directory");
    require(std::string(pkgutil::PKG_DB) == std::string(pkgutil::PKG_DIR) + "/db",
            "incorrect database path");
    require(std::string(pkgutil::PKG_REJECTED) == std::string(pkgutil::PKG_DIR) + "/rejected",
            "incorrect rejected path");
    require(std::string(pkgutil::LDCONFIG_CONF) == (config.empty() ? "ld.so.conf" : config + "/ld.so.conf"),
            "incorrect linker configuration path");

    fixture first("first\n1\nusr/bin/first\n\n");
    fixture second("second\n2\nusr/bin/second\n\n");
    fixture invalid("truncated\n");

    {
      db_lock reader(first.root, false);
      db_lock another(first.root, false);
      require(exclusive_blocked(first.root), "writer acquired shared-locked database");
    }
    db_lock writer(first.root, true);
    require(exclusive_blocked(first.root), "second writer acquired locked database");
    db_lock second_writer(second.root, true);
    db_lock invalid_reader(invalid.root, false);

    pkgutil util("database-test");
    util.db_open(first.root);
    require(util.db_find_pkg("first"), "first snapshot missing");
    util.db_open(second.root);
    require(!util.db_find_pkg("first") && util.db_find_pkg("second"),
            "previous root leaked into new snapshot");

    try
    {
      util.db_open(invalid.root);
      throw std::logic_error("truncated database accepted");
    }
    catch (const std::runtime_error&) {}
    require(util.db_find_pkg("second") && !util.db_find_pkg("truncated"),
            "failed open changed active snapshot");

    pkgutil::pkginfo_t installed;
    installed.version = "3";
    installed.files.insert("usr/bin/installed");
    util.db_add_pkg("installed", installed);
    util.db_commit();
    util.db_open(second.root);
    require(util.getPackages().at("installed").files == installed.files,
            "installed manifest was not preserved");
    util.db_open(first.root);
    require(util.db_find_pkg("first") && !util.db_find_pkg("installed"),
            "commit modified the wrong root");
  }
  catch (const std::exception& error)
  {
    std::cerr << error.what() << std::endl;
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
