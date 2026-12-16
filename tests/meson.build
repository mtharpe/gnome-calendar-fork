test_env = [
         'G_TEST_SRCDIR=' + meson.current_source_dir(),
       'G_TEST_BUILDDIR=' + meson.current_build_dir(),
  'GSETTINGS_SCHEMA_DIR=' + meson.global_build_root() / 'data',
     'GSETTINGS_BACKEND=memory',
         'MALLOC_CHECK_=2'
]

test_cflags = '-DTEST_DATA_DIR="@0@"'.format(meson.global_source_root() / 'data')

# g_propagate_error transfers ownership; an autoptr argument is a double free.
python3 = find_program('python3')
# Tests in the 'wayland' suite need a real GTK backend: they abort under the SDK
# job's Broadway display (GDK frame-timing warnings, a libadwaita fatal warning).
# tools/run-sdk-tests.sh skips the suite; the wayland-popover job runs it under
# headless weston and mutter. Keep tools/ci/wayland-tests.txt in step.
test('gerror-propagation', python3,
  args: [meson.current_source_dir() / 'check-gerror-propagation.py',
         meson.global_source_root() / 'src'])

# View drops must use the shared save path, not write the calendar directly.
test('drag-save-path', python3,
  args: [meson.current_source_dir() / 'check-drag-save-path.py',
         meson.global_source_root() / 'src' / 'gui' / 'views'])

# Every file with translatable strings must be extracted.
test('potfiles', python3,
  args: [meson.current_source_dir() / 'check-potfiles.py', meson.global_source_root()])

# Packaging generators have unit tests that the build never ran.
test('release-manifest', python3,
  args: [meson.global_source_root() / 'tools' / 'tests' / 'test_release_manifest.py'])
test('calendar-package', python3,
  args: [meson.global_source_root() / 'tools' / 'tests' / 'test_calendar_package.py'])

################
# libgcal-test #
################

sources = files(
  'gcal-simple-server.c',
  'gcal-stub-calendar.c',
  'gcal-conference-test-provider.c',
)

# A release build defines G_DISABLE_ASSERT for the whole project, which turns
# every test assertion into a no-op and makes g_test_init() abort. Test code
# always asserts. The application library keeps the release flags; only
# sources a test target compiles itself (conference-split-store) get asserts.
test_assert_dep = declare_dependency(compile_args: ['-UG_DISABLE_ASSERT'])

libgcal_test = shared_library(
               'gcal-test-private',
              sources: sources,
  include_directories: calendar_incs,
         dependencies: [libgcal_dep, test_assert_dep],
              install: false,
)

libgcal_test_dep = declare_dependency(
            link_with: libgcal_test,
         dependencies: [libgcal_dep, test_assert_dep],
  include_directories: calendar_incs,
)

tests = [
  'daylight-saving',
  'discoverer',
  'event',
  'event-list',
  'internals',
  'range',
  'range-tree',
  'search',
  'server',
  'utils',
  'event-attendee',
  'calendar-read-only',
  'conference-http',
  'conference-web-sessions',
  'conference-web-flow',
  'conference-credentials',
  'conference-event',
  'conference-oauth',
  'conference-zoom',
  'conference-zoom-web',
  'conference-meet',
  'conference-teams',
  'conference-workstation',
  'conference-calendar-payload',
  'conference-calendar-service',
  'conference-refusal',
  'conference-zoom-script',
]

foreach test : tests
  test_name = 'test-@0@'.format(test)
  test_source = ['@0@.c'.format(test_name)]

  test_executable = executable(
       test_name,
      [test_source, compiled_schemas],
          c_args: test_cflags,
    dependencies: libgcal_test_dep,
  )

  # Both account fixtures own org.gnome.OnlineAccounts on the shared private bus.
  test(test, test_executable, env: test_env,
    is_parallel: test not in ['conference-workstation', 'conference-calendar-service'])
endforeach

