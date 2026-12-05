/*!
 * \file  pkgutil.cpp
 * \brief Implementation of the pkgutil class for package management.
 *
 * This file contains the implementation of the `pkgutil` class,
 * providing the core logic for package management operations such as
 * database handling, package installation, removal, and conflict
 * resolution.
 *
 * \copyright See COPYING for license terms and COPYRIGHT for notices.
 */

#include "libpkgcore/db_lock.h"
#include "libpkgcore/fs_utils.h"
#include "libpkgcore/pkgutil.h"

#include "libpkgcore-config.h"
#include "ldconfig.h"
#include "package_path.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <sstream>
#include <vector>

#include <ext/stdio_filebuf.h>
#include <pwd.h>
#include <grp.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <linux/fs.h>
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <fcntl.h>
#include <libgen.h>
/* libarchive */
#include <archive.h>
#include <archive_entry.h>

/*!
 * \def INIT_ARCHIVE(ar)
 * \brief Initializes a libarchive read object for common archive
 *        formats.
 * \param ar The archive read object (`struct archive*`) to
 *           initialize.
 *
 * \details
 * This macro simplifies the initialization of a libarchive read
 * object by enabling support for various compression filters and the
 * tar format.  It enables gzip, bzip2, xz, lzip, and zstd
 * decompression filters, as well as tar archive format support.
 *
 * This macro should be used to initialize `struct archive*` objects
 * before using them to read package archives.
 */
#define INIT_ARCHIVE(ar)                      \
    archive_read_support_filter_gzip((ar));   \
    archive_read_support_filter_bzip2((ar));  \
    archive_read_support_filter_xz((ar));     \
    archive_read_support_filter_lzip((ar));   \
    archive_read_support_filter_zstd((ar));   \
    archive_read_support_format_tar((ar))

/*!
 * \def DEFAULT_BYTES_PER_BLOCK
 * \brief Defines the default block size for archive operations.
 *
 * \details
 * This macro defines the default block size, set to 20 * 512 bytes
 * (10240 bytes), used for reading data blocks from archives by
 * libarchive functions.  This block size is used when opening and
 * reading package archive files.
 */
#define DEFAULT_BYTES_PER_BLOCK (20 * 512)

using __gnu_cxx::stdio_filebuf;

namespace {

using archive_reader = std::unique_ptr<struct archive, decltype(&archive_read_free)>;

std::string archive_error(struct archive* reader)
{
  const char* message = archive_error_string(reader);
  return message ? message : "unknown archive error";
}

archive_reader open_archive(const std::string& filename)
{
  archive_reader reader(archive_read_new(), archive_read_free);
  if (!reader)
    throw std::runtime_error("could not allocate archive reader");
  INIT_ARCHIVE(reader.get());
  if (archive_read_open_filename(reader.get(), filename.c_str(),
                                 DEFAULT_BYTES_PER_BLOCK) != ARCHIVE_OK)
    throw std::runtime_error("could not open " + filename + ": " +
                             archive_error(reader.get()));
  return reader;
}

bool next_entry(struct archive* reader, struct archive_entry** entry,
                const std::string& filename)
{
  const int status = archive_read_next_header(reader, entry);
  if (status == ARCHIVE_EOF)
    return false;
  if (status != ARCHIVE_OK)
    throw std::runtime_error("could not read " + filename + ": " +
                             archive_error(reader));
  if (!archive_entry_pathname(*entry))
    throw std::runtime_error("archive entry has no pathname: " + filename);
  const std::string path = archive_entry_pathname(*entry);
  package_path::components(path);
  if (path.back() == '/' && !S_ISDIR(archive_entry_mode(*entry)))
    throw std::runtime_error("non-directory archive entry with directory marker: " + path);
  if (const char* target = archive_entry_hardlink(*entry))
  {
    const std::string hardlink(target);
    package_path::components(hardlink);
    if (hardlink.back() == '/')
      throw std::runtime_error("invalid hardlink target: " + hardlink);
  }
  return true;
}

void skip_entry(struct archive* reader, const std::string& filename)
{
  if (archive_read_data_skip(reader) != ARCHIVE_OK)
    throw std::runtime_error("could not read " + filename + ": " +
                             archive_error(reader));
}

// libarchive's disk extractor uses the process working directory for
// relative hardlink targets. Retain that behavior, but never extract
// after a failed chdir and restore the caller's directory afterwards.
class extraction_directory
{
public:
  explicit extraction_directory(const std::string& root)
    : previous(open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC))
  {
    if (previous == -1)
      throw std::runtime_error("could not open current directory: " +
                               std::string(strerror(errno)));
    if (chdir(root.c_str()) == -1)
    {
      const int error = errno;
      close(previous);
      throw std::runtime_error("could not enter " + root + ": " +
                               strerror(error));
    }
  }

  extraction_directory(const extraction_directory&) = delete;
  extraction_directory& operator=(const extraction_directory&) = delete;

  ~extraction_directory()
  {
    if (previous != -1)
    {
      // Best effort during exception unwinding; do not hide the primary error.
      fchdir(previous);
      close(previous);
    }
  }

  void restore()
  {
    if (fchdir(previous) == -1)
      throw std::runtime_error("could not restore current directory: " +
                               std::string(strerror(errno)));
    close(previous);
    previous = -1;
  }

private:
  int previous;
};

} // namespace


/*!
 * \name Static Member Initialization
 * \brief Initialization of static member variables of pkgutil class.
 */

