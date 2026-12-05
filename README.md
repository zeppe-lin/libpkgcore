OVERVIEW
========

`libpkgcore` is the core package management library extracted from
CRUX `pkgutils`.
It provides foundational classes and functions for package utilities
such as `pkgadd(8)`, `pkgrm(8)`, and `pkginfo(1)` - handling package
installation, removal, and information queries.

This distribution is a fork of CRUX `pkgutils` at commit 9ca0da6
(Sat Nov 17 2018) with the following differences:
  * Code organized into a standalone library (`libpkgcore`) and
    utilities ([pkgutils](https://github.com/zeppe-lin/pkgutils))
  * Support for `zstd` archive formats
  * Optional support for preserving ACLs and xattrs

See the git log for full history.

Original sources:
  * https://git.crux.nu/tools/pkgutils.git

---

REQUIREMENTS
============

Build-time
----------
  * C++11 compiler (GCC 4.8.1+, Clang 3.3+)
  * Meson 1.2.0 or later
  * Ninja
  * `scdoc(1)` to generate manual pages
    (enabled by default via the `manpages` option)
  * `pkg-config(1)`
  * `libarchive(3)` headers and library
  * Linux userspace API headers (`linux-headers` on Alpine,
    `linux-libc-dev` on Debian/Ubuntu) for non-overwriting rejected-file staging

---

INSTALLATION
============

General
-------

```sh
# Configure
meson setup build

# Compile
meson compile -C build

# Install
meson install -C build
```

Options
-------

Enable ACL support:

```sh
meson setup build -Dextract_acl=true
```

Enable xattr support:

```sh
meson setup build -Dextract_xattr=true
```

Enable both:

```sh
meson setup build -Dextract_acl=true -Dextract_xattr=true
```

Link Mode
---------

The build system supports controlling how external dependencies are
linked.

- `default_library` controls whether `libpkgcore` itself is built as a
  static or shared library.
- `link_mode` controls whether dependencies are linked dynamically or
  statically.

Use matching values for `default_library` and `link_mode`.
Build static and shared libraries in separate build directories.

Shared library builds cannot reliably link against non-PIC static
dependencies.

Build type
----------

Debug:

```sh
meson setup build -Dbuildtype=debug
```

Release:

```sh
meson setup build -Dbuildtype=release -Db_ndebug=if-release
```

Sanitizers and tests
--------------------

Use Meson's native sanitizer interface with a dedicated debug build:

```sh
meson setup build-sanitize --buildtype=debug \
  -Db_sanitize=address,undefined
meson test -C build-sanitize --print-errorlogs
```

Individual sanitizers can be selected with `-Db_sanitize=address`
or `-Db_sanitize=undefined`. Tests are enabled by default and can be
omitted using `-Dtests=disabled`.

Distribution paths
------------------

Select the target filesystem layout explicitly when packaging:

```sh
meson setup build --prefix=/usr --sysconfdir=/etc \
  --sharedstatedir=/var/lib --sbindir=/usr/sbin
```

Database and linker configuration paths are relative to the selected
package root. The configured `ldconfig` executable is a host path.

pkg-config
----------

Compiler flags:

```sh
pkg-config --cflags libpkgcore
```

Link flags:

```sh
pkg-config --libs libpkgcore
```

Static link flags:

```sh
pkg-config --static --libs libpkgcore
```

Layout
------

- `include/` - public headers
- `src/` - library sources
- `man/` - manual page sources
- `tests/` - regression tests

---

DOCUMENTATION
=============

Library API is documented in header files under `include/libpkgcore`.

---

LICENSE
=======

`libpkgcore` is licensed under the
[GNU General Public License v3 or later](https://gnu.org/licenses/gpl.html).

See `COPYING` for license terms and `COPYRIGHT` for notices.
