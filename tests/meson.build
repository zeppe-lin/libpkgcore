if get_option('tests').allowed()
  pkgutil_signal_neutral_test = executable(
    'pkgutil-signal-neutral-test',
    'pkgutil_signal_neutral.cpp',
    dependencies: libpkgcore_dep,
  )

  test('pkgutil preserves signal state', pkgutil_signal_neutral_test)

  ldconfig_test = executable(
    'ldconfig-test',
    'ldconfig.cpp',
    include_directories: include_directories('../src'),
  )
  test('ldconfig propagates child failure', ldconfig_test)

  database_test = executable(
    'pkgutil-database-test',
    'pkgutil_database.cpp',
    dependencies: libpkgcore_dep,
  )
  test('pkgutil database and lock invariants', database_test,
    args: [install_paths['SHAREDSTATEDIR'].strip('/'),
           install_paths['SYSCONFDIR'].strip('/')])

  operations_test = executable(
    'pkgutil-operations-test',
    'pkgutil_operations.cpp',
    dependencies: libpkgcore_dep,
  )
  foreach scenario : ['normal', 'package-failure', 'files-failure', 'permission', 'unopened']
    test('pkgutil removal - ' + scenario, operations_test, args: [scenario])
  endforeach

  foreach scenario : ['install', 'cross-package-symlinks', 'truncated-open', 'truncated-footprint',
                      'truncated-install', 'install-failure', 'upgrade-failure']
    test('pkgutil archive - ' + scenario, operations_test, args: [scenario])
  endforeach

  foreach scenario : ['invalid-paths', 'relative-root', 'removal-boundary', 'archive-replacement',
                      'boundary-traversal', 'boundary-absolute', 'boundary-symlink-parent',
                      'boundary-archive-symlink', 'boundary-directory-symlink',
                      'boundary-rejected-symlink',
                      'boundary-hardlink-traversal', 'boundary-hardlink-absolute',
                      'boundary-hardlink-existing', 'boundary-hardlink-filtered']
    test('pkgutil paths - ' + scenario, operations_test, args: [scenario])
  endforeach

  foreach scenario : ['rejected-staging', 'rejected-staging-failure']
    test('pkgutil staging - ' + scenario, operations_test, args: [scenario])
  endforeach

  features_test = executable(
    'pkgcore-features-test',
    'pkgcore_features.cpp',
    dependencies: libpkgcore_dep,
  )
  test('pkgcore-features', features_test,
    args: [get_option('extract_acl') ? 'true' : 'false',
           get_option('extract_xattr') ? 'true' : 'false'])
endif
