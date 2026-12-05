#include <libpkgcore/db_lock.h>
#include <libpkgcore/fs_utils.h>
#include <libpkgcore/pkgutil.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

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

// All paths, including failure fixtures, live in this disposable root.
struct fixture
{
  std::string root;
  std::vector<std::string> directories, files;

  fixture()
  {
    char path[] = "/tmp/libpkgcore-removal-XXXXXX";
    require(mkdtemp(path) != nullptr, "mkdtemp failed");
    root = path;
    try
    {
      const std::string directory(pkgutil::PKG_DIR);
      for (std::size_t pos = 0;;)
      {
        pos = directory.find('/', pos);
        make_dir(directory.substr(0, pos));
        if (pos == std::string::npos) break;
        ++pos;
      }
      write(pkgutil::PKG_DB, "");
      files.push_back(pathname(std::string(pkgutil::PKG_DB) + ".backup"));
      files.push_back(pathname(std::string(pkgutil::PKG_DB) + ".incomplete_transaction"));
    }
    catch (...) { cleanup(); throw; }
  }

  std::string pathname(const std::string& path) const { return root + "/" + path; }

  void make_dir(const std::string& path)
  {
    const auto full = pathname(path);
    require(mkdir(full.c_str(), 0700) == 0, "mkdir failed");
    directories.push_back(full);
  }

  void write(const std::string& path, const std::string& content = "data")
  {
    const auto full = pathname(path);
    files.push_back(full);
    std::ofstream out(full);
    out << content;
    out.close();
    require(static_cast<bool>(out), "fixture write failed");
  }

  void link(const std::string& target, const std::string& path)
  {
    const auto full = pathname(path);
    require(symlink(target.c_str(), full.c_str()) == 0, "symlink failed");
    files.push_back(full);
  }

  bool exists(const std::string& path) const { return file_exists(pathname(path)); }

  void cleanup() const
  {
    for (const auto& dir : directories) chmod(dir.c_str(), 0700);
    for (const auto& file : files) unlink(file.c_str());
    for (auto i = directories.rbegin(); i != directories.rend(); ++i)
      rmdir(i->c_str());
    rmdir(root.c_str());
  }
  ~fixture() { cleanup(); }
};

pkgutil::pkginfo_t manifest(std::initializer_list<std::string> paths)
{
  return {"1", paths};
}

void normal_removal()
{
  fixture f;
  f.make_dir("shared-dir");
  f.make_dir("empty-after");
  f.write("shared-dir/unowned");
  f.write("empty-after/owned");
  f.write("shared");
  f.write("kept");
  f.link("missing-target", "dangling");
  db_lock lock(f.root);
  pkgutil util("removal-test");
  util.db_open(f.root);
  const auto a = manifest({"shared-dir/", "empty-after/", "empty-after/owned",
                           "shared", "kept", "dangling", "missing"});
  const auto b = manifest({"shared"});
  util.db_add_pkg("a", a);
  util.db_add_pkg("b", b);
  util.db_commit();
  util.db_rm_pkg("a", {"kept"});
  require(!util.db_find_pkg("a"), "removed package remains");
  require(util.getPackages().at("b").files == b.files, "shared ownership lost");
  require(f.exists("shared") && f.exists("kept") && f.exists("shared-dir/unowned"),
          "shared, kept or unowned content deleted");
  require(!f.exists("empty-after") && !f.exists("dangling"),
          "owned directory or dangling link remains");
  util.db_rm_pkg("a"); // Repeated removal remains harmless.
  util.db_commit();
  util.db_open(f.root);
  require(!util.db_find_pkg("a") && util.getPackages().at("b").files == b.files,
          "removal not persisted correctly");
  util.db_rm_files({"shared"}, {"shared"});
  require(f.exists("shared") && util.getPackages().at("b").files.empty(),
          "kept conflict must relinquish ownership without deleting content");
}

// An inspection failure must not masquerade as an absent path. Earlier
// successful deletions are not rolled back, but the old manifest survives.
void failed_removal(bool remove_package)
{
  fixture f;
  f.link("loop", "loop");
  f.write("z-first");
  f.write("kept");
  db_lock lock(f.root);
  pkgutil util("removal-test");
  util.db_open(f.root);
  const auto info = manifest({"loop/child", "z-first", "kept"});
  util.db_add_pkg("a", info);
  util.db_commit();
  const auto remove = [&] {
    if (remove_package) util.db_rm_pkg("a", {"kept"});
    else util.db_rm_files(info.files, {"kept"});
  };
  rejects(remove, "inspection error was swallowed");
  require(!f.exists("z-first"), "fixture did not reach partial deletion");
  require(f.exists("kept") && util.getPackages().at("a").files == info.files,
          "ownership changed on failed removal");
  util.db_open(f.root);
  require(util.getPackages().at("a").files == info.files, "disk manifest changed");
  require(unlink(f.pathname("loop").c_str()) == 0, "remove loop failed");
  remove(); // Missing paths after repair must not prevent retry.
  require(f.exists("kept"), "retry deleted kept file");
  if (remove_package) require(!util.db_find_pkg("a"), "retry retained package");
  else require(util.getPackages().at("a").files.empty(), "retry retained ownership");
}

void permission_failure()
{
  if (geteuid() == 0)
  {
    std::cout << "SKIP: permission failure requires unprivileged execution\n";
    return;
  }
  fixture f;
  f.make_dir("locked");
  f.write("locked/file");
  db_lock lock(f.root);
  pkgutil util("removal-test");
  util.db_open(f.root);
  const auto info = manifest({"locked/file"});
  util.db_add_pkg("a", info);
  require(chmod(f.pathname("locked").c_str(), 0500) == 0, "chmod failed");
  rejects([&] { util.db_rm_pkg("a"); }, "unlink failure was swallowed");
  require(f.exists("locked/file") && util.getPackages().at("a").files == info.files,
          "failed unlink lost ownership");
}

void unopened()
{
  pkgutil util("unopened-test");
  const auto info = manifest({"unused"});
  rejects([&] { util.db_add_pkg("a", info); }, "unopened add accepted");
  rejects([&] { util.db_rm_pkg("a"); }, "unopened remove accepted");
  rejects([&] { util.db_rm_files({}, {}); }, "unopened file removal accepted");
  rejects([&] { util.db_find_conflicts("a", info); }, "unopened conflict check accepted");
  rejects([&] { util.db_commit(); }, "unopened commit accepted");
  rejects([&] { util.ldconfig(); }, "unopened ldconfig accepted");
  rejects([&] { util.pkg_install("unused", {}, {}, false); }, "unopened install accepted");
}

} // namespace

int main(int argc, char** argv)
{
  try
  {
    require(argc == 2, "expected test case");
    const std::string test(argv[1]);
    if (test == "normal") normal_removal();
    else if (test == "package-failure") failed_removal(true);
    else if (test == "files-failure") failed_removal(false);
    else if (test == "permission") permission_failure();
    else if (test == "unopened") unopened();
    else throw std::runtime_error("unknown test case");
  }
  catch (const std::exception& error)
  {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
