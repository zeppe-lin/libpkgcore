/*
 * Internal path discipline for package-owned objects.
 * See COPYING for license terms and COPYRIGHT for notices.
 */
#pragma once

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace package_path {

// O_PATH needs search permission rather than read permission on directories.
// This preserves unlink semantics for write/search-only parent directories.
constexpr int directory_flags = O_PATH | O_DIRECTORY | O_CLOEXEC;

// Keep a single spelling for database ownership and archive policy matching.
// A trailing slash is retained by the manifest as its directory marker.
inline std::vector<std::string> components(const std::string& path)
{
  if (path.empty() || path.front() == '/' ||
      path.find_first_of("\r\n") != std::string::npos ||
      path.find('\0') != std::string::npos)
    throw std::runtime_error("invalid package path: " + path);
  std::vector<std::string> result;
  for (std::size_t start = 0; start < path.size();)
  {
    const auto end = path.find('/', start);
    const auto part = path.substr(start, end == std::string::npos ? end : end - start);
    if (part.empty() || part == "." || part == "..")
      throw std::runtime_error("invalid package path: " + path);
    result.push_back(part);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return result;
}

class descriptor
{
public:
  explicit descriptor(int value) : fd(value) {}
  ~descriptor() { if (fd >= 0) close(fd); }
  descriptor(const descriptor&) = delete;
  descriptor& operator=(const descriptor&) = delete;
  int get() const { return fd; }
  int release() { const int value = fd; fd = -1; return value; }
  void reset(int value) { if (fd >= 0) close(fd); fd = value; }
private:
  int fd;
};

inline void fail(const char* operation, const std::string& path, int error)
{
  throw std::runtime_error(std::string(operation) + " " + path + ": " + strerror(error));
}

// Open each parent independently; never follow intermediate symlinks.
// A missing parent means the object is absent. A symlink or other failure
// is not absence. The final component is deliberately not dereferenced.
inline bool open_parent(descriptor& parent, const std::vector<std::string>& parts,
                        const std::string& path)
{
  for (std::size_t i = 0; i + 1 < parts.size(); ++i)
  {
    const int next = openat(parent.get(), parts[i].c_str(),
                           directory_flags | O_NOFOLLOW);
    if (next < 0)
    {
      const int error = errno;
      if (error == ENOENT) return false;
      fail("could not traverse", path, error);
    }
    parent.reset(next);
  }
  return true;
}

inline bool inspect(const std::string& root, const std::string& path, struct stat& st)
{
  const auto parts = components(path);
  descriptor parent(open(root.c_str(), directory_flags));
  if (parent.get() < 0) fail("could not open root", root, errno);
  if (!open_parent(parent, parts, path)) return false;
  if (fstatat(parent.get(), parts.back().c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0)
    return true;
  const int error = errno;
  if (error == ENOENT) return false;
  fail("could not inspect", path, error);
  return false;
}

// Remove one object, not its descendants. Return false for absent objects
// and nonempty directories. A directory marker cannot remove a non-directory.
inline bool remove_one(const std::string& root, const std::string& path)
{
  const auto parts = components(path);
  descriptor parent(open(root.c_str(), directory_flags));
  if (parent.get() < 0) fail("could not open root", root, errno);
  if (!open_parent(parent, parts, path)) return false;
  struct stat st;
  if (fstatat(parent.get(), parts.back().c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0)
  {
    const int error = errno;
    if (error == ENOENT) return false;
    fail("could not inspect", path, error);
  }
  const bool directory = S_ISDIR(st.st_mode);
  if (path.back() == '/' && !directory)
    throw std::runtime_error("directory marker names a non-directory: " + path);
  if (unlinkat(parent.get(), parts.back().c_str(), directory ? AT_REMOVEDIR : 0) == 0)
    return true;
  const int error = errno;
  if (error == ENOENT || (directory && (error == ENOTEMPTY || error == EEXIST)))
    return false;
  fail("could not remove", path, error);
  return false;
}

} // namespace package_path