# The conference store's SQLite handle settings are inspected by wrapping
# sqlite3_open_v2, so this test needs its own link flags.
conference_accounts_test = executable('test-conference-accounts', ['test-conference-accounts.c', compiled_schemas],
  c_args: test_cflags, dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=sqlite3_open_v2'])
test('conference-accounts', conference_accounts_test, env: test_env)

# My-address resolution must not block on the calendar backend when the source
# already identifies the account.
event_invitees_test = executable('test-event-invitees', ['test-event-invitees.c', compiled_schemas],
  c_args: test_cflags, dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=gcal_reminder_dup_account_email'])
test('event-invitees', event_invitees_test, env: test_env)

# The asynchronous Geoclue stop callback must receive an owned reference.
weather_test = executable('test-weather', 'test-weather.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=gclue_simple_new', '-Wl,--wrap=gclue_simple_new_finish',
              '-Wl,--wrap=gclue_simple_get_location', '-Wl,--wrap=gclue_simple_get_client',
              '-Wl,--wrap=gclue_client_call_stop', '-Wl,--wrap=gclue_client_call_stop_finish',
              '-Wl,--wrap=gcal_weather_service_update'])
test('weather', weather_test, env: test_env)

# Each search replaces its timeline subscriber instead of leaking the model.
search_engine_test = executable('test-search-engine', 'test-search-engine.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=gcal_timeline_add_subscriber', '-Wl,--wrap=gcal_timeline_remove_subscriber',
              '-Wl,--wrap=gcal_context_get_manager',
              '-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus'])
test('search-engine', search_engine_test, env: test_env)

# The section's event getter is transfer-none; repeated reads must not leak.
editor_section_test = executable('test-editor-section', 'test-editor-section.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus'])
test('editor-section', editor_section_test, env: test_env)

# The stack label measures its inner label at the size it is given; a row
# revealed from a height of 0 must not be handed to GTK as a measure size.
stack_label_test = executable('test-stack-label', 'test-stack-label.c',
  dependencies: libgcal_test_dep)
test('stack-label', stack_label_test, env: test_env)

# The attendee summary row owns its store and filtered model.
attendee_summary_row_test = executable('test-attendee-summary-row', 'test-attendee-summary-row.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=g_list_store_new', '-Wl,--wrap=gtk_filter_list_model_new'])
test('attendee-summary-row', attendee_summary_row_test, env: test_env, suite: 'wayland')

# The details page owns six filters and six filtered models.
attendee_details_page_test = executable('test-attendee-details-page', 'test-attendee-details-page.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gtk_filter_list_model_new', '-Wl,--wrap=gtk_custom_filter_new'])
test('attendee-details-page', attendee_details_page_test, env: test_env)

# The parsed iCalendar reference belongs to the task result, not the thread.
importer_test = executable('test-importer', 'test-importer.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=i_cal_parser_parse_string'])
test('importer', importer_test, env: test_env)

# The reminders section owns the alarm objects it lists and creates.
reminders_section_test = executable('test-reminders-section', 'test-reminders-section.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gcal_event_get_alarms', '-Wl,--wrap=e_cal_component_alarm_free',
              '-Wl,--wrap=gcal_event_add_alarm'])
test('reminders-section', reminders_section_test, env: test_env)

# The calendar row's optional account line distinguishes same-named calendars.
calendar_row_test = executable('test-calendar-row',
  ['test-calendar-row.c', 'gcal-stub-calendar.c'],
  dependencies: libgcal_test_dep)
test('calendar-row', calendar_row_test, env: test_env)

# gcal_event_get_alarms() returns owned alarm objects; comparison must free them.
event_alarms_test = executable('test-event-alarms', 'test-event-alarms.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=e_cal_component_alarm_free'])
test('event-alarms', event_alarms_test, env: test_env)

# SEQUENCE settling owns the iCalendar strings it compares.
event_sequence_test = executable('test-event-sequence', 'test-event-sequence.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=i_cal_property_as_ical_string', '-Wl,--wrap=g_free'])
test('event-sequence', event_sequence_test, env: test_env)

# The agenda view owns its days model.
agenda_view_test = executable('test-agenda-view', 'test-agenda-view.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=g_list_store_new'])
test('agenda-view', agenda_view_test, env: test_env)

# The timeline owns its monitor store and flatten model.
timeline_test = executable('test-timeline', 'test-timeline.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_list_store_new', '-Wl,--wrap=gtk_flatten_list_model_new'])
test('timeline', timeline_test, env: test_env)

# The context owns its settings and search engine.
context_test = executable('test-context', 'test-context.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=g_dbus_proxy_call_sync', '-Wl,--wrap=gcal_manager_startup'])
test('context', context_test, env: test_env)

# Which events are the user's, and which the user declined (or was still asked
# to answer).
declined_test = executable('test-declined', 'test-declined.c',
  dependencies: libgcal_test_dep)
