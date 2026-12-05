/*!
 * \file  pkgutil.h
 * \brief Declaration of the pkgutil class for package management.
 *
 * This header file defines the `pkgutil` class, which provides core
 * functionalities for package management, including database
 * operations, package installation, removal, conflict detection, and
 * archive handling.
 *
 * \copyright See COPYING for license terms and COPYRIGHT for notices.
 */

#pragma once

#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility> // For std::pair
#include <vector>

class db_lock; // Forward declaration

/*!
 * \brief Bitmask flags describing optional compile-time extraction
 *        capabilities in libpkgcore.
 *
 * Values can be combined with bitwise OR (`|`) and tested with
 * bitwise AND (`&`).
 */
enum pkgcore_feature_flags : unsigned int {
  /*! \brief No optional extraction features enabled. */
  PKGCORE_FEAT_NONE  = 0u,

  /*! \brief Archive ACL extraction support enabled. */
  PKGCORE_FEAT_ACL   = 1u << 0,

  /*! \brief Archive extended attribute (xattr) extraction support
   *         enabled. */
  PKGCORE_FEAT_XATTR = 1u << 1,
};

/*!
 * \brief Returns a bitmask of optional features enabled in the
 *        linked libpkgcore build.
 *
 * \return Bitwise OR combination of \ref pkgcore_feature_flags
 *         values, or \ref PKGCORE_FEAT_NONE if none are enabled.
 */
unsigned int pkgcore_features() noexcept;

/*!
 * \class pkgutil
 * \brief Provides core package management functionalities.
 *
 * The `pkgutil` class encapsulates the logic for managing software
 * packages. It handles database interactions, package file operations
 * (opening, installing, footprinting), conflict resolution, and
 * system integration tasks like running `ldconfig`.
 *
 * It uses a database to track installed packages and their files, and
 * interacts with libarchive for handling package archive files.
 */
class pkgutil {
public:
  /*!
   * \typedef files_t
   * \brief Type definition for a set of filenames (strings).
   */
  typedef std::set<std::string> files_t;

  /*!
   * \struct pkginfo_t
   * \brief Structure to hold package information.
   *
   * This structure stores information about a package, including its
   * version and the set of files it owns.
   */
  struct pkginfo_t {
      /*!
       * \var version
       * \brief Package version string.
       */
      std::string version;

      /*!
       * \var files
       * \brief Set of files belonging to the package.
       */
      files_t files;
  };

  /*!
   * \typedef packages_t
   * \brief Type definition for a map of package names to pkginfo_t.
   */
  using packages_t = std::map<std::string, pkginfo_t>;


  /*!
   * \brief Constructor for pkgutil class.
   * \param name Name of the utility using pkgutil
   *             (e.g., "pkgadd", "pkgrm").
   *
   * Constructing a pkgutil object does not install signal handlers or
   * alter the calling thread's signal mask.  Signal policy belongs to
   * the library consumer.
   */
  pkgutil(const std::string& name);
  ~pkgutil();
  pkgutil(const pkgutil&) = delete;
  pkgutil& operator=(const pkgutil&) = delete;

  /*!
   * \brief Opens the package database.
   * \param path Root path where the database is located.
   * \param exclusive Acquire a write lock if true, or a read lock if false.
   * \throws std::runtime_error If the database cannot be opened or
   *                            read.
   *
   * \details
   * This method opens and reads the package database file from the
   * specified root path.  It loads package information into the
   * internal `packages` map for subsequent operations. A successful
   * open replaces the previous snapshot; a failed open leaves it intact.
   * The instance owns the lock until destruction or a successful open of
   * another root. Reopening the same root requires the same access mode.
   * Opening a database discards uncommitted in-memory changes on success.
   */
  void db_open(const std::string& path, bool exclusive);

  /*!
   * \brief Commits changes to the package database.
   *
   * \throws std::runtime_error If database commit fails due to write
   *                            errors or synchronization issues.
   *
   * \details
   * This method writes the current state of the `packages` map back
   * to the package database file, ensuring data persistence.
   * It implements a safe commit mechanism involving a temporary file
   * and backup to minimize data corruption in case of errors.
   */
  void db_commit();

  /*!
   * \brief Adds a package to the database.
   * \param name Package name.
   * \param info Package information structure (`pkginfo_t`).
   *
   * \details
   * This method adds a new package record to the internal `packages`
   * map.  Note that this method does not directly write to the
   * database file; `db_commit()` must be called to persist changes.
   * The caller supplies the resolved installed manifest after policy
   * filtering, not necessarily the raw archive manifest.
   */
  void db_add_pkg(const std::string& name, const pkginfo_t& info);

  /*!
   * \brief Checks if a package exists in the database.
   * \param name Package name to search for.
   * \return True if the package is found, false otherwise.
   */
  bool db_find_pkg(const std::string& name);

  /*!
   * \brief Removes a package from the database and deletes its files.
   * \param name Package name to remove.
   *
   * \details
   * This method removes a package record from the database and
   * attempts to delete all files associated with the package from the
   * filesystem.  It handles file deletion carefully, avoiding
   * deletion of files that are also part of other installed packages.
   * Missing files and nonempty directories are tolerated. Other errors
   * throw before ownership records are changed; filesystem rollback
   * is not provided.
   */
  void db_rm_pkg(const std::string& name);

  /*!
   * \brief Removes a package from the database, keeping specified
   *        files.
   * \param name Package name to remove.
   * \param keep_list Set of files to keep (not delete) during package
   *                  removal.
   *
   * \details
   * This overload of `db_rm_pkg` allows for selective file retention
   * during package removal.  Files listed in `keep_list` will not be
   * deleted even if they belong to the package being removed.
   * Error handling is identical to the single-argument overload.
   */
  void db_rm_pkg(const std::string& name, const std::set<std::string>& keep_list);

