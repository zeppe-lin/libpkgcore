if get_option('manpages')
  scdoc = find_program('scdoc')
  curdir = meson.current_source_dir()
  conf = configuration_data()

  foreach k, v: pkg_meta + install_paths
    conf.set(k, v)
  endforeach

  foreach section, pages: {
    '3': [ 'db_lock', 'fs_utils', 'libpkgcore', 'pkgutil' ],
    '7': [ 'libpkgcore' ],
  }
    foreach page: pages
      name = page + '.' + section

      generated_scd = configure_file(
        input: curdir / (name + '.scd.in'),
        output: name + '.scd',
        configuration: conf,
      )

      custom_target(
        name,
        input: generated_scd,
        output: name,
        command: [scdoc],
        feed: true,
        capture: true,
        install: true,
        install_dir: get_option('mandir') / ('man' + section),
        install_tag: 'man',
      )
    endforeach
  endforeach
endif
