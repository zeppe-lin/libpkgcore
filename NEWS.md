# libpkgcore

## 8.0.0

### API and ABI

- Bump the SONAME to `libpkgcore.so.7`. Rebuild all consumers.
- Replace caller-managed database locking with `db_open(root, exclusive)`.
  A `pkgutil` session owns its lock and snapshot; mutation requires an
  exclusive session. Empty roots and access-mode changes are rejected.
- Make `pkgutil` and `db_lock` non-copyable.
- Expose optional ACL/xattr capabilities via `pkgcore_features()`;
  remove the library's frontend-specific `print_version()` routine.
- Keep the on-disk package database format unchanged.

### Database and filesystem

- Replace snapshots only after a successful open; keep the previous
  session on failure. Read and commit through the locked directory.
- Validate canonical relative ownership paths and refuse symlinked
  intermediate components in package filesystem operations.
- Preserve ownership records if removal fails. Keep shared objects
  and tolerate missing files and nonempty directories.
- Report archive read, extraction and dynamic linker cache failures.
- Preserve normal symlink objects and constrain archive hardlinks to
  objects extracted by the current installation.
- Add non-overwriting rejected-file staging for caller-selected
  obsolete paths. Cross-filesystem moves fail safely.
- Package operations still do not provide transactional rollback.

### Build and documentation

- Parameterize package state, configuration and installation paths.
- Correct pkg-config include paths and exported compile flags.
- Add native Meson sanitizer builds and regression coverage for
  locking, path boundaries, removal, archive failures, optional
  extraction features and rejected-file staging.
- Distribute under GPL-3.0-or-later using the existing or-later grant.
