/*!
 * \file  db_lock.cpp
 * \brief Implementation of the db_lock class for database locking.
 *
 * This file contains the implementation of the `db_lock` class, which
 * manages locking and unlocking the package database directory using
 * `flock()` system calls.
 *
 * \copyright See COPYING for license terms and COPYRIGHT for notices.
 */
#include "libpkgcore/db_lock.h"
#include "libpkgcore/pkgutil.h"
#include "package_path.h"

#include <cstdlib>
#include <memory>
#include <sys/file.h>

namespace {

// The database and its lock use the same directory descriptor. Refuse
// symlink parents, including a symlink substituted for the state directory.
int open_database_directory(int root_fd)
{
  const std::string path(pkgutil::PKG_DB);
  package_path::descriptor parent(openat(root_fd, ".", package_path::directory_flags));
  if (parent.get() < 0)
    package_path::fail("could not open root", path, errno);
  if (!package_path::open_parent(parent, package_path::components(path), path))
    package_path::fail("could not open database directory", path, ENOENT);
  const int fd = openat(parent.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    package_path::fail("could not open database directory", path, errno);
  return fd;
}

bool same_directory(int lhs, int rhs)
{
  struct stat a, b;
  if (fstat(lhs, &a) < 0 || fstat(rhs, &b) < 0)
    package_path::fail("could not inspect", "database authority", errno);
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

} // namespace

std::string db_lock::resolve_root(const std::string& root)
{
  if (root.empty() || root.find('\0') != std::string::npos)
    throw std::runtime_error("invalid package root");
  std::unique_ptr<char, decltype(&free)> resolved(realpath(root.c_str(), nullptr), free);
  if (!resolved)
    package_path::fail("could not resolve root", root, errno);
  return resolved.get();
}

db_lock::db_lock(const std::string& root, bool exclusive)
    : root_path(resolve_root(root)), root_fd(-1), directory_fd(-1), exclusive(exclusive)
{
  package_path::descriptor selected(open(root_path.c_str(),
      package_path::directory_flags | O_NOFOLLOW));
  if (selected.get() < 0)
    package_path::fail("could not open root", root_path, errno);
  package_path::descriptor directory(open_database_directory(selected.get()));
  if (flock(directory.get(), (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) < 0)
  {
    const int error = errno;
    if (error == EWOULDBLOCK)
      throw std::runtime_error("package database is currently locked by another process");
    package_path::fail("could not lock database directory", root_path, error);
  }
  root_fd = selected.release();
  directory_fd = directory.release();
}

// Detect a replaced root or state directory before using pathname-based
// package operations. This is not a defense against concurrent rename races.
void db_lock::verify() const
{
  package_path::descriptor selected(open(root_path.c_str(),
      package_path::directory_flags | O_NOFOLLOW));
  if (selected.get() < 0)
    package_path::fail("could not open root", root_path, errno);
  if (!same_directory(root_fd, selected.get()))
    throw std::runtime_error("package root changed while database was open");
  package_path::descriptor directory(open_database_directory(selected.get()));
  if (!same_directory(directory_fd, directory.get()))
    throw std::runtime_error("package database directory changed while locked");
}

db_lock::~db_lock()
{
  // Closing releases the flock when the last reference to the open file
  // description is gone. Do not explicitly unlock an inherited description.
  close(directory_fd);
  close(root_fd);
}
