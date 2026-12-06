calendar_incs +=  include_directories('.')

calendar_management_blueprint_files = files(
  'calendar-row.blp',
  'gcal-calendar-management-dialog.blp',
  'gcal-calendars-page.blp',
  'gcal-edit-calendar-page.blp',
  'gcal-new-local-calendar-page.blp',
  'gcal-new-online-calendar-page.blp',
)
calendar_management_ui_files = []
foreach blueprint : calendar_management_blueprint_files
  calendar_management_ui_files += blueprint.full_path().split('/')[-1].replace('.blp', '.ui')
endforeach
blueprints = custom_target(
 'blueprints',
  input: calendar_management_blueprint_files,
  output: calendar_management_ui_files,
  command: [
    find_program('blueprint-compiler'),
    'batch-compile',
    '@OUTDIR@',
    '@CURRENT_SOURCE_DIR@',
    '@INPUT@',
  ],
)

built_sources += gnome.compile_resources(
  'calendar-management-resources',
  'calendar-management.gresource.xml',
  c_name: 'calendar_management',
  dependencies: blueprints,
)

sources += files(
  'gcal-calendar-management-dialog.c',
  'gcal-calendar-management-page.c',
  'gcal-calendars-page.c',
  'gcal-edit-calendar-page.c',
  'gcal-new-local-calendar-page.c',
  'gcal-new-online-calendar-page.c',
)