test('declined', declined_test, env: test_env)

invitation_inbox_test = executable('test-invitation-inbox', 'test-invitation-inbox.c',
  dependencies: libgcal_test_dep)
test('invitation-inbox', invitation_inbox_test, env: test_env)

# The hide-declined setting must exist in the compiled schema, defaulting on.
settings_test = executable('test-settings', ['test-settings.c', compiled_schemas],
  dependencies: libgcal_test_dep)
test('settings', settings_test, env: test_env)

# Legacy writes share one cancellable owned by the manager.
manager_test = executable('test-manager', 'test-manager.c',
  dependencies: libgcal_test_dep)
test('manager', manager_test, env: test_env)

# The month popover owns its date, range and animation.
month_popover_test = executable('test-month-popover', 'test-month-popover.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=adw_timed_animation_new', '-Wl,--wrap=gcal_range_new',
              '-Wl,--wrap=gcal_range_unref', '-Wl,--wrap=g_date_time_unref'])
test('month-popover', month_popover_test, env: test_env)

# Exporting a calendar must not leak the GtkFileDialog.
edit_calendar_page_test = executable('test-edit-calendar-page', 'test-edit-calendar-page.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gcal_context_get_manager', '-Wl,--wrap=gcal_manager_get_source',
              '-Wl,--wrap=gcal_calendar_set_name', '-Wl,--wrap=gcal_calendar_set_visible',
              '-Wl,--wrap=gcal_calendar_set_color',
              '-Wl,--wrap=gtk_file_dialog_new', '-Wl,--wrap=gtk_file_dialog_save'])
test('edit-calendar-page', edit_calendar_page_test, env: test_env)

# Event titles must be exposed to assistive technology in the month/week views.
event_widget_test = executable('test-event-widget', 'test-event-widget.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gtk_widget_measure', '-Wl,--wrap=g_free'])
test('event-widget', event_widget_test, env: test_env)

# The week grid flattens its layout children once, not per frame, and puts the
# current-time line in today's column across a daylight saving change.
week_grid_test = executable('test-week-grid', 'test-week-grid.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gcal_range_tree_get_all_data', '-Wl,--wrap=g_date_time_new_now_local',
              '-Wl,--wrap=gcal_context_get_week_start_day'])
test('week-grid', week_grid_test, env: test_env)

# The week header inserts into sorted weekday arrays instead of re-sorting,
# and moves the "today" style when the clock's day changes.
week_header_test = executable('test-week-header', 'test-week-header.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gcal_event_compare', '-Wl,--wrap=g_date_time_new_now_local',
              '-Wl,--wrap=gcal_context_get_week_start_day'])
test('week-header', week_header_test, env: test_env)

# Typing is debounced and a newer search cancels the previous one.
search_button_test = executable('test-search-button', 'test-search-button.c',
  dependencies: libgcal_test_dep,
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
              '-Wl,--wrap=gcal_search_engine_search', '-Wl,--wrap=gcal_context_get_search_engine',
              '-Wl,--wrap=g_timeout_add'])
test('search-button', search_button_test, env: test_env)

calendar_write_wrappers = [
  'gcal_calendar_get_client',
  'e_client_get_backend_property',
  'e_client_get_backend_property_finish',
  'e_cal_client_create_object',
  'e_cal_client_create_object_finish',
  'e_cal_client_modify_object',
  'e_cal_client_modify_object_finish',
  'e_cal_client_remove_object',
  'e_cal_client_remove_object_finish',
  'e_cal_client_get_object',
  'e_cal_client_get_object_finish',
  'e_cal_client_get_objects_for_uid',
  'e_cal_client_get_objects_for_uid_finish',
  'e_cal_client_get_object_list_as_comps',
  'e_cal_client_get_object_list_as_comps_finish',
]
calendar_write_link_args = []
foreach symbol : calendar_write_wrappers
  calendar_write_link_args += '-Wl,--wrap=' + symbol
endforeach
calendar_write_test = executable(
  'test-conference-calendar-write',
  ['test-conference-calendar-write.c', 'gcal-conference-test-calendar.c', 'gcal-series-test-backend.c', compiled_schemas],
  dependencies: libgcal_test_dep,
  link_args: calendar_write_link_args + ['-Wl,--wrap=gcal_reminders_withdraw_event', '-Wl,--wrap=e_client_is_online',
              '-Wl,--wrap=e_source_get_connection_status', '-Wl,--wrap=e_client_refresh', '-Wl,--wrap=e_client_refresh_finish'],
)
test('conference-calendar-write', calendar_write_test, env: test_env)