  /*!
   * \brief Removes specified files from the filesystem and database
   *        records.
   * \param files Set of files to remove.
   * \param keep_list Set of files to keep (not delete) during file
   *                  removal.
   *
   * \details
   * This method removes a set of files from the filesystem, taking
   * into account a `keep_list` of files that should not be deleted.
   * It also updates the package database to remove references to the
   * supplied files from package records, including kept files.
   * Ownership is changed only after the deletion pass succeeds.
   */
  void db_rm_files(std::set<std::string> files, const std::set<std::string>& keep_list);

  /*! \brief Move caller-selected files into the rejected tree.
   * Paths must be canonical root-relative non-directory entries. Missing
   * sources are harmless; existing destinations and cross-device moves
   * fail without replacing data. Symlink objects are moved, not followed.
   * Requires an exclusive database session. Does not modify ownership;
   * callers select unshared paths and decide when to relinquish ownership.
   * Earlier moves are not rolled back if a subsequent move fails.
   */
  void stage_rejected_files(const files_t& files) const;

  /*!
   * \brief Finds file conflicts for a package.
   * \param name Package name.
   * \param info Package information (`pkginfo_t`) of the package to
   *             check.
   * \return Set of conflicting files.
   *
   * \details
   * This method detects potential file conflicts by comparing the
   * files of the package being added with files already present in
   * the database and filesystem.  It identifies files that would be
   * overwritten or conflict with existing installations.
   */
  std::set<std::string> db_find_conflicts(const std::string& name, const pkginfo_t& info);

  /*!
   * \brief Opens a package file and extracts package information.
   * \param filename Path to the package file.
   * \return Pair containing package name and package information
   *         (`pkginfo_t`).
   * \throws std::runtime_error If the package file cannot be opened
   *                            or read, or if the package format is
   *                            invalid.
   *
   * \details
   * This method opens a package archive file, reads its contents
   * using libarchive, and extracts package name, version, and the
   * list of files contained within the package.
   */
  std::pair<std::string, pkginfo_t> pkg_open(const std::string& filename) const;

  /*!
   * \brief Installs a package from a package file.
   * \param filename         Path to the package file.
   * \param keep_list        Set of files to keep if conflicts arise.
   * \param non_install_list Set of files to skip during installation.
   * \param upgrade          Boolean indicating if this is an upgrade
   *                         operation.
   * \throws std::runtime_error If package installation fails due to
   *                            archive errors, file extraction
   *                            problems, or other installation
   *                            issues.
   *
   * \details
   * This method installs a package from a given package file.
   * It uses libarchive to extract files from the package archive to
   * the filesystem, respecting permissions and ownership.  It also
   * handles conflict resolution based on the `keep_list` and
   * `non_install_list`.
   */
  void pkg_install(const std::string& filename,
                   const std::set<std::string>& keep_list,
                   const std::set<std::string>& non_install_list,
                   bool upgrade) const;

  /*!
   * \brief Executes ldconfig to update shared library cache.
   *
   * \details
   * This method runs the `ldconfig` utility when its configuration
   * file exists beneath the selected root, to update
   * the shared library cache after package installation or removal,
   * ensuring that the system recognizes newly installed or removed
   * shared libraries.
   * \throws std::runtime_error If inspection, fork, wait or execution fails.
   */
  void ldconfig() const;

  /*!
   * \brief Prints the footprint of a package file.
   * \param filename Path to the package file.
   * \throws std::runtime_error If the package file cannot be opened
   *                            or read.
   *
   * \details
   * This method reads a package file and prints a footprint
   * representation of its contents, including file permissions,
   * ownership, and paths.  This is useful for inspecting package
   * contents without installing them.
  */
  void pkg_footprint(const std::string& filename) const;

  /*!
   * \brief Getter for the packages map (read-only).
   * \return A const reference to the internal packages map.
   *
   * \details
   * Provides read-only access to the internal map of installed
   * packages and their information.  This allows other parts of the
   * utilities to query the package database.
   */
  const packages_t& getPackages() const {
    require_open();
    return packages;
  }


  //! \name Static Constants
  //! @{

  /*!
   * \var PKG_DB
   * \brief Path to the package database file (relative to root).
   */
  static const char* PKG_DB;

  /*!
   * \var PKG_DIR
   * \brief Path to the package directory (relative to root, for
   *        locking).
   */
  static const char* PKG_DIR;

  /*!
   * \var PKG_REJECTED
   * \brief Path to the rejected files directory (relative to root).
   */
  static const char* PKG_REJECTED;

  /*!
   * \var VERSION_DELIM
   * \brief Delimiter used in package filenames to separate name and
   *        version.
   */
  static const char* VERSION_DELIM;

  /*!
   * \var PKG_EXT
   * \brief Extension for package files.
   */
  static const char* PKG_EXT;

  /*!
   * \var LDCONFIG_CONF
   * \brief Path to the ldconfig configuration file (relative to
   *        root).
   */
  static const char* LDCONFIG_CONF;

  /*!
   * \var LDCONFIG
   * \brief Path to the ldconfig utility executable.
   */
  static const char* LDCONFIG;

  //! @}

private:
  void require_open() const;
  void require_write() const;
  std::unique_ptr<db_lock> lock;

  /*!
   * \var utilname
   * \brief Name of the utility using this pkgutil instance.
   */
  std::string utilname;

  /*!
   * \var root
   * \brief Root directory for package operations.
   */
  std::string root;

  /*!
   * \var packages
   * \brief Map storing package information, indexed by package name.
   */
  packages_t packages;
}; // class pkgutil
