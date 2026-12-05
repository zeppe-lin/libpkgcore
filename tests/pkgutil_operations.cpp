#include <libpkgcore/db_lock.h>
#include <libpkgcore/fs_utils.h>
#include <libpkgcore/pkgutil.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/wait.h>
#include <grp.h>
#include <cerrno>
#include <unistd.h>
#include <archive.h>
#include <archive_entry.h>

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

  pkgutil util("removal-test");
  util.db_open(f.root, true);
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
  util.db_open(f.root, true);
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

  pkgutil util("removal-test");
  util.db_open(f.root, true);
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
  util.db_open(f.root, true);
  require(util.getPackages().at("a").files == info.files, "disk manifest changed");
  require(unlink(f.pathname("loop").c_str()) == 0, "remove loop failed");
  remove(); // Missing paths after repair must not prevent retry.
  require(f.exists("kept"), "retry deleted kept file");
  if (remove_package) require(!util.db_find_pkg("a"), "retry retained package");
  else require(util.getPackages().at("a").files.empty(), "retry retained ownership");
}

void permission_failure_unprivileged()
{
  require(geteuid() != 0, "permission fixture must be unprivileged");
  fixture f;
  f.make_dir("locked");
  f.write("locked/file");

  pkgutil util("removal-test");
  util.db_open(f.root, true);
  const auto info = manifest({"locked/file"});
  util.db_add_pkg("a", info);
  require(chmod(f.pathname("locked").c_str(), 0500) == 0, "chmod failed");
  try
  {
    util.db_rm_pkg("a");
    throw std::logic_error("unlink failure was swallowed");
  }
  catch (const std::runtime_error& error)
  {
    require(std::string(error.what()).find("could not remove locked/file") != std::string::npos,
            "permission fixture did not reach unlink");
  }
  require(f.exists("locked/file") && util.getPackages().at("a").files == info.files,
          "failed unlink lost ownership");
  // A write/search-only parent does not need read permission for unlink.
  require(chmod(f.pathname("locked").c_str(), 0300) == 0, "chmod failed");
  util.db_rm_pkg("a");
  require(!f.exists("locked/file") && !util.db_find_pkg("a"),
          "write/search-only directory blocked valid removal");
}