provider_test = executable('test-conference-provider', 'test-conference-provider.c', dependencies: libgcal_test_dep)
test('conference-provider', provider_test, env: test_env)

operation_test = executable('test-conference-operation',
  ['test-conference-operation.c', 'gcal-conference-test-calendar.c'],
  dependencies: libgcal_test_dep, link_args: calendar_write_link_args + ['-Wl,--wrap=e_client_is_online', '-Wl,--wrap=e_source_get_connection_status',
              '-Wl,--wrap=e_client_refresh', '-Wl,--wrap=e_client_refresh_finish'])
test('conference-operation', operation_test, env: test_env)
fused_save_test = executable('test-conference-fused-save',
  ['test-conference-fused-save.c', 'gcal-conference-test-calendar.c'],
  dependencies: libgcal_test_dep,
  link_args: calendar_write_link_args + ['-Wl,--wrap=gcal_conference_calendar_service_save_async', '-Wl,--wrap=gcal_conference_workstation_connect_async'])
test('conference-fused-save', fused_save_test, env: test_env)

conference_editor_link_args = calendar_write_link_args + ['-Wl,--wrap=gcal_window_show_toast', '-Wl,--wrap=e_client_is_online', '-Wl,--wrap=e_source_get_connection_status', '-Wl,--wrap=e_client_refresh', '-Wl,--wrap=e_client_refresh_finish', '-Wl,--wrap=e_cal_client_check_save_schedules', '-Wl,--wrap=e_client_get_backend_property_sync', '-Wl,--wrap=gcal_util_ask_recurrence_modification_type', '-Wl,--wrap=gcal_context_get_manager', '-Wl,--wrap=gcal_context_get_conference_manager', '-Wl,--wrap=gcal_manager_get_default_calendar', '-Wl,--wrap=gcal_manager_get_calendars', '-Wl,--wrap=gcal_manager_get_timeline', '-Wl,--wrap=gcal_manager_set_default_calendar', '-Wl,--wrap=gcal_calendar_is_read_only', '-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus']
conference_editor_test = executable('test-conference-editor', ['test-conference-editor.c', 'gcal-conference-test-calendar.c', compiled_schemas], dependencies: libgcal_test_dep,
  # #66: only this test records what is announced; the tests that reuse these args do not.
  link_args: conference_editor_link_args + ['-Wl,--wrap=gtk_accessible_announce', '-Wl,--wrap=gcal_event_save_finish'])
test('conference-editor', conference_editor_test, env: test_env, suite: 'wayland')

# #65: the Meet chain, editor dialog to a stub Google Calendar API through the
# real adapter. It owns org.gnome.OnlineAccounts on the private bus.
meet_chain_test = executable('test-conference-meet-chain',
  ['test-conference-meet-chain.c', 'gcal-series-test-backend.c', 'gcal-conference-test-calendar.c', compiled_schemas],
  dependencies: libgcal_test_dep,
  link_args: conference_editor_link_args + ['-Wl,--wrap=gcal_conference_calendar_service_save_async',
    '-Wl,--wrap=gcal_conference_calendar_service_save_finish', '-Wl,--wrap=gcal_conference_calendar_service_update_occurrence_async',
    '-Wl,--wrap=gcal_conference_calendar_service_update_occurrence_finish'])
test('conference-meet-chain', meet_chain_test, env: test_env, timeout: 120, is_parallel: false)

conference_settings_test = executable('test-conference-settings', ['test-conference-settings.c', 'gcal-conference-test-calendar.c'], dependencies: libgcal_test_dep, link_args: calendar_write_link_args + ['-Wl,--wrap=e_client_is_online', '-Wl,--wrap=gcal_util_launch_gnome_settings', '-Wl,--wrap=gcal_conference_manager_connect_for_account_async',
    '-Wl,--wrap=gcal_conference_manager_resolve_split_async', '-Wl,--wrap=gcal_conference_manager_resolve_split_finish', '-Wl,--wrap=gcal_conference_ui_alert',
    '-Wl,--wrap=gcal_conference_manager_resolve_outcome_async', '-Wl,--wrap=gcal_conference_manager_resolve_outcome_finish',
    '-Wl,--wrap=adw_alert_dialog_choose', '-Wl,--wrap=adw_alert_dialog_choose_finish',
    '-Wl,--wrap=g_dbus_connection_call', '-Wl,--wrap=g_dbus_connection_call_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_sync'])
