subdir('calendar-management')
subdir('common')
subdir('event-editor')
subdir('icons')
subdir('importer')
subdir('views')

calendar_incs +=  include_directories('.')

gui_blueprint_files = files(
    'gcal-calendar-list.blp',
    'gcal-calendar-navigation-button.blp',
    'gcal-event-popover.blp',
    'gcal-event-widget.blp',
    'gcal-inbox-button.blp',
    'gcal-meeting-row.blp',
    'gcal-quick-add-popover.blp',
    'gcal-search-button.blp',
    'gcal-sync-indicator.blp',
    'gcal-weather-settings.blp',
    'gcal-window.blp',
    'gcal-conference-account-page.blp',
    'gcal-conference-meetings-page.blp',
    'gcal-conference-settings.blp',
    'shortcuts-dialog.blp',
)
gui_ui_files = []
foreach blueprint : gui_blueprint_files
  gui_ui_files += blueprint.full_path().split('/')[-1].replace('.blp', '.ui')
endforeach
blueprints = custom_target(
  'blueprints',
  input: gui_blueprint_files,
  output: gui_ui_files,
  command: [
    find_program('blueprint-compiler'),
    'batch-compile',
    '@OUTDIR@',
    '@CURRENT_SOURCE_DIR@',
    '@INPUT@',
  ],
)

built_sources += gnome.compile_resources(
  'gui-resources',
  'gui.gresource.xml',
  c_name: 'gui',
  dependencies: blueprints,
)

sources += files(
  'gcal-application.c',
  'gcal-bidi.c',
  'gcal-calendar-list.c',
  'gcal-calendar-navigation-button.c',
  'gcal-drop-overlay.c',
  'gcal-event-popover.c',
  'gcal-event-widget.c',
  'gcal-event-widget-pool.c',
  'gcal-fading-label.c',
  'gcal-gizmo.c',
  'gcal-inbox-button.c',
  'gcal-meeting-row.c',
  'gcal-overflow-bin.c',
  'gcal-overflow-bin-layout.c',
  'gcal-quick-add-popover.c',
  'gcal-search-button.c',
  'gcal-sync-indicator.c',
  'gcal-tests.c',
  'gcal-weather-settings.c',
  'gcal-window.c',
  'gcal-conference-account-page.c',
  'gcal-conference-meetings-page.c',
  'gcal-conference-settings-common.c',
  'gcal-conference-settings.c',
)