// Run the real permission test with ordinary credentials even when package
// builds invoke Meson as root. Never change credentials in the test parent.
void permission_failure()
{
  if (geteuid() != 0)
  {
    permission_failure_unprivileged();
    return;
  }
  const pid_t child = fork();
  require(child >= 0, "fork failed");
  if (child == 0)
  {
    try
    {
      require(setgroups(0, nullptr) == 0 && setgid(65534) == 0 &&
              setuid(65534) == 0, "could not drop root privileges");
      permission_failure_unprivileged();
      _exit(EXIT_SUCCESS);
    }
    catch (const std::exception& error)
    {
      std::cerr << error.what() << std::endl;
      _exit(EXIT_FAILURE);
    }
  }
  int status = 0;
  pid_t waited;
  do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
  require(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "unprivileged permission regression failed");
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

// A small real tar fixture: no external tar tool or privileged device nodes.
struct tar_entry
{
  std::string path, data, hardlink, symlink;
};

std::string make_archive(fixture& f, const std::vector<tar_entry>& entries,
                         const std::string& filename = "fixture#1.pkg.tar")
{
  const std::string path = f.pathname(filename);
  f.files.push_back(path);
  std::unique_ptr<archive, decltype(&archive_write_free)> writer(
      archive_write_new(), archive_write_free);
  require(writer != nullptr, "allocate archive writer failed");
  require(archive_write_set_format_ustar(writer.get()) == ARCHIVE_OK,
          "configure archive format failed");
  require(archive_write_set_bytes_per_block(writer.get(), 512) == ARCHIVE_OK,
          "configure tar block size failed");
  require(archive_write_open_filename(writer.get(), path.c_str()) == ARCHIVE_OK,
          "open archive fixture failed");
  for (const auto& value : entries)
  {
    std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(
        archive_entry_new(), archive_entry_free);
    require(entry != nullptr, "allocate archive entry failed");
    archive_entry_set_pathname(entry.get(), value.path.c_str());
    archive_entry_set_uid(entry.get(), getuid());
    archive_entry_set_gid(entry.get(), getgid());
    const bool directory = !value.path.empty() && value.path.back() == '/';
    archive_entry_set_perm(entry.get(), directory ? 0755 : 0644);
    archive_entry_set_filetype(entry.get(), directory ? AE_IFDIR :
                               (value.symlink.empty() ? AE_IFREG : AE_IFLNK));
    archive_entry_set_size(entry.get(), value.data.size());
    if (!value.hardlink.empty())
      archive_entry_set_hardlink(entry.get(), value.hardlink.c_str());
    if (!value.symlink.empty())
      archive_entry_set_symlink(entry.get(), value.symlink.c_str());
    require(archive_write_header(writer.get(), entry.get()) == ARCHIVE_OK,
            "write tar header failed");
    if (!value.data.empty())
      require(archive_write_data(writer.get(), value.data.data(), value.data.size()) ==
              static_cast<la_ssize_t>(value.data.size()), "write tar payload failed");
  }
  require(archive_write_close(writer.get()) == ARCHIVE_OK, "close archive failed");
  return path;
}

std::string cwd()
{
  char path[PATH_MAX];
  require(getcwd(path, sizeof(path)) != nullptr, "getcwd failed");
  return path;
}

std::string contents(const std::string& path)
{
  std::ifstream in(path);
  require(static_cast<bool>(in), "could not open extracted file");
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void normal_install()
{
  fixture f;
  const auto before = cwd();
  f.write("kept", "old configuration");
  f.write("identical", "unchanged");
  require(chmod(f.pathname("identical").c_str(), 0644) == 0, "chmod failed");
  f.make_dir(pkgutil::PKG_REJECTED);
  const auto rejected = std::string(pkgutil::PKG_REJECTED) + "/kept";
  for (const auto& path : {std::string("payload"), std::string("hard"),
                          std::string("soft"), std::string("skip"), rejected,
                          std::string(pkgutil::PKG_REJECTED) + "/identical"})
    f.files.push_back(f.pathname(path));
  const auto path = make_archive(f, {{"payload", "new data", "", ""},
                                      {"hard", "", "payload", ""},
                                      {"soft", "", "", "payload"},
                                      {"kept", "new configuration", "", ""},
                                      {"identical", "unchanged", "", ""},
                                      {"skip", "not installed", "", ""}});
  pkgutil util("archive-test");
  const auto package = util.pkg_open(path); // Archive-only operations need no root.
  require(package.first == "fixture" && package.second.version == "1", "package identity changed");
  require(package.second.files == manifest({"payload", "hard", "soft", "kept", "identical", "skip"}).files,
          "archive manifest differs");
  std::ostringstream footprint;
  auto* previous = std::cout.rdbuf(footprint.rdbuf());
  try { util.pkg_footprint(path); }
  catch (...) { std::cout.rdbuf(previous); throw; }
  std::cout.rdbuf(previous);
  const auto listing = footprint.str();
  require(listing.find("\thard\n") != std::string::npos &&
          listing.find("\tsoft -> payload\n") != std::string::npos &&
          listing.find("\tpayload\n") != std::string::npos,
          "footprint lost regular file or link records");

  util.db_open(f.root, true);
  util.pkg_install(path, {"kept", "identical"}, {"skip"}, true);
  require(cwd() == before, "installation changed caller working directory");
  require(contents(f.pathname("payload")) == "new data", "payload differs");
  require(contents(f.pathname("kept")) == "old configuration", "kept file overwritten");
  require(contents(f.pathname(rejected)) == "new configuration", "rejected file differs");
  require(!f.exists("skip"), "filtered file installed");
  require(!f.exists(std::string(pkgutil::PKG_REJECTED) + "/identical") &&
          contents(f.pathname("identical")) == "unchanged",
          "identical rejected file was not cleaned up");
  struct stat original, hard, soft;
  require(stat(f.pathname("payload").c_str(), &original) == 0 &&
          stat(f.pathname("hard").c_str(), &hard) == 0 &&
          original.st_dev == hard.st_dev && original.st_ino == hard.st_ino,
          "hardlink identity lost");
  require(lstat(f.pathname("soft").c_str(), &soft) == 0 && S_ISLNK(soft.st_mode),
          "symlink identity lost");
  auto installed = package.second;
  installed.files.erase("skip");
  util.db_add_pkg(package.first, installed);
  util.db_commit();
  util.db_open(f.root, true);
  require(util.getPackages().at("fixture").files == installed.files,
          "filtered installed manifest not persisted");
}

// A symlink is owned by the package that supplies the link, never by the
// package that supplies its target. The target need not exist at extraction.
void cross_package_symlinks()
{
  fixture f;
  for (const auto& dir : {"etc", "usr", "usr/share", "usr/share/zoneinfo", "lib", "lib32"})
    f.directories.push_back(f.pathname(dir));
  for (const auto& file : {"etc/localtime", "etc/mtab", "lib/ld-linux.so.2",
                          "usr/share/zoneinfo/UTC", "lib32/ld-linux.so.2"})
    f.files.push_back(f.pathname(file));

  const auto links = make_archive(f, {{"etc/", "", "", ""},
    {"etc/localtime", "", "", "../usr/share/zoneinfo/UTC"},
    {"etc/mtab", "", "", "../proc/self/mounts"},
    {"lib/", "", "", ""},
    {"lib/ld-linux.so.2", "", "", "/lib32/ld-linux.so.2"}}, "links#1.pkg.tar");
  const auto targets = make_archive(f, {{"usr/", "", "", ""},
    {"usr/share/", "", "", ""}, {"usr/share/zoneinfo/", "", "", ""},
    {"usr/share/zoneinfo/UTC", "timezone", "", ""},
    {"lib32/", "", "", ""}, {"lib32/ld-linux.so.2", "loader", "", ""}}, "targets#1.pkg.tar");

  pkgutil util("cross-package-symlinks");
  const auto link_pkg = util.pkg_open(links);
  const auto target_pkg = util.pkg_open(targets);
  require(link_pkg.second.files == manifest({"etc/", "etc/localtime", "etc/mtab",
              "lib/", "lib/ld-linux.so.2"}).files, "link manifest claims its target");
  std::ostringstream footprint;
  auto* previous = std::cout.rdbuf(footprint.rdbuf());
  try { util.pkg_footprint(links); }
  catch (...) { std::cout.rdbuf(previous); throw; }
  std::cout.rdbuf(previous);
  for (const auto& row : {"\tetc/localtime -> ../usr/share/zoneinfo/UTC\n",
                          "\tetc/mtab -> ../proc/self/mounts\n",
                          "\tlib/ld-linux.so.2 -> /lib32/ld-linux.so.2\n"})
    require(footprint.str().find(row) != std::string::npos, "symlink footprint changed");

  util.db_open(f.root, true);
  const auto install = [&](const std::string& archive,
                           const std::pair<std::string, pkgutil::pkginfo_t>& package) {
    require(util.db_find_conflicts(package.first, package.second).empty(),
            "false conflict between link and target owners");
    util.pkg_install(archive, {}, {}, false);
    util.db_add_pkg(package.first, package.second);
    util.db_commit();
    util.db_open(f.root, true);
  };
  const auto verify_link = [&](const std::string& path, const std::string& target) {
    char buffer[PATH_MAX];
    const auto n = readlink(f.pathname(path).c_str(), buffer, sizeof(buffer));
    require(n >= 0 && std::string(buffer, static_cast<std::size_t>(n)) == target,
            "symlink object or target changed");
  };
  install(links, link_pkg); // No target has been installed yet.
  verify_link("etc/localtime", "../usr/share/zoneinfo/UTC");
  verify_link("etc/mtab", "../proc/self/mounts");
  verify_link("lib/ld-linux.so.2", "/lib32/ld-linux.so.2");
  require(!f.exists("usr/share/zoneinfo/UTC"), "link created its target");
  install(targets, target_pkg);
  require(contents(f.pathname("etc/localtime")) == "timezone", "relative link does not resolve");
  util.db_rm_pkg("targets");
  util.db_commit();
  util.db_open(f.root, true);
  require(!f.exists("usr/share/zoneinfo/UTC") && util.db_find_pkg("links"),
          "removing target changed link ownership");
  verify_link("etc/localtime", "../usr/share/zoneinfo/UTC");
  verify_link("lib/ld-linux.so.2", "/lib32/ld-linux.so.2");
  install(targets, target_pkg);
  util.db_rm_pkg("links");
  util.db_commit();
  util.db_open(f.root, true);
  require(!f.exists("etc/localtime") && !f.exists("lib/ld-linux.so.2"),
          "link removal left a symlink behind");
  require(contents(f.pathname("usr/share/zoneinfo/UTC")) == "timezone" &&
          contents(f.pathname("lib32/ld-linux.so.2")) == "loader" &&
          util.getPackages().at("targets").files == target_pkg.second.files,
          "link removal changed target data or ownership");
}

void truncated_archive(const std::string& operation)
{
  fixture f;
  const auto before = cwd();
  f.files.push_back(f.pathname("first"));
  f.files.push_back(f.pathname("second"));
  const auto path = make_archive(f, {{"first", "complete", "", ""},
                                      {"second", "tail", "", ""}});
  // First header + padded payload are intact; second header is incomplete.
  require(truncate(path.c_str(), 1024 + 100) == 0, "truncate archive failed");
  pkgutil util("archive-test");
  if (operation == "open")
    rejects([&] { util.pkg_open(path); }, "partial archive manifest accepted");
  else if (operation == "footprint")
    rejects([&] { util.pkg_footprint(path); }, "partial archive footprint accepted");
  else
  {

    util.db_open(f.root, true);
    rejects([&] { util.pkg_install(path, {}, {}, false); }, "truncated archive installation accepted");
    require(cwd() == before, "failed installation changed caller working directory");
  }
}

void extraction_failure(bool upgrade)
{
  fixture f;
  const auto before = cwd();
  // A regular archive entry cannot replace a nonempty directory. This is
  // deterministic for both root and unprivileged users.
  f.make_dir("blocked");
  f.write("blocked/unowned");
  f.files.push_back(f.pathname("later"));
  const auto path = make_archive(f, {{"blocked", "replacement", "", ""},
                                      {"later", "later data", "", ""}});

  pkgutil util("archive-test");
  util.db_open(f.root, true);
  rejects([&] { util.pkg_install(path, {}, {}, upgrade); }, "extraction error was swallowed");
  require(cwd() == before, "failed extraction changed caller working directory");
  require(f.exists("blocked/unowned"), "extraction deleted unrelated file");
  require(f.exists("later") == upgrade, "upgrade continuation policy changed");
}

// Check the boundary at all entry points which consume ownership paths.
// The outside fixture is deliberately disposable and has no host data.
void invalid_paths()
{
  fixture f, outside;
  outside.write("sentinel", "untouched");
  const std::string escape = "../" + outside.root.substr(5) + "/sentinel";

  pkgutil util("path-test");
  util.db_open(f.root, true);
  for (const auto& path : {escape, outside.pathname("sentinel"),
                          std::string("a/../b"), std::string("./b"),
                          std::string("a//b"), std::string("a\nb")})
  {
    const auto info = manifest({path});
    rejects([&] { util.db_add_pkg("invalid", info); }, "invalid manifest accepted");
    rejects([&] { util.db_find_conflicts("invalid", info); }, "invalid conflict path accepted");
    rejects([&] { util.db_rm_files(info.files, {}); }, "invalid removal path accepted");
    require(!util.db_find_pkg("invalid"), "invalid manifest published");
  }
  // A corrupt on-disk record must not replace a previously opened snapshot.
  fixture corrupt;
  corrupt.write(pkgutil::PKG_DB, "invalid\n1\n" + escape + "\n\n");
  util.db_add_pkg("valid", manifest({"sentinel"}));
  rejects([&] { util.db_open(corrupt.root, true); }, "invalid database accepted");
  rejects([&] { util.db_open("", true); }, "empty root accepted");
  require(util.db_find_pkg("valid") && !util.db_find_pkg("invalid"),
          "invalid database replaced snapshot");
  require(contents(outside.pathname("sentinel")) == "untouched", "outside file changed");
}

void relative_root()
{
  fixture f, outside;
  f.write("owned");
  outside.write("owned", "untouched");

  pkgutil util("path-test");
  const auto before = cwd();
  require(chdir("/tmp") == 0, "chdir failed");
  try { util.db_open(f.root.substr(5), true); }
  catch (...) { chdir(before.c_str()); throw; }
  require(chdir(before.c_str()) == 0, "restore directory failed");
  util.db_add_pkg("a", manifest({"owned"}));
  util.db_commit();
  util.db_rm_pkg("a");
  require(!f.exists("owned") && contents(outside.pathname("owned")) == "untouched",
          "relative root was retargeted by chdir");
}

void removal_boundary()
{
  fixture f, outside;
  outside.write("sentinel", "untouched");
  f.link(outside.root, "alias");

  pkgutil util("path-test");
  util.db_open(f.root, true);
  const auto info = manifest({"alias/sentinel"});
  util.db_add_pkg("a", info);
  rejects([&] { util.db_rm_pkg("a"); }, "symlink-parent removal accepted");
  rejects([&] { util.db_rm_files(info.files, {}); }, "symlink-parent conflict removal accepted");
  rejects([&] { util.db_find_conflicts("b", info); }, "symlink-parent conflict inspection accepted");
  rejects([&] { file_remove(f.root, f.pathname("alias/sentinel")); }, "cleanup followed symlink");
  rejects([&] { file_remove(f.root, outside.pathname("sentinel")); }, "cleanup escaped base");
  rejects([&] { file_remove(f.root, f.pathname("alias/")); }, "cleanup removed stale directory symlink");
  require(util.getPackages().at("a").files == info.files, "unsafe removal lost ownership");
  require(contents(outside.pathname("sentinel")) == "untouched", "outside file changed");
  // A stale directory marker is not authority to remove a symlink owned
  // under the same spelling without a slash. A symlink itself is an object.
  util.db_add_pkg("a", manifest({"alias/"}));
  rejects([&] { util.db_rm_pkg("a"); }, "stale directory marker removed symlink");
  require(f.exists("alias") && util.getPackages().at("a").files.count("alias/"),
          "stale directory marker lost ownership");
  util.db_add_pkg("a", manifest({"alias"}));
  util.db_rm_pkg("a");
  require(!f.exists("alias") && outside.exists("sentinel"), "final symlink was followed");
  f.make_dir("prune");
  f.make_dir("prune/child");
  f.write("prune/child/file");
  file_remove(f.root, f.pathname("prune/child/file"));
  require(!f.exists("prune") && file_exists(f.root), "cleanup did not stop at base");
}

void archive_boundary(const std::string& scenario)
{
  fixture f, outside;
  outside.write("sentinel", "untouched");
  const std::string escape = "../" + outside.root.substr(5) + "/sentinel";
  const std::string absolute = outside.pathname("sentinel");
  std::vector<tar_entry> entries;
  std::set<std::string> keep, skip;
  bool invalid_header = false;
  if (scenario == "traversal" || scenario == "absolute")
  {
    entries.push_back({scenario == "traversal" ? escape : absolute, "changed", "", ""});
    invalid_header = true;
  }
  else if (scenario == "symlink-parent")
  {
    f.link(outside.root, "alias");
    entries.push_back({"alias/sentinel", "changed", "", ""});
  }
  else if (scenario == "directory-symlink")
  {
    f.link(outside.root, "alias");
    entries.push_back({"alias/", "", "", ""});
  }
  else if (scenario == "archive-symlink")
  {
    f.files.push_back(f.pathname("alias"));
    entries = {{"alias", "", "", outside.root}, {"alias/sentinel", "changed", "", ""}};
  }
  else if (scenario == "rejected-symlink")
  {
    f.write("sentinel", "original");
    f.link(outside.root, pkgutil::PKG_REJECTED);
    keep.insert("sentinel");
    entries.push_back({"sentinel", "changed", "", ""});
  }
  else if (scenario == "hardlink-traversal" || scenario == "hardlink-absolute")
  {
    entries.push_back({"hard", "", scenario == "hardlink-traversal" ? escape : absolute, ""});
    invalid_header = true;
  }
  else if (scenario == "hardlink-existing")
  {
    // A pre-existing inode is not a target owned by this extraction.
    require(link(absolute.c_str(), f.pathname("existing").c_str()) == 0, "fixture hardlink failed");
    f.files.push_back(f.pathname("existing"));
    entries.push_back({"hard", "", "existing", ""});
  }
  else if (scenario == "hardlink-filtered")
  {
    f.write("existing", "old data");
    skip.insert("existing");
    entries = {{"existing", "new data", "", ""}, {"hard", "", "existing", ""}};
  }
  else throw std::runtime_error("unknown archive boundary case");
  f.files.push_back(f.pathname("hard"));
  const auto path = make_archive(f, entries);
  pkgutil util("path-test");
  if (invalid_header)
  {
    rejects([&] { util.pkg_open(path); }, "unsafe archive manifest accepted");
    rejects([&] { util.pkg_footprint(path); }, "unsafe archive footprint accepted");
  }
  if (scenario == "hardlink-existing")
    rejects([&] { util.pkg_footprint(path); }, "missing footprint hardlink accepted");

  util.db_open(f.root, true);
  const auto before = cwd();
  rejects([&] { util.pkg_install(path, keep, skip, false); }, "unsafe archive installed");
  require(cwd() == before, "failed extraction changed working directory");
  require(contents(absolute) == "untouched" && !f.exists("hard"), "outside data or hardlink changed");
  if (scenario == "symlink-parent" || scenario == "archive-symlink" ||
      scenario == "directory-symlink")
  {
    struct stat status;
    require(lstat(f.pathname("alias").c_str(), &status) == 0 && S_ISLNK(status.st_mode),
            "extraction replaced symlink parent");
  }
  if (scenario == "rejected-symlink")
    require(contents(f.pathname("sentinel")) == "original", "kept file changed");
}

void archive_replacement()
{
  fixture f, outside;
  outside.write("sentinel", "untouched");
  require(link(outside.pathname("sentinel").c_str(), f.pathname("replace").c_str()) == 0,
          "fixture hardlink failed");
  f.files.push_back(f.pathname("replace"));
  f.link(outside.pathname("sentinel"), "replace-link");
  f.make_dir("tree");
  f.make_dir("empty-dir");
  f.files.push_back(f.pathname("empty-dir"));
  f.files.push_back(f.pathname("tree/file"));
  f.files.push_back(f.pathname("tree/hard"));
  f.files.push_back(f.pathname("tree/soft"));
  const auto path = make_archive(f, {{"replace", "new", "", ""},
      {"replace-link", "new", "", ""}, {"empty-dir", "new", "", ""},
      {"tree/", "", "", ""},
      {"tree/file", "payload", "", ""}, {"tree/hard", "", "tree/file", ""},
      {"tree/soft", "", "", outside.pathname("sentinel")}});

  pkgutil util("path-test");
  util.db_open(f.root, true);
  const auto package = util.pkg_open(path);
  require(package.second.files.count("tree/") == 1, "directory marker lost");
  util.pkg_install(path, {}, {}, false);
  require(contents(outside.pathname("sentinel")) == "untouched", "replacement modified outside inode");
  require(contents(f.pathname("replace")) == "new" && contents(f.pathname("replace-link")) == "new" &&
          contents(f.pathname("empty-dir")) == "new",
          "ordinary file replacement failed");
  struct stat first, second;
  require(stat(f.pathname("tree/file").c_str(), &first) == 0 &&
          stat(f.pathname("tree/hard").c_str(), &second) == 0 && first.st_ino == second.st_ino,
          "valid nested hardlink failed");
  require(lstat(f.pathname("tree/soft").c_str(), &second) == 0 && S_ISLNK(second.st_mode),
          "absolute symlink object rejected");
  util.db_add_pkg(package.first, package.second);
  util.db_commit();
  util.db_open(f.root, true);
  util.db_rm_pkg(package.first);
  require(!f.exists("tree") && outside.exists("sentinel"), "normal removal failed after extraction");
}

// Stage real filesystem objects without changing the ownership snapshot.
void rejected_staging()
{
  fixture f;
  const std::string rejected(pkgutil::PKG_REJECTED);
  f.make_dir("etc");
  f.write("etc/old", "local configuration");
  require(chmod(f.pathname("etc/old").c_str(), 0600) == 0, "chmod failed");
  f.link("missing-target", "etc/alias");
  f.directories.push_back(f.pathname(rejected));
  f.directories.push_back(f.pathname(rejected + "/etc"));
  for (const auto& name : {"old", "alias"})
    f.files.push_back(f.pathname(rejected + "/etc/" + name));

  struct stat before, after;
  require(lstat(f.pathname("etc/old").c_str(), &before) == 0, "fixture stat failed");
  pkgutil util("staging-test");
  rejects([&] { util.stage_rejected_files({"etc/old"}); }, "unopened staging succeeded");
  {
    pkgutil reader("reader");
    reader.db_open(f.root, false);
    rejects([&] { reader.stage_rejected_files({"etc/old"}); }, "shared session staged file");
  }
  util.db_open(f.root, true);
  const auto old = manifest({"etc/", "etc/old", "etc/alias", "etc/missing"});
  util.db_add_pkg("old", old);
  util.db_commit();
  util.stage_rejected_files({"etc/old", "etc/alias", "etc/missing"});
  require(!f.exists("etc/old") && !f.exists("etc/alias"), "original remains");
  require(contents(f.pathname(rejected + "/etc/old")) == "local configuration",
          "staged content changed");
  require(lstat(f.pathname(rejected + "/etc/old").c_str(), &after) == 0 &&
          before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
          before.st_mode == after.st_mode && before.st_uid == after.st_uid &&
          before.st_gid == after.st_gid && before.st_mtime == after.st_mtime,
          "staged metadata changed");
  char target[64];
  const auto length = readlink(f.pathname(rejected + "/etc/alias").c_str(), target, sizeof(target));
  require(length == 14 && std::string(target, length) == "missing-target", "symlink payload changed");
  require(util.getPackages().at("old").files == old.files, "staging changed ownership");
  util.stage_rejected_files({"etc/old", "etc/alias", "etc/missing"}); // retry
  util.db_rm_pkg("old");
  util.db_commit();
  require(!util.db_find_pkg("old") && f.exists(rejected + "/etc/old"), "removal lost staged data");
}

void rejected_staging_failure()
{
  fixture f, outside;
  const std::string rejected(pkgutil::PKG_REJECTED);
  f.make_dir("etc");
  f.write("etc/old", "local");
  f.write("etc/first", "first");
  outside.write("sentinel", "outside");
  f.make_dir(rejected);
  f.make_dir(rejected + "/etc");
  f.write(rejected + "/etc/old", "previous rejection");
  f.link(outside.root, "alias");
  f.link(outside.root, rejected + "/alias");
  f.make_dir("directory");
  pkgutil util("staging-test");
  util.db_open(f.root, true);
  const auto old = manifest({"etc/old"});
  util.db_add_pkg("old", old);
  util.db_commit();
  const auto db = contents(f.pathname(pkgutil::PKG_DB));
  rejects([&] { util.stage_rejected_files({"etc/old"}); }, "existing rejection overwritten");
  require(contents(f.pathname("etc/old")) == "local" &&
          contents(f.pathname(rejected + "/etc/old")) == "previous rejection", "collision lost data");
  rejects([&] { util.stage_rejected_files({"alias/sentinel"}); }, "source symlink traversed");
  // Replace a normal destination directory with an alias to the outside.
  f.make_dir("destination");
  f.write("destination/sentinel", "local destination");
  f.link(outside.root, rejected + "/destination");
  rejects([&] { util.stage_rejected_files({"destination/sentinel"}); }, "destination symlink traversed");
  require(contents(outside.pathname("sentinel")) == "outside" &&
          contents(f.pathname("destination/sentinel")) == "local destination", "outside write or source loss");
  rejects([&] { util.stage_rejected_files({"etc/first", "z/../bad"}); }, "invalid path accepted");
  require(f.exists("etc/first"), "validation did not precede mutation");
  rejects([&] { util.stage_rejected_files({"directory/"}); }, "directory marker accepted");
  rejects([&] { util.stage_rejected_files({"directory"}); }, "directory moved");
  rejects([&] { util.stage_rejected_files({rejected + "/etc/old"}); }, "recursive staging accepted");
  require(util.getPackages().at("old").files == old.files &&
          contents(f.pathname(pkgutil::PKG_DB)) == db, "staging failure changed ownership");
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
    else if (test == "install") normal_install();
    else if (test == "cross-package-symlinks") cross_package_symlinks();
    else if (test == "truncated-open") truncated_archive("open");
    else if (test == "truncated-footprint") truncated_archive("footprint");
    else if (test == "truncated-install") truncated_archive("install");
    else if (test == "install-failure") extraction_failure(false);
    else if (test == "upgrade-failure") extraction_failure(true);
    else if (test == "invalid-paths") invalid_paths();
    else if (test == "relative-root") relative_root();
    else if (test == "removal-boundary") removal_boundary();
    else if (test == "archive-replacement") archive_replacement();
    else if (test == "rejected-staging") rejected_staging();
    else if (test == "rejected-staging-failure") rejected_staging_failure();
    else if (test.find("boundary-") == 0) archive_boundary(test.substr(9));
    else throw std::runtime_error("unknown test case");
  }
  catch (const std::exception& error)
  {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
  return EXIT_SUCCESS;
}