test('conference-settings', conference_settings_test, env: test_env, timeout: 60, is_parallel: false)

reminder_wrappers = ['e_reminder_watcher_set_default_zone', 'g_application_send_notification', 'g_application_withdraw_notification', 'gcal_reminder_dup_account_email', 'gcal_reminder_lookup_current', 'e_reminder_watcher_ref_opened_client', 'e_reminder_watcher_dup_past', 'e_reminder_watcher_dup_snoozed', 'e_reminder_watcher_dismiss', 'e_reminder_watcher_snooze']
reminder_link_args = []
foreach symbol : reminder_wrappers
  reminder_link_args += '-Wl,--wrap=' + symbol
endforeach
reminder_test = executable('test-reminders', ['test-reminders.c', compiled_schemas], dependencies: libgcal_test_dep, link_args: reminder_link_args)
test('reminders', reminder_test, env: test_env)

gjs = find_program('gjs', required: false)
if gjs.found()
  test('reminder-actions', gjs, args: ['-m', meson.project_source_root() / 'extension/tests/test-snooze-actions.js'])
  test('conference-inspection-schema', gjs, args: ['-m', meson.project_source_root() / 'tests/test-conference-session-schema.js'])
  test('conference-zoom-web-protocol', gjs, args: ['-m', meson.project_source_root() / 'tests/test-conference-zoom-web-protocol.js'])
endif

# The month date chooser's drop target must carry its own widget as user data.
date_chooser_drop_test = executable('test-date-chooser-drop', 'test-date-chooser-drop.c',
  dependencies: libgcal_test_dep, link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus'])
test('date-chooser-drop', date_chooser_drop_test, env: test_env)

# Shell search: activation, and subscription to its own timeline, over the test bus.
shell_search_provider_test = executable('test-shell-search-provider', 'test-shell-search-provider.c',
  dependencies: libgcal_test_dep, link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus',
    '-Wl,--wrap=gcal_context_get_manager', '-Wl,--wrap=g_application_activate',
    '-Wl,--wrap=gcal_calendar_monitor_is_complete', '-Wl,--wrap=gcal_calendar_get_visible',
    '-Wl,--wrap=g_date_time_to_local', '-Wl,--wrap=g_date_time_unref', '-Wl,--wrap=gcal_timeline_set_filter',
    '-Wl,--wrap=gcal_application_set_uuid', '-Wl,--wrap=gcal_application_set_initial_date'])
test('shell-search-provider', shell_search_provider_test, env: test_env)

