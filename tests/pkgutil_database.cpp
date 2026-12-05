#include <libpkgcore/db_lock.h>
#include <libpkgcore/pkgutil.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <iterator>
#include <sys/wait.h>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

static_assert(!std::is_copy_constructible<db_lock>::value,
              "database lock must not be copyable");
static_assert(!std::is_copy_assignable<db_lock>::value,
              "database lock must not be copy-assignable");
static_assert(!std::is_copy_constructible<pkgutil>::value &&
              !std::is_copy_assignable<pkgutil>::value,
              "a database session must not copy its lock or snapshot");

namespace {

void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

template<class Operation>
void rejects(Operation operation, const char* message)
{
  try { operation(); }
  catch (const std::runtime_error&) { return; }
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

std::string read_file(const std::string& path)
{
  std::ifstream in(path);
  require(static_cast<bool>(in), "could not read database fixture");
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void session_authority()
{
  fixture first("first\n1\nusr/bin/first\n\n");
  fixture second("second\n1\nusr/bin/second\n\n");
  fixture invalid("truncated\n");
  const auto before = read_file(first.filename());
  const pkgutil::pkginfo_t info{"1", {"usr/bin/first"}};

  pkgutil unopened("unopened");
  rejects([&] { unopened.getPackages(); }, "unopened snapshot query accepted");
  rejects([&] { unopened.db_find_pkg("first"); }, "unopened lookup accepted");

  {
    pkgutil reader("reader"), another("another"), writer("writer");
    reader.db_open(first.root, false);
    another.db_open(first.root, false);
    require(reader.db_find_pkg("first"), "shared session cannot read");
    require(reader.db_find_conflicts("other", info).count("usr/bin/first") == 1,
            "shared session cannot inspect conflicts");
    rejects([&] { writer.db_open(first.root, true); }, "writer acquired shared session");
    rejects([&] { writer.getPackages(); }, "failed open published a snapshot");
    rejects([&] { reader.db_open(first.root, true); }, "shared session silently upgraded");
    rejects([&] { reader.db_add_pkg("other", info); }, "shared session added a package");
    rejects([&] { reader.db_rm_pkg("first"); }, "shared session removed a package");
    rejects([&] { reader.db_rm_files(info.files, {}); }, "shared session removed files");
    rejects([&] { reader.db_commit(); }, "shared session committed a database");
    rejects([&] { reader.pkg_install("missing", {}, {}, false); }, "shared session installed a package");
    rejects([&] { reader.ldconfig(); }, "shared session invoked ldconfig");
    require(reader.db_find_pkg("first") && !reader.db_find_pkg("other") &&
            read_file(first.filename()) == before, "shared session changed state");
    reader.db_open(first.root, false); // Reload without taking a second flock.
  }

  {
    pkgutil writer("writer"), blocked("blocked");
    writer.db_open(first.root, true);
    require(exclusive_blocked(first.root), "exclusive session does not hold flock");
    rejects([&] { blocked.db_open(first.root, false); }, "reader entered exclusive session");
    const pid_t child = fork();
    require(child >= 0, "fork failed");
    if (child == 0)
    {
      try { pkgutil contender("contender"); contender.db_open(first.root, true); }
      catch (const std::runtime_error&) { _exit(0); }
      _exit(1);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "child writer entered exclusive session");
    rejects([&] { writer.db_open(invalid.root, true); }, "invalid root accepted");
    require(exclusive_blocked(first.root) && writer.db_find_pkg("first"),
            "failed root switch lost old lock or snapshot");
    { db_lock available(invalid.root); } // Failed open released the tentative lock.
    writer.db_open(second.root, true);
    require(!writer.db_find_pkg("first") && writer.db_find_pkg("second") &&
            exclusive_blocked(second.root), "root switch did not bind new lock and snapshot");
    { db_lock available(first.root); } // Successful switch released the old lock.
    rejects([&] { writer.db_open(second.root, false); }, "writer silently downgraded");
    require(exclusive_blocked(second.root), "failed mode switch released writer lock");
  }
  { db_lock available(second.root); } // Destruction releases the session lock.
}

// Temporarily substitute a pathname while retaining the original object.
// The fixture is restored even if a regression assertion throws.
struct displaced
{
  std::string path, saved;
  explicit displaced(const std::string& path) : path(path), saved(path + ".saved")
  { require(rename(path.c_str(), saved.c_str()) == 0, "displace fixture failed"); }
  ~displaced()
  {
    unlink(path.c_str());
    rmdir(path.c_str());
    rename(saved.c_str(), path.c_str());
  }
};

void database_path_authority()
{
  fixture f("first\n1\nowned\n\n"), outside("outside\n1\nforeign\n\n");
  const auto before = read_file(outside.filename());
  const auto directory = f.root + "/" + pkgutil::PKG_DIR;
  const auto outside_directory = outside.root + "/" + pkgutil::PKG_DIR;
  {
    displaced moved(directory);
    require(symlink(outside_directory.c_str(), directory.c_str()) == 0,
            "state directory symlink fixture failed");
    pkgutil util("alias");
    rejects([&] { util.db_open(f.root, true); }, "symlink state directory accepted");
    rejects([&] { db_lock lock(f.root); }, "symlink database lock acquired");
    require(read_file(outside.filename()) == before, "outside database changed");
  }
  {
    displaced moved(f.filename());
    require(symlink(outside.filename().c_str(), f.filename().c_str()) == 0,
            "database symlink fixture failed");
    pkgutil util("alias");
    rejects([&] { util.db_open(f.root, true); }, "symlink database accepted");
    { db_lock available(f.root); }
  }
  {
    displaced moved(f.filename());
    require(mkfifo(f.filename().c_str(), 0600) == 0, "FIFO fixture failed");
    pkgutil util("fifo");
    rejects([&] { util.db_open(f.root, false); }, "FIFO database accepted");
  }
  pkgutil util("authority");
  util.db_open(f.root, true);
  {
    displaced moved(directory);
    require(mkdir(directory.c_str(), 0700) == 0, "replace state directory failed");
    rejects([&] { util.db_commit(); }, "commit used a replaced database directory");
    rejects([&] { util.db_rm_pkg("first"); }, "mutation used a replaced database directory");
    rejects([&] { util.db_open(f.root, true); }, "reload silently changed lock authority");
    require(util.db_find_pkg("first"), "failed mutation lost old ownership");
  }
  {
    displaced moved(f.root);
    require(mkdir(f.root.c_str(), 0700) == 0, "replace root failed");
    rejects([&] { util.db_rm_pkg("first"); }, "mutation accepted a replaced root");
  }
  {
    displaced moved(f.filename());
    require(symlink(outside.filename().c_str(), f.filename().c_str()) == 0,
            "replace database with symlink failed");
    rejects([&] { util.db_commit(); }, "commit accepted a symlink database");
  }
  for (const auto& suffix : {".backup", ".incomplete_transaction"})
    require(symlink(outside.filename().c_str(), (f.filename() + suffix).c_str()) == 0,
            "transaction symlink fixture failed");
  util.db_commit(); // Stale transaction symlinks are removed as objects, not followed.
  util.db_open(f.root, true);
  require(util.db_find_pkg("first") && read_file(outside.filename()) == before,
          "transaction touched another database");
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

    session_authority();
    database_path_authority();

    fixture first("first\n1\nusr/bin/first\n\n");
    fixture second("second\n2\nusr/bin/second\n\n");
    fixture invalid("truncated\n");

    {
      db_lock reader(first.root, false);
      db_lock another(first.root, false);
      require(exclusive_blocked(first.root), "writer acquired shared-locked database");
    }
    {
      db_lock writer(first.root, true);
      require(exclusive_blocked(first.root), "second writer acquired locked database");
    }

    pkgutil util("database-test");
    util.db_open(first.root, true);
    require(util.db_find_pkg("first"), "first snapshot missing");
    util.db_open(second.root, true);
    require(!util.db_find_pkg("first") && util.db_find_pkg("second"),
            "previous root leaked into new snapshot");

    try
    {
      util.db_open(invalid.root, true);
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
    util.db_open(second.root, true);
    require(util.getPackages().at("installed").files == installed.files,
            "installed manifest was not preserved");
    util.db_open(first.root, true);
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