//! @{

/*!
 * \var pkgutil::PKG_DB
 * \brief Path to the package database file (relative to root).
 */
const char* pkgutil::PKG_DB         = PKG_STATE_DIR"/db";

/*!
 * \var pkgutil::PKG_DIR
 * \brief Path to the package directory (relative to root, for
 *        locking).
 */
const char* pkgutil::PKG_DIR        = PKG_STATE_DIR;

/*!
 * \var pkgutil::PKG_REJECTED
 * \brief Path to the rejected files directory (relative to root).
 */
const char* pkgutil::PKG_REJECTED   = PKG_STATE_DIR"/rejected";

/*!
 * \var pkgutil::VERSION_DELIM
 * \brief Delimiter used in package filenames to separate name and
 *        version.
 */
const char* pkgutil::VERSION_DELIM  = "#";

/*!
 * \var pkgutil::PKG_EXT
 * \brief Extension for package files.
 */
const char* pkgutil::PKG_EXT        = ".pkg.tar";

/*!
 * \var pkgutil::LDCONFIG_CONF
 * \brief Path to the ldconfig configuration file (relative to root).
 */
const char* pkgutil::LDCONFIG_CONF  = LDCONFIG_CONF_PATH;

/*!
 * \var pkgutil::LDCONFIG
 * \brief Path to the ldconfig utility executable.
 */
const char* pkgutil::LDCONFIG       = SBINDIR"/ldconfig";

//! @}

/*!
 * \copydoc pkgcore_features()
 */
unsigned int
pkgcore_features() noexcept
{
  unsigned int flags = PKGCORE_FEAT_NONE;

#if ENABLE_EXTRACT_ACL
  flags |= PKGCORE_FEAT_ACL;
#endif

#if ENABLE_EXTRACT_XATTR
  flags |= PKGCORE_FEAT_XATTR;
#endif

  return flags;
}

/*!
 * \brief Constructor for pkgutil class.
 * \param name Name of the utility using pkgutil
 *             (e.g., "pkgadd", "pkgrm").
 */
pkgutil::pkgutil(const std::string& name)
    : utilname(name)
{
}

pkgutil::~pkgutil() = default;

void
pkgutil::require_open() const
{
  if (!lock)
    throw std::runtime_error("package database has not been opened");
}

void
pkgutil::require_write() const
{
  require_open();
  if (!lock->exclusive)
    throw std::runtime_error("package database is open for reading only");
  lock->verify();
}

/*!
 * \brief Opens the package database.
 * \param path Root path where the database is located.
 * \throws std::runtime_error If the database cannot be opened or
 *                            read.
 *
 * \details
 * This method performs the following steps to open the package
 * database:
 * 1.  Constructs the full path to the database file by combining
 *     the provided `path` with the static member `PKG_DB`.
 * 2.  Opens the database file in read-only mode (`O_RDONLY`).
 * 3.  If the file cannot be opened, throws a `std::runtime_error`
 *     indicating the failure and the system error message.
 * 4.  Creates a `stdio_filebuf` associated with the file descriptor
 *     to allow reading from the file as a C++ input stream.
 * 5.  Iterates through the input stream, reading package records.
 * 6.  Each record consists of a package name, package version, and
 *     a list of files. Records are separated by empty lines.
 * 7.  Populates the internal `packages` map with the package
 *     information read from the database.
 *
 * The database is expected to be a text file with each package
 * record formatted as follows:
 * \verbatim
 * packageName
 * packageVersion
 * file1
 * file2
 * ...
 * fileN
 *
 * \endverbatim
 * Records are separated by blank lines.
 */
