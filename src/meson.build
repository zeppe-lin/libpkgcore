conf = configuration_data()

foreach k, v: pkg_meta + install_paths
  conf.set_quoted(k, v)
endforeach

# Public database constants are relative to the selected package root.
conf.set_quoted('PKG_STATE_DIR', install_paths['SHAREDSTATEDIR'].strip('/') / 'pkg')
conf.set_quoted('LDCONFIG_CONF_PATH', install_paths['SYSCONFDIR'].strip('/') / 'ld.so.conf')

conf.set10('ENABLE_EXTRACT_ACL', get_option('extract_acl'))
conf.set10('ENABLE_EXTRACT_XATTR', get_option('extract_xattr'))

configure_file(
  output: 'libpkgcore-config.h',
  configuration: conf,
)

public_inc = include_directories('../include')
internal_inc = include_directories('.')

libpkgcore = library(
  'pkgcore',
  [
    'db_lock.cpp',
    'fs_utils.cpp',
    'pkgutil.cpp',
  ],
  cpp_args: ['-D_FILE_OFFSET_BITS=64'],
  include_directories: [public_inc, internal_inc],
  dependencies: [libarchive_dep],
  install: true,
  version: meson.project_version(),
  soversion: '7',
)

libpkgcore_dep = declare_dependency(
  version: meson.project_version(),
  link_with: libpkgcore,
  include_directories: public_inc,
  dependencies: [libarchive_dep],
  compile_args: ['-D_FILE_OFFSET_BITS=64'],
)

meson.override_dependency('libpkgcore', libpkgcore_dep)

install_headers(
  '../include/libpkgcore/libpkgcore.h',
  '../include/libpkgcore/db_lock.h',
  '../include/libpkgcore/fs_utils.h',
  '../include/libpkgcore/pkgutil.h',
  subdir: 'libpkgcore',
)

pkgconf.generate(
  libpkgcore,
  name: 'libpkgcore',
  filebase: 'libpkgcore',
  description: 'Core package management library',
  extra_cflags: ['-D_FILE_OFFSET_BITS=64'],
  requires_private: ['libarchive'],
)
