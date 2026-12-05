project(
  'libpkgcore',
  'cpp',
  version: '8.0.0',
  license: 'GPL-3.0-or-later',
  meson_version: '>=1.2.0',
  default_options: [
    'cpp_std=c++11',
    'warning_level=3',
    'default_library=shared',
    'b_ndebug=if-release',
  ],
)

prefix = get_option('prefix')

library_kind = get_option('default_library')
if library_kind == 'both'
  error('libpkgcore requires separate shared and static builds')
endif

want_static = get_option('link_mode') == 'static'
if (library_kind == 'static') != want_static
  error('default_library and link_mode must both select shared or static')
endif

libarchive_dep = dependency(
  'libarchive',
  required: true,
  static: want_static,
)

pkgconf = import('pkgconfig')

pkg_meta = {
  'PACKAGE_NAME': meson.project_name(),
  'PACKAGE_VERSION': meson.project_version(),
  'PACKAGE_STRING': meson.project_name() + ' ' + meson.project_version(),
  'PACKAGE_BUGREPORT': 'https://github.com/zeppe-lin/libpkgcore/issues',
  'PACKAGE_URL': 'https://github.com/zeppe-lin/libpkgcore',
}

install_paths = {
  'PREFIX': prefix,
  'SYSCONFDIR': prefix / get_option('sysconfdir'),
  'SHAREDSTATEDIR': prefix / get_option('sharedstatedir'),
  'BINDIR': prefix / get_option('bindir'),
  'SBINDIR': prefix / get_option('sbindir'),
}

subdir('src')
subdir('man')
subdir('tests')
