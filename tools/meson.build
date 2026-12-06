# Developer-only diagnostic; never installed in the Calendar package.
executable('verify-zoom-lifecycle', 'verify-zoom-lifecycle.c', dependencies: libgcal_dep, install: false)
executable('verify-workstation-session', 'verify-workstation-session.c', dependencies: libgcal_dep, install: false)
executable('verify-calendar-lifecycle', 'verify-calendar-lifecycle.c', dependencies: libgcal_dep, install: false)
executable('inspect-conference-session', 'inspect-conference-session.c',
  dependencies: libgcal_dep,
  c_args: [
    '-DGCAL_INSPECTION_SCHEMA="' + meson.current_source_dir() / 'conference-session-schema.js' + '"',
    '-DGCAL_INSPECTION_PROBE="' + meson.current_source_dir() / 'conference-zoom-inspect.js' + '"',
    '-DGCAL_INSPECTION_PREFLIGHT="' + meson.current_source_dir() / 'conference-zoom-preflight.js' + '"',
    '-DGCAL_INSPECTION_DISABLE_SYNC="' + meson.current_source_dir() / 'conference-zoom-disable-sync.js' + '"',
  ],
  install: false,
)