void
pkgutil::db_open(const std::string& path, bool exclusive)
{
  /*
   * Read database from file.
   */
  const std::string selected = db_lock::resolve_root(path);
  std::unique_ptr<db_lock> pending;
  db_lock* authority = lock.get();
  if (authority && authority->root_path == selected)
  {
    if (authority->exclusive != exclusive)
      throw std::runtime_error("cannot change database access mode while open");
  }
  else
  {
    pending.reset(new db_lock(selected, exclusive));
    authority = pending.get();
  }
  authority->verify();
  std::string new_root = authority->root_path;
  if (new_root.back() != '/') new_root += '/';
  const std::string filename = new_root + PKG_DB;

  const int fd = openat(authority->directory_fd, "db",
                        O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    package_path::fail("could not open", filename, errno);
  package_path::descriptor database(fd);
  struct stat status;
  if (fstat(fd, &status) < 0)
    package_path::fail("could not inspect", filename, errno);
  if (!S_ISREG(status.st_mode))
    throw std::runtime_error("package database is not a regular file: " + filename);

  stdio_filebuf<char> filebuf(database.release(), std::ios::in,
      static_cast<size_t>(getpagesize()));

  std::istream in(&filebuf);
  if (!in)
  {
    throw std::runtime_error(std::string("could not read ") +
                             filename + ": input stream error");
  }

  packages_t loaded;
  std::string name;
  while (std::getline(in, name))
  {
    if (name.empty())
      continue;

    pkginfo_t info;
    if (!std::getline(in, info.version))
      throw std::runtime_error("incomplete package record in " + filename);

    std::string file;
    while (std::getline(in, file) && !file.empty())
    {
      package_path::components(file);
      info.files.insert(file);
    }

    if (!info.files.empty())
      loaded[name] = std::move(info);
  }

  if (in.bad() || !in.eof())
    throw std::runtime_error("could not read " + filename);

  // Publish the root and its database together, only after a successful read.
  authority->verify();
  root.swap(new_root);
  packages.swap(loaded);
  if (pending) lock.swap(pending);

#ifndef NDEBUG
  std::cerr << packages.size() << " packages found in database"
            << std::endl;
#endif
}

/*!
 * \brief Commits changes to the package database.
 *
 * \throws std::runtime_error If database commit fails due to write
 *                            errors or synchronization issues.
 *
 * \details
 * This method implements a transactional commit to update the
 * package database safely.  It follows these steps:
 * 1.  Defines filenames for the database, a new database
 *     (incomplete transaction), and a backup.
 * 2.  Removes any existing incomplete transaction file from a
 *     previous failed commit attempt.
 * 3.  Creates a new database file (as incomplete transaction) with
 *     read-only permissions (0444).
 * 4.  Opens the new database file using `stdio_filebuf` and
 *     `std::ostream` for writing.
 * 5.  Iterates through the internal `packages` map and writes each
 *     package record to the new database file in the defined format.
 * 6.  Flushes the output stream to ensure all data is written to the
 *     file buffer.
 * 7.  Checks if the write operation was successful by verifying the
 *     state of the output stream.
 * 8.  Synchronizes the new database file to disk using `fsync()` to
 *     ensure data durability.
 * 9.  Removes any existing backup database file.
 * 10. Creates a hard link from the current database to the backup
 *     database, effectively backing up the old database.
 * 11. Renames the new database (incomplete transaction) to the
 *     actual database filename, completing the commit.
 *
 * Error handling is performed at each step.  If any operation fails
 * (e.g., file creation, writing, renaming), a `std::runtime_error`
 * is thrown with an appropriate error message, and the transaction
 * is considered failed.  The use of a temporary file and backup
 * minimizes the risk of database corruption during commit operations.
 */
void
pkgutil::db_commit()
{
  require_write();
  const int directory = lock->directory_fd;
  struct stat status;
  if (fstatat(directory, "db", &status, AT_SYMLINK_NOFOLLOW) < 0)
    package_path::fail("could not inspect", root + PKG_DB, errno);
  if (!S_ISREG(status.st_mode))
    throw std::runtime_error("package database is not a regular file: " + root + PKG_DB);
  const std::string dbfilename     = root + PKG_DB;
  const std::string dbfilename_new = dbfilename +
                                     ".incomplete_transaction";
  const std::string dbfilename_bak = dbfilename + ".backup";

  /*
   * Remove failed transaction (if it exists) from previous attempt.
   */
  if (unlinkat(directory, "db.incomplete_transaction", 0) == -1 && errno != ENOENT)
  {
    throw std::runtime_error(std::string("could not remove ") +
                             dbfilename_new + ": " + strerror(errno));
  }

  /*
   * Write new database to a temporary file first.
   */
  int fd_new = openat(directory, "db.incomplete_transaction",
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0444);
  if (fd_new == -1)
  {
    throw std::runtime_error(std::string("could not create ") +
                             dbfilename_new + ": " + strerror(errno));
  }

  stdio_filebuf<char> filebuf_new(fd_new, std::ios::out,
      static_cast<size_t>(getpagesize()));

  std::ostream db_new(&filebuf_new);

  for (packages_t::const_iterator
       i = packages.begin(); i != packages.end(); ++i)
  {
    if (!i->second.files.empty())
    {
      db_new << i->first << "\n";
      db_new << i->second.version << "\n";
      std::copy(i->second.files.begin(), i->second.files.end(),
                std::ostream_iterator<std::string>(db_new, "\n"));
      db_new << "\n";
    }
  }

  db_new.flush();

  /*
   * Make sure the new database was successfully written.
   */
  if (!db_new)
  {
    throw std::runtime_error(std::string("could not write ") +
                             dbfilename_new);
  }

  /*
   * Synchronize file to disk.
   */
  if (fsync(fd_new) == -1)
  {
    throw std::runtime_error(std::string("could not synchronize ") +
                             dbfilename_new + ": " + strerror(errno));
  }

  /*
   * Relink database backup.
   */
  if (unlinkat(directory, "db.backup", 0) == -1 && errno != ENOENT)
  {
    throw std::runtime_error(std::string("could not remove ") +
                             dbfilename_bak + ": " + strerror(errno));
  }

  if (linkat(directory, "db", directory, "db.backup", 0) == -1)
  {
    throw std::runtime_error(std::string("could not create ") +
                             dbfilename_bak + ": " + strerror(errno));
  }

  /*
   * Move new database into place, making the transaction atomic.
   */
  if (renameat(directory, "db.incomplete_transaction", directory, "db") == -1)
  {
    throw std::runtime_error(std::string("could not rename ") +
                             dbfilename_new + " to " + dbfilename +
                             ": " + strerror(errno));
  }

#ifndef NDEBUG
  std::cerr << packages.size() << " packages written to database"
            << std::endl;
#endif
}

/*!
 * \brief Adds a package to the database.
 * \param name Package name.
 * \param info Package information structure (`pkginfo_t`).
 *
 * \details
 * This method adds a new package entry into the internal `packages`
 * map.  The map is used as an in-memory representation of the package
 * database.  The actual database file on disk is updated only when
 * `db_commit()` is called.  This function simply updates the
 * in-memory database representation.
 */
void
pkgutil::db_add_pkg(const std::string& name, const pkginfo_t& info)
{
  require_write();
  for (const auto& file : info.files)
    package_path::components(file);
  packages[name] = info;
}

/*!
 * \brief Checks if a package exists in the database.
 * \param name Package name to search for.
 * \return True if the package is found, false otherwise.
 *
 * \details
 * This method checks for the existence of a package in the internal
 * `packages` map.  It uses the `find()` method of the map to search
 * for the package name.  It returns `true` if the package name is
 * found as a key in the `packages` map, indicating that the package
 * is present in the database.  Otherwise, it returns `false`.
 */
bool
pkgutil::db_find_pkg(const std::string& name)
{
  require_open();
  return (packages.find(name) != packages.end());
}

namespace {

// Removing a missing entry is idempotent. A directory containing other
// files is not an error: package removal must not delete those files.
// All other errors are authoritative, including errors inspecting a path.
void remove_owned_paths(const std::string& root,
                        const pkgutil::files_t& files)
{
  // Validate the entire set before performing the first deletion.
  for (const auto& file : files)
    package_path::components(file);
  for (auto i = files.rbegin(); i != files.rend(); ++i)
    package_path::remove_one(root, *i);
}

} // namespace

void
pkgutil::db_rm_pkg(const std::string& name)
{
  db_rm_pkg(name, {});
}

void
pkgutil::db_rm_pkg(const std::string& name,
                   const std::set<std::string>& keep_list)
{
  require_write();
  const auto package = packages.find(name);
  if (package == packages.end())
    return;

  files_t files = package->second.files;
  for (const auto& file : keep_list)
    files.erase(file);

  for (const auto& other : packages)
  {
    if (other.first != name)
      for (const auto& file : other.second.files)
        files.erase(file);
  }

  // Do not publish removal of ownership if a filesystem operation fails.
  // Earlier successful deletions cannot be rolled back by this primitive.
  remove_owned_paths(root, files);
  packages.erase(package);
}

void
pkgutil::db_rm_files(std::set<std::string> files,
                     const std::set<std::string>& keep_list)
{
  require_write();
  for (const auto& file : files)
    package_path::components(file);
  files_t deletions = files;
  for (const auto& file : keep_list)
    deletions.erase(file);

  remove_owned_paths(root, deletions);

  // Kept files are intentionally relinquished as well: forced upgrades
  // may transfer their ownership to the incoming package.
  for (auto& package : packages)
    for (const auto& file : files)
      package.second.files.erase(file);
}

void
pkgutil::stage_rejected_files(const files_t& files) const
{
  require_write();
  const std::string rejected(PKG_REJECTED);

  // Validate all requested names before the first filesystem mutation.
  for (const auto& file : files)
  {
    package_path::components(file);
    if (file.back() == '/' || file == rejected ||
        file.compare(0, rejected.size() + 1, rejected + "/") == 0)
      throw std::runtime_error("invalid rejected-file source: " + file);
  }

  for (const auto& file : files)
  {
    const auto source = package_path::components(file);
    package_path::descriptor from(openat(lock->root_fd, ".", package_path::directory_flags));
    if (from.get() < 0)
      package_path::fail("could not open root", root, errno);
    if (!package_path::open_parent(from, source, file))
      continue;

    struct stat status;
    if (fstatat(from.get(), source.back().c_str(), &status, AT_SYMLINK_NOFOLLOW) < 0)
    {
      const int error = errno;
      if (error == ENOENT) continue;
      package_path::fail("could not inspect rejected-file source", file, error);
    }
    if (S_ISDIR(status.st_mode))
      throw std::runtime_error("cannot stage directory: " + file);

    const std::string destination = rejected + "/" + file;
    const auto target = package_path::components(destination);
    package_path::descriptor to(openat(lock->root_fd, ".", package_path::directory_flags));
    if (to.get() < 0)
      package_path::fail("could not open root", root, errno);
    for (std::size_t i = 0; i + 1 < target.size(); ++i)
    {
      int next = openat(to.get(), target[i].c_str(),
                       package_path::directory_flags | O_NOFOLLOW);
      if (next < 0 && errno == ENOENT)
      {
        if (mkdirat(to.get(), target[i].c_str(), 0755) < 0 && errno != EEXIST)
          package_path::fail("could not create rejected directory", destination, errno);
        next = openat(to.get(), target[i].c_str(),
                      package_path::directory_flags | O_NOFOLLOW);
      }
      if (next < 0)
        package_path::fail("could not traverse rejected directory", destination, errno);
      to.reset(next);
    }

    // Atomic, non-overwriting rename. In particular, never overwrite an
    // older rejected version. EXDEV/unsupported filesystems fail closed.
    if (syscall(SYS_renameat2, from.get(), source.back().c_str(),
                to.get(), target.back().c_str(), RENAME_NOREPLACE) < 0)
      package_path::fail("could not stage", file + " -> " + destination, errno);

    std::cout << utilname << ": staging obsolete protected file " << file
              << " in rejected tree" << std::endl;
  }
}

/*!
 * \brief Finds file conflicts for a package.
 * \param name Package name.
 * \param info Package information (`pkginfo_t`) of the package to
 *             check.
 * \return Set of conflicting files.
 *
 * \details
 * This method identifies potential file conflicts that would arise
 * from installing a new package. It checks for conflicts in two
 * main phases:
 *
 * 1.  Database Conflicts:
 *     Iterates through all currently installed packages in the
 *     database (excluding the package being installed itself, if it's
 *     an upgrade).  For each installed package, it finds the
 *     intersection of the files from the package being installed and
 *     the files of the currently installed package.  Any common files
 *     are considered conflicts and added to the `files` set.
 * 2.  Filesystem Conflicts:
 *     Iterates through all files of the package being installed.
 *     For each file, it checks if the file already exists in the
 *     filesystem (under the root directory).  If a file exists in the
 *     filesystem and was not already identified as a conflict in
 *     Phase 1 (database conflicts), it is added to the `files` set of
 *     conflicts.
 * 3.  Exclude Directories:
 *     Removes directory paths from the set of conflicting files.
 *     The conflict detection logic primarily focuses on file
 *     conflicts, not directory conflicts.  Directories are typically
 *     handled by the archive extraction process.
 * 4.  Upgrade Exclusion:
 *     If the package being checked is an upgrade of an already
 *     installed package (i.e., a package with the same name already
 *     exists in the database), files that are already owned by the
 *     existing package are removed from the conflict set.  In an
 *     upgrade scenario, files owned by the previous version are
 *     typically replaced and not considered conflicts.
 *
 * The method returns a `std::set<std::string>` containing the paths
 * of all identified conflicting files.  This set can be used to
 * inform the user about potential conflicts before proceeding with
 * package installation.
 */
std::set<std::string>
pkgutil::db_find_conflicts(const std::string& name,
                           const pkgutil::pkginfo_t& info)
{
  require_open();
  lock->verify();
  std::set<std::string> files;

  /*
   * Phase 1: Find conflicting files in database.
   */
  for (packages_t::const_iterator
       i = packages.begin(); i != packages.end(); ++i)
  {
    // Do not compare package with itself (upgrade case)
    if (i->first != name)
    {
      std::set_intersection(info.files.begin(), info.files.end(),
                            i->second.files.begin(),
                            i->second.files.end(),
                            std::inserter(files, files.end()));
    }
  }

#ifndef NDEBUG
  std::cerr << "Conflicts phase 1 (conflicts in database):"
            << std::endl;
  std::copy(files.begin(), files.end(),
            std::ostream_iterator<std::string>(std::cerr, "\n"));
  std::cerr << std::endl;
#endif

  /*
   * Phase 2: Find conflicting files in filesystem.  Add files that
   * exist in filesystem, but not in database conflicts yet.
   */
  for (std::set<std::string>::iterator
       i = info.files.begin(); i != info.files.end(); ++i)
  {
    struct stat status;
    if (package_path::inspect(root, *i, status) && files.find(*i) == files.end())
    {
      files.insert(files.end(), *i);
    }
  }

#ifndef NDEBUG
  std::cerr << "Conflicts phase 2 (conflicts in filesystem added):"
            << std::endl;
  std::copy(files.begin(), files.end(),
            std::ostream_iterator<std::string>(std::cerr, "\n"));
  std::cerr << std::endl;
#endif

  /*
   * Phase 3: Exclude directories from conflict list.  We are only
   * interested in file conflicts, not directory conflicts.
   */

  // Create a copy for iteration
  std::set<std::string> tmp = files;

  for (std::set<std::string>::const_iterator
       i = tmp.begin(); i != tmp.end(); ++i)
  {
    // Check if it ends with '/' - directory
    if ((*i)[i->length() - 1] == '/')
    {
      files.erase(*i);
    }
  }

#ifndef NDEBUG
  std::cerr << "Conflicts phase 3 (directories excluded):"
            << std::endl;
  std::copy(files.begin(), files.end(),
            std::ostream_iterator<std::string>(std::cerr, "\n"));
  std::cerr << std::endl;
#endif

  /*
   * Phase 4: If this is an upgrade, remove files already owned by
   * this package from the conflict list.
   */
  if (packages.find(name) != packages.end())
  {
    for (std::set<std::string>::const_iterator
         i  = packages[name].files.begin();
         i != packages[name].files.end();
         ++i)
    {
      // Remove files already owned by package being upgraded
      files.erase(*i);
    }

#ifndef NDEBUG
    std::cerr << "Conflicts phase 4 "
              << "(files already owned by this package excluded):"
              << std::endl;
    std::copy(files.begin(), files.end(),
              std::ostream_iterator<std::string>(std::cerr, "\n"));
    std::cerr << std::endl;
#endif
  }

  return files;
}

/*!
 * \brief Opens a package file and extracts package information.
 * \param filename Path to the package file.
 * \return Pair containing package name and package information
 *         (`pkginfo_t`).
 * \throws std::runtime_error If the package file cannot be opened or
 *                            read, or if the package format is
 *                            invalid.
 *
 * \details
 * This method opens a package archive file, extracts metadata, and
 * reads the list of files contained within the archive.  It performs
 * the following actions:
 *
 * 1.  Filename Parsing:
 *     Extracts the package name and version from the provided
 *     `filename`.  It assumes a filename format like
 *     `package_name#version.pkg.tar`, using `VERSION_DELIM` ("#") and
 *     `PKG_EXT` (".pkg.tar") to parse the name and version.  If name
 *     or version cannot be determined from the filename, it throws a
 *     `std::runtime_error`.
 * 2.  Libarchive Initialization:
 *     Initializes a libarchive read object using the `INIT_ARCHIVE`
 *     macro, which enables support for gzip, bzip2, xz, lzip, zstd
 *     compression and tar format.
 * 3.  Archive Opening:
 *     Opens the package file using `archive_read_open_filename()`.
 *     If the file cannot be opened or read by libarchive, it throws a
 *     `std::runtime_error` with the libarchive error message.
 * 4.  Archive Processing:
 *     Reads through the archive entries (headers and data) using
 *     `archive_read_next_header()`.  For each entry, it extracts the
 *     pathname and inserts it into the `files` set within the
 *     `pkginfo_t` structure.  It skips reading data for regular files
 *     using `archive_read_data_skip()`.
 * 5.  Error Checking:
 *     Checks if any entries were read from the archive.  If no
 *     entries are found (i.e., empty archive) or if the reader terminates
 *     with a status other than ARCHIVE_EOF, it throws a
 *     `std::runtime_error`.
 * 6.  Cleanup:
 *     Frees the libarchive read object using `archive_read_free()`.
 * 7.  Return Value:
 *     Returns a `std::pair` containing the extracted package name and
 *     the `pkginfo_t` structure, which includes the version and the
 *     set of files from the archive.
 *
 * This method uses libarchive to handle various archive formats and
 * compression methods, providing a robust way to read package file
 * contents.
 */
std::pair<std::string, pkgutil::pkginfo_t>
pkgutil::pkg_open(const std::string& filename)
    const
{
  std::pair<std::string, pkginfo_t> result;
  unsigned int i;
  struct archive* archive;
  struct archive_entry* entry;

  /*
   * Extract name and version from filename based on delimiters.
   */

  // Extract basename
  std::string basename(filename, filename.rfind('/') + 1);

  // Name up to VERSION_DELIM
  std::string name(basename, 0, basename.find(VERSION_DELIM));

  // Version up to PKG_EXT
  std::string version(basename, 0, basename.rfind(PKG_EXT));

  // Erase name part from version, keep only version string
  version.erase(0,
                version.find(VERSION_DELIM) == std::string::npos
                    ? std::string::npos
                    : version.find(VERSION_DELIM) + 1);

  // Error if name or version is empty after parsing
  if (name.empty() || version.empty())
  {
    throw std::runtime_error(
        std::string("could not determine name and/or version of ") +
        basename + ": Invalid package name");
  }

  result.first = name;
  result.second.version = version;

  auto reader = open_archive(filename);
  archive = reader.get();

  // Iterate through archive entries (headers)
  for (i = 0; next_entry(archive, &entry, filename);
      ++i)
  {
    // Add file path to files set
    result.second.files.insert(result.second.files.end(),
        archive_entry_pathname(entry));

    // Get file mode from entry
    mode_t mode = archive_entry_mode(entry);

    // Skip data reading for regular files
    if (S_ISREG(mode))
      skip_entry(archive, filename);
  }

  if (i == 0)
    throw std::runtime_error("empty package");

  // Return package name and info
  return result;
}

/*!
 * \brief Extracts a package under the opened root.
 * \details Skipped entries are consumed, kept paths are extracted into the
 * rejected tree, and archive errors are propagated. Upgrades attempt remaining
 * entries after extraction errors but still report failure. Extraction is not
 * transactional. The caller must serialize access to the working directory.
 */
void
pkgutil::pkg_install(const std::string& filename,
                     const std::set<std::string>& keep_list,
                     const std::set<std::string>& non_install_list,
                     bool upgrade)
    const
{
  require_write();
  struct archive*      archive;
  struct archive_entry* entry;
  unsigned int         i;

  auto opened = open_archive(filename);
  // Resolve relative hardlink targets from the selected root, as before.
  extraction_directory directory(root);
  auto reader = std::move(opened);
  archive = reader.get();
  std::set<std::string> extracted_regular;
  std::string first_error;

  // Iterate through archive entries for extraction
  for (i = 0; next_entry(archive, &entry, filename);
      ++i)
  {
    // Get entry path
    std::string archive_filename = archive_entry_pathname(entry);

    // Construct path to rejected directory
    const std::string reject_dir = PKG_REJECTED;

    // Construct original filename (target install path)
    const std::string original_filename = archive_filename;

    // Initially real == original
    std::string real_filename = original_filename;

    /*
     * Check if file is filtered out via INSTALL file
     * (non_install_list).
     */
    if (non_install_list.find(archive_filename)
        != non_install_list.end())
    {
      std::cout << utilname << ": ignoring " << archive_filename
                << std::endl;
      skip_entry(archive, filename);

      // Skip to next archive entry
      continue;
    }

    /*
     * Check if file should be rejected (kept, not overwritten).
     */
    struct stat existing;
    const bool original_exists = package_path::inspect(".", original_filename, existing);
    if (original_exists && original_filename.back() == '/' &&
        !S_ISDIR(existing.st_mode))
      throw std::runtime_error("directory entry names a non-directory: " + original_filename);
    if (original_exists && keep_list.find(archive_filename) != keep_list.end())
    {
      // Construct path to rejected file
      real_filename = trim_filename(reject_dir + std::string("/") +
          archive_filename);
    }

    // Refuse symlink parents in the rejected tree as well.
    if (real_filename != original_filename &&
        package_path::inspect(".", real_filename, existing) &&
        real_filename.back() == '/' && !S_ISDIR(existing.st_mode))
      throw std::runtime_error("rejected directory names a non-directory: " + real_filename);

    // Hardlinks must refer to a regular object extracted by this operation,
    // not an arbitrary pre-existing object or a filtered/rejected target.
    if (const char* target = archive_entry_hardlink(entry))
    {
      struct stat status;
      if (!extracted_regular.count(target) ||
          !package_path::inspect(".", target, status) || !S_ISREG(status.st_mode))
        throw std::runtime_error("invalid or unavailable hardlink target: " + std::string(target));
    }

    // Set the actual pathname for extraction (could be original or
    // rejected path)
    archive_entry_set_pathname(entry, real_filename.c_str());

    /*
     * Extract file with specified flags (permissions, ownership,
     * etc.).
     */
    // UNLINK would make SECURE_SYMLINKS remove intermediate symlinks.
    // SAFE_WRITES replaces regular files rather than mutating an existing
    // inode shared with another pathname.
    auto flags = ARCHIVE_EXTRACT_OWNER | ARCHIVE_EXTRACT_PERM
               | ARCHIVE_EXTRACT_TIME  | ARCHIVE_EXTRACT_SAFE_WRITES
               | ARCHIVE_EXTRACT_SECURE_NODOTDOT
               | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS
               | ARCHIVE_EXTRACT_SECURE_SYMLINKS;

#if ENABLE_EXTRACT_ACL
    // Enable ACL extraction if compiled with ACL support
    flags |= ARCHIVE_EXTRACT_ACL;
#endif

#if ENABLE_EXTRACT_XATTR
    // Enable XATTR extraction if compiled with XATTR support
    flags |= ARCHIVE_EXTRACT_XATTR;
#endif

    if (archive_read_extract(archive, entry, flags) != ARCHIVE_OK)
    {
      const std::string message = "extract error: " + archive_filename +
                                  ": " + archive_error(archive);
      if (!upgrade)
        throw std::runtime_error(message);

      // Retain best-effort upgrade extraction, but report overall failure.
      std::cerr << utilname << ": " << message << std::endl;
      if (first_error.empty())
        first_error = message;
      continue;
    }

    if (real_filename == original_filename &&
        (S_ISREG(archive_entry_mode(entry)) || archive_entry_hardlink(entry)))
      extracted_regular.insert(archive_filename);

    /*
     * Check if file was rejected (installed to rejected dir).
     */
    if (real_filename != original_filename)
    {
      bool remove_file = false;
      mode_t mode = archive_entry_mode(entry);

      if (S_ISDIR(mode))
      {
        // directory case
        remove_file = permissions_equal(real_filename,
                                        original_filename);
      }
      else
      {
        // other files case
        remove_file =
                permissions_equal(real_filename, original_filename)
             && (   file_empty(real_filename)
                 || file_equal(real_filename, original_filename));
      }

      // Remove rejected file if conditions met or signal existence
      if (remove_file)
      {
        // Remove rejected file
        file_remove(reject_dir, real_filename);
      }
      else
      {
        // Signal rejection
        std::cout << utilname << ": rejecting " << archive_filename
                  << ", keeping existing version" << std::endl;
      }
    }
  }

  if (i == 0)
    throw std::runtime_error("empty package");

  // Free the archive/disk writer while still in the extraction root.
  const int close_status = archive_read_free(reader.release());
  directory.restore();
  if (!first_error.empty())
    throw std::runtime_error(first_error);
  if (close_status != ARCHIVE_OK)
    throw std::runtime_error("could not finalize extraction of " + filename);
}

/*!
 * \brief Executes ldconfig and waits for successful completion.
 * \throws std::runtime_error If configuration inspection, process creation,
 *                            waiting, or execution fails.
 */
void
pkgutil::ldconfig()
    const
{
  require_write();
  const std::string config = root + LDCONFIG_CONF;
  struct stat status;
  if (lstat(config.c_str(), &status) == -1)
  {
    const int error = errno;
    if (error == ENOENT)
      return;
    throw std::runtime_error("could not inspect " + config + ": " +
                             strerror(error));
  }

  pkgcore_detail::run_ldconfig(LDCONFIG, root);
}

/*!
 * \brief Prints the footprint of a package file.
 * \param filename Path to the package file.
 * \throws std::runtime_error If the package file cannot be opened or
 *                            read.
 *
 * \details
 * This method generates and prints a footprint of the contents of a
 * package file.  The footprint provides a detailed listing of each
 * entry in the archive, including permissions, ownership, filename,
 * and special file type information (symlinks, device nodes, empty
 * files).  The method performs a two-pass process:
 *
 * Pass 1: Archive Scan and Metadata Collection:
 * 1.  Initializes a libarchive read object using `INIT_ARCHIVE`.
 * 2.  Opens the package file using `archive_read_open_filename()`.
 * 3.  Iterates through each entry in the archive using
 *     `archive_read_next_header()`.
 * 4.  For each entry, it extracts relevant metadata such as
 *     pathname, symlink target, hardlink target, size, device IDs,
 *     user and group IDs, and mode (permissions).  This metadata is
 *     stored in a `file` structure and added to a `files` vector.
 * 5.  For regular files, it skips reading the file data using
 *     `archive_read_data_skip()`.
 * 6.  After scanning all entries, it frees the libarchive object.
 *
 * Pass 2: Footprint Printing:
 * 1.  Sorts the `files` vector alphabetically by path.
 * 2.  Iterates through the sorted `files` vector.
 * 3.  For each `file` structure:
 *     a.  Permissions:
 *         Prints the file permissions in symbolic form
 *         (e.g., "rw-r--r--").  For symlinks, it always prints
 *         "lrwxrwxrwx" to ensure consistent footprint across
 *         filesystems.  For hardlinks, it retrieves the permissions
 *         from the linked file's metadata (obtained in Pass 1).
 *     b.  User/Group:
 *         Prints the username and group name based on the UID and
 *         GID, or the numeric UID/GID if the name cannot be resolved
 *         using `getpwuid()` and `getgrgid()`.
 *     c.  Filename:
 *         Prints the file path.
 *     d.  Special File Info:
 *         Appends special information for symlinks ("-> target"),
 *         device nodes ("(major, minor)"), and empty regular files
 *         ("(EMPTY)") to the output line.
 *     e.  Prints a newline character to complete the footprint line
 *         for the current file.
 *
 * The output is printed to `std::cout` and is intended to provide a
 * human-readable summary of the package file's contents and metadata,
 * useful for package inspection and verification.
 */
void
pkgutil::pkg_footprint(const std::string& filename)
    const
{
  size_t i;
  struct archive* archive;
  struct archive_entry* entry;

  // Structure to hold file information for footprinting
  struct file {
    std::string path;  // File path
    std::string soft;  // Symlink target
    std::string hard;  // Hardlink target
    off_t       size;  // File size
    dev_t       rdev;  // Device ID
    uid_t       uid;   // User ID
    gid_t       gid;   // Group ID
    mode_t      mode;  // File mode

    // Overload less-than operator for sorting files by path
    bool operator < (const struct file& other)
    {
      return (path < other.path);
    }
    bool operator < (const std::string& other)
    {
      return (path < other);
    }
  };

  std::vector<struct file> files; // Vector to store file info

  /*
   * Pass 1: Scan archive to collect metadata for footprint.
   * We need to store modes for regular files for hardlink handling
   * in the second pass.
   */
  auto reader = open_archive(filename);
  archive = reader.get();

  // Iterate through archive entries (headers) - Pass 1
  for (i = 0; next_entry(archive, &entry, filename);
      ++i)
  {
    struct file file; // File info struct for current entry
    const char* s;

    if ((s = archive_entry_pathname(entry)))
      file.path = s; // Get path

    if ((s = archive_entry_symlink(entry)))
      file.soft = s; // Get symlink target

    if ((s = archive_entry_hardlink(entry)))
      file.hard = s; // Get hardlink target

    // Get size
    file.size = archive_entry_size(entry);

    // Get device ID
    file.rdev = archive_entry_rdev(entry);

    // Get UID
    file.uid  = static_cast<uid_t>(archive_entry_uid(entry));

    // Get GID
    file.gid  = static_cast<gid_t>(archive_entry_gid(entry));

    // Get mode
    file.mode = archive_entry_mode(entry);

    // Add file info to vector
    files.push_back(file);

    // Skip data for regular files
    if (S_ISREG(file.mode))
      skip_entry(archive, filename);
  }

  if (i == 0)
    throw std::runtime_error("empty package");

  reader.reset();

  // Sort files by path for consistent output
  std::sort(files.begin(), files.end());
  for (const auto& file : files)
    if (!file.hard.empty())
    {
      const auto target = std::lower_bound(files.begin(), files.end(), file.hard);
      if (target == files.end() || target->path != file.hard)
        throw std::runtime_error("missing hardlink target: " + file.hard);
    }

  /*
   * Pass 2: Print footprint using collected metadata.
   */
  for (i = 0; i < files.size(); ++i)
  {
    // Get file info
    struct file& file = files[i];

    /*
     * Access permissions.
     */
    if (S_ISLNK(file.mode))
    {
      // Access permissions on symlinks can vary.
      // Force consistent output.
      std::cout << "lrwxrwxrwx";
    }
    else
    {
      if (file.hard.length())
      {
        // For hardlinks, get mode from the linked file's info
        auto it = std::lower_bound(files.begin(), files.end(),
                                   file.hard);

        // Convert mode to string
        std::cout << mtos(it->mode);
      }
      else
      {
        // Convert mode to string
        std::cout << mtos(file.mode);
      }
    }

    std::cout << '\t'; // Separator

    /*
     * User.
     */

    // Get user name from UID
    struct passwd* pw = getpwuid(file.uid);
    if (pw)
    {
      // Print user name
      std::cout << pw->pw_name;
    }
    else
    {
      // Print UID if name not found
      std::cout << file.uid;
    }

    std::cout << '/'; // Separator

    /*
     * Group.
     */

    // Get group name from GID
    struct group* gr = getgrgid(file.gid);
    if (gr)
    {
      // Print group name
      std::cout << gr->gr_name;
    }
    else
    {
      // Print GID if name not found
      std::cout << file.gid;
    }

    /*
     * Filename.
     */

    // Print file path
    std::cout << '\t' << file.path;

    /*
     * Special cases (symlinks, devices, empty files) in footprint
     * output.
     */
    if (S_ISLNK(file.mode))
    {
      // If symlink - print symlink target
      std::cout << " -> " << file.soft;
    }
    else if (S_ISCHR(file.mode) || S_ISBLK(file.mode))
    {
      // If Device nodes (character or block devices) - print major
      // and minor device numbers
      std::cout << " ("
                << major(file.rdev)
                << ", "
                << minor(file.rdev)
                << ")";
    }
    else if (S_ISREG(file.mode) && file.size == 0)
    {
      // If empty regular file - indicate
      std::cout << " (EMPTY)";
    }

    // Newline for next file footprint entry
    std::cout << '\n';
  }
}