# The installed search-provider ini names the path the application exports (#73).
search_provider_path_test = executable('test-search-provider-path', 'test-search-provider-path.c',
  dependencies: libgcal_test_dep,
  c_args: ['-DSEARCH_PROVIDER_INI="@0@"'.format(search_provider_ini.full_path())],
  link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus'])
test('search-provider-path', search_provider_path_test, env: test_env)

# Real native date/time controls; no portal activation in the isolated test bus.
date_time_chooser_test = executable('test-date-time-chooser', 'test-date-time-chooser.c',
  dependencies: libgcal_test_dep, link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus', '-Wl,--wrap=gcal_time_zone_dialog_get_time_zone'])
test('date-time-chooser', date_time_chooser_test, env: test_env, suite: 'wayland')

week_view_scroll_test = executable('test-week-view-scroll', 'test-week-view-scroll.c',
  dependencies: libgcal_test_dep, link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus'])
test('week-view-scroll', week_view_scroll_test, env: test_env, suite: 'wayland')

# Replies go to a fixture write backend through a wrapped manager; dialogs are
# recorded and answered by the test instead of being shown.
event_popover_test = executable('test-event-popover', ['test-event-popover.c', 'gcal-series-test-backend.c'],
  dependencies: libgcal_test_dep, link_args: ['-Wl,--wrap=g_dbus_proxy_new_for_bus_sync', '-Wl,--wrap=g_dbus_proxy_new_for_bus', '-Wl,--wrap=gcal_calendar_is_read_only',
    '-Wl,--wrap=gcal_context_get_manager', '-Wl,--wrap=adw_dialog_present', '-Wl,--wrap=adw_alert_dialog_choose', '-Wl,--wrap=adw_alert_dialog_choose_finish',
    '-Wl,--wrap=gtk_uri_launcher_launch', '-Wl,--wrap=gtk_uri_launcher_launch_finish',
    '-Wl,--wrap=gcal_event_dup_invitees', '-Wl,--wrap=gtk_file_dialog_new', '-Wl,--wrap=gtk_file_dialog_save',
    '-Wl,--wrap=gcal_util_ask_reply_scope', '-Wl,--wrap=gcal_window_show_toast',
    '-Wl,--wrap=gcal_manager_get_timeline',
    '-Wl,--wrap=gcal_manager_get_calendars',
    '-Wl,--wrap=gclue_simple_new', '-Wl,--wrap=gclue_simple_new_finish',
    '-Wl,--wrap=gtk_popover_popdown', '-Wl,--wrap=gtk_popover_popup',
    '-Wl,--wrap=g_timeout_add_seconds', '-Wl,--wrap=g_timeout_add_seconds_full',
    '-Wl,--wrap=gcal_event_popover_new'])
test('event-popover', event_popover_test, env: test_env, suite: 'wayland')

# Store/journal tests deliberately avoid desktop services and manager mocks.
split_store_test = executable('test-conference-split-store',
  ['test-conference-split-store.c', '../src/conferencing/gcal-conference-types.c',
   '../src/conferencing/gcal-conference-operation.c', '../src/conferencing/gcal-conference-store.c'],
  include_directories: calendar_incs,
  dependencies: [libecal_dep, libedataserver_dep, libical_dep, sqlite_dep, gio_dep, gtk_dep, test_assert_dep])
test('conference-split-store', split_store_test, env: test_env)

series_manager_test = executable('test-conference-series-manager',
  ['test-conference-series-manager.c', 'gcal-series-test-backend.c', 'gcal-conference-test-calendar.c'],
  dependencies: libgcal_test_dep,
  link_args: calendar_write_link_args + ['-Wl,--wrap=gcal_conference_calendar_service_save_async',
    '-Wl,--wrap=gcal_conference_calendar_service_cancel_occurrence_async',
    '-Wl,--wrap=gcal_conference_calendar_service_update_occurrence_async',
    '-Wl,--wrap=e_client_refresh', '-Wl,--wrap=e_client_refresh_finish', '-Wl,--wrap=e_client_is_online',
    '-Wl,--wrap=e_source_get_connection_status',
    '-Wl,--wrap=gcal_conference_store_list_owned', '-Wl,--wrap=gcal_conference_store_commit_split_future',
    '-Wl,--wrap=gcal_conference_store_save_operation', '-Wl,--wrap=e_cal_client_get_timezone_sync'])
test('conference-series-manager', series_manager_test, env: test_env, timeout: 120, is_parallel: false)

# The shared editor/view save path, against the same complete-UID-set backend.
event_save_test = executable('test-event-save',
  ['test-event-save.c', 'gcal-series-test-backend.c', 'gcal-conference-test-calendar.c'],
  dependencies: libgcal_test_dep, link_args: calendar_write_link_args + ['-Wl,--wrap=gcal_event_dup_alarms', '-Wl,--wrap=e_cal_component_alarm_free'])
test('event-save', event_save_test, env: test_env)

# Exercise the pure planner against a real EDS cache when backend development
# headers are installed; recurrence-engine tests remain available everywhere.
series_split_deps = [libgcal_test_dep]
series_split_cflags = [test_cflags]
series_cache_dep = dependency('libedata-cal-2.0', required: false)
if series_cache_dep.found()
  series_split_deps += [series_cache_dep]
  series_split_cflags += ['-DHAVE_SERIES_TEST_CACHE']
endif
series_split_test = executable('test-conference-series-split',
  ['test-conference-series-split.c', compiled_schemas],
  dependencies: series_split_deps, c_args: series_split_cflags)
test('conference-series-split', series_split_test, env: test_env)

# Invitation replies, against the same complete-UID-set backend. Read-only and
# delivery capability are forced through wraps.
event_reply_test = executable('test-event-reply',
  ['test-event-reply.c', 'gcal-series-test-backend.c', 'gcal-conference-test-calendar.c'],
  dependencies: libgcal_test_dep,
  link_args: calendar_write_link_args + ['-Wl,--wrap=gcal_calendar_is_read_only', '-Wl,--wrap=e_client_check_capability'])
test('event-reply', event_reply_test, env: test_env)
