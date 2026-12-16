/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdlib.h>

#include "gcal-application.h"
#include "gcal-calendar-combo-row.h"
#include "gcal-calendar-row.h"
#include "gcal-conference-event.h"
#include "gcal-conference-operation.h"
#include "gcal-context.h"
#include "gcal-conference-section.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-conference-test-provider.h"
#include "gcal-event-editor-dialog.h"
#include "gcal-event-editor-section.h"
#include "gcal-schedule-section.h"
#include "gcal-summary-section.h"
#include "gcal-date-time-chooser.h"
#include "gcal-date-chooser-row.h"
#include "gcal-event-popover.h"
#include "gcal-event-widget.h"
#include "gcal-window.h"
#include "gcal-timeline.h"
#include "gcal-attendees-section.h"
#include "gcal-view-private.h"
#include "gcal-calendar-write-private.h"
#include <glib/gstdio.h>
#include <libical/ical.h>
#include <sqlite3.h>

typedef struct
{
  char *directory, *path;
  GcalConferenceStore *store;
  GcalManager *calendar_manager;
  GcalConferenceManager *manager;
  GListStore *calendars, *sources;
  GcalCalendar *a, *b;
  GcalTimeline *window_timeline;
  GcalEvent *event;
  GcalConferenceConnection *host_a, *host_b;
  GcalConferenceSection *section;
  guint default_sets;
} Fixture;
static Fixture *current_fixture;
static char *toast_message;
static GtkWindow *toast_window;
static gboolean plain_split_without_manager;
GcalManager *
__wrap_gcal_context_get_manager (GcalContext *context)
{
  return current_fixture->calendar_manager;
}
GcalConferenceManager *
__wrap_gcal_context_get_conference_manager (GcalContext *context)
{
  return plain_split_without_manager ? NULL : current_fixture->manager;
}
void
__wrap_gcal_manager_set_default_calendar (GcalManager *manager, GcalCalendar *calendar)
{
  current_fixture->default_sets++;
}
GcalCalendar *
__wrap_gcal_manager_get_default_calendar (GcalManager *manager)
{
  return current_fixture->a;
}
GList *
__wrap_gcal_manager_get_calendars (GcalManager *manager)
{
  return g_list_append (g_list_prepend (NULL, current_fixture->a), current_fixture->b);
}
GcalTimeline *
__wrap_gcal_manager_get_timeline (GcalManager *manager)
{
  if (!current_fixture->window_timeline)
    current_fixture->window_timeline = gcal_timeline_new_augmented (2.0);
  return current_fixture->window_timeline;
}
gboolean
__wrap_gcal_calendar_is_read_only (GcalCalendar *calendar)
{
  ECalClient *client = gcal_calendar_get_client (calendar);
  return !client || e_client_is_readonly (E_CLIENT (client));
}
GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info, const char *name, const char *path, const char *interface, GCancellable *cancel, GError **error)
{
  if (g_strcmp0 (name, "org.freedesktop.portal.Desktop") == 0)
    flags |= G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START;
  return __real_g_dbus_proxy_new_for_bus_sync (bus, flags, info, name, path, interface, cancel, error);
}

static guint pending_proxy_requests;
typedef struct
{
  GAsyncReadyCallback callback;
  gpointer data;
} ProxyRequest;
static void
on_test_proxy_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  ProxyRequest *request = data;
  request->callback (source, result, request->data);
  pending_proxy_requests--;
  g_free (request);
}
void __real_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_proxy_new_for_bus (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info, const char *name, const char *path, const char *interface, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  /* Isolate the clock's optional logind proxy from the host system bus. */
  if (bus == G_BUS_TYPE_SYSTEM)
    {
      bus = G_BUS_TYPE_SESSION;
      flags |= G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START;
      ProxyRequest *request = g_new0 (ProxyRequest, 1);
      request->callback = callback;
      request->data = data;
      pending_proxy_requests++;
      __real_g_dbus_proxy_new_for_bus (bus, flags, info, name, path, interface, cancel, on_test_proxy_ready, request);
      return;
    }
  __real_g_dbus_proxy_new_for_bus (bus, flags, info, name, path, interface, cancel, callback, data);
}

static GcalAskRecurrenceCallback recurrence_callback;
static gpointer recurrence_data;
static GcalEvent *recurrence_event;
static gboolean recurrence_deleting;
void
__wrap_gcal_util_ask_recurrence_modification_type (GtkWidget *parent, GcalEvent *event, gboolean deleting, GcalAskRecurrenceCallback callback, gpointer data)
{
  g_assert_null (recurrence_callback);
  recurrence_callback = callback;
  recurrence_data = data;
  recurrence_event = event;
  recurrence_deleting = deleting;
}

/* Answer the recurrence dialog the way a user can. */
static void
answer_recurrence (GcalRecurrenceModType mod)
{
  while (!recurrence_callback)
    g_main_context_iteration (NULL, TRUE);
  /* The dialog never offers All Events. */
  g_assert_cmpint (mod, !=, GCAL_RECURRENCE_MOD_ALL);
  GcalAskRecurrenceCallback callback = recurrence_callback;
  recurrence_callback = NULL;
  callback (recurrence_event, mod, recurrence_data);
}

/* All Future Events loads the stored series to find out whether the chosen
 * occurrence is its first meeting. Answer that lookup with @series_ics. */
static void
complete_series_lookup (const char *series_ics)
{
  while (!gcal_test_calendar_transport.lookup_task)
    g_main_context_iteration (NULL, TRUE);
  gcal_test_calendar_complete_lookup (series_ics);
  while (g_main_context_iteration (NULL, FALSE)) ;
}

/* Records a confirmed room for the series in @master_ics, as an earlier save
 * would have, and returns the stored series with its conference link. */
static char *
own_series (Fixture *f, const char *master_ics)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (master_ics);
  g_autoptr (GcalEvent) master = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->account_key = g_strdup ("source:source"); op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup (e_cal_component_get_uid (component)); op->recurrence_id = g_strdup ("");
  op->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->host_a), "host-a", "issuer", "series-room", "https://zoom.us/j/555", NULL);
  g_assert_true (gcal_conference_event_apply (master, op->resource, NULL));
  op->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (master)));
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  return g_strdup (op->desired_ics);
}

/* The first meeting of @master_ics as the calendar projects it: the master
 * with a RECURRENCE-ID line for its own start. */
static char *
first_occurrence_ics (const char *master_ics, const char *rid_line)
{
  const char *uid = strstr (master_ics, "UID:");
  g_assert_nonnull (uid);
  const char *after = strstr (uid, "\r\n") + 2;
  return g_strdup_printf ("%.*s%s\r\n%s", (int) (after - master_ics), master_ics, rid_line, after);
}

static void
setup (Fixture *f, gconstpointer unused)
{
  current_fixture = f;
  f->directory = g_dir_make_tmp ("calendar-editor-XXXXXX", NULL);
  f->path = g_build_filename (f->directory, "conferences.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  f->calendars = gcal_test_calendar_model_new ();
  f->a = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  f->b = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  f->sources = g_list_store_new (E_TYPE_SOURCE);
  g_list_store_append (f->sources, gcal_calendar_get_source (f->a));
  g_list_store_append (f->sources, gcal_calendar_get_source (f->b));
  g_autoptr (GcalCalendarWriteBackend) backend = gcal_calendar_write_backend_new (G_LIST_MODEL (f->calendars));
  f->calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", backend, NULL);
  GListStore *model = G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager));
  g_list_store_append (model, f->a);
  g_list_store_append (model, f->b);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, provider);
  f->host_a = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "zoom", "host-a", "issuer", "host-a@example.net", "Host A", NULL);
  f->host_b = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "host-b", "issuer", "different-conference-email@example.org", "Host B", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, f->host_a, NULL));
  g_assert_true (gcal_conference_store_put_connection (f->store, f->host_b, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (f->host_a), TRUE, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:destination", gcal_conference_connection_get_uuid (f->host_b), TRUE, NULL));
  f->event = gcal_test_calendar_event_new (G_LIST_MODEL (f->calendars));
  f->section = g_object_ref_sink (g_object_new (GCAL_TYPE_CONFERENCE_SECTION, NULL));
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
}
static void announced_clear (void);
static gboolean save_conflicts;
static void
teardown (Fixture *f, gconstpointer unused)
{
  save_conflicts = FALSE;
  g_clear_object (&f->section);
  g_clear_object (&f->event);
  g_clear_object (&f->host_a);
  g_clear_object (&f->host_b);
  g_clear_object (&f->manager);
  g_clear_object (&f->calendar_manager);
  g_clear_object (&f->window_timeline);
  g_clear_object (&f->store);
  g_clear_object (&f->a);
  g_clear_object (&f->b);
  g_clear_object (&f->sources);
  g_clear_object (&f->calendars);
  gcal_test_calendar_transport_clear ();
  announced_clear ();
  g_unlink (f->path);
  g_rmdir (f->directory);
  g_free (f->path);
  g_free (f->directory);
}
static void
account_filter_and_switch (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_section_get_connections (f->section)), ==, 1);
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  gcal_conference_section_set_target_calendar (f->section, f->b);
  g_clear_pointer (&choice, gcal_conference_choice_free);
  choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
  g_assert_false (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_b), NULL));
  g_autoptr (GcalConferenceConnection) visible = g_list_model_get_item (gcal_conference_section_get_connections (f->section), 0);
  g_assert_cmpstr (gcal_conference_connection_get_email (visible), ==, "different-conference-email@example.org");
}
static void
defaults_only_apply_to_new_events (Fixture *f, gconstpointer unused)
{
  g_assert_true (gcal_conference_store_set_default (f->store, "source:source", gcal_conference_connection_get_uuid (f->host_a), NULL));
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
  GtkWidget *add = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (f->section), GCAL_TYPE_CONFERENCE_SECTION, "add_row"));
  g_assert_true (gtk_widget_get_visible (add));
  g_signal_emit_by_name (add, "activated");
  g_clear_pointer (&choice, gcal_conference_choice_free);
  choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpstr (choice->connection_uuid, ==, gcal_conference_connection_get_uuid (f->host_a));
  GtkWidget *remove = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (f->section), GCAL_TYPE_CONFERENCE_SECTION, "remove_row"));
  g_assert_true (gtk_widget_get_visible (remove));
  g_signal_emit_by_name (remove, "activated");
  g_clear_pointer (&choice, gcal_conference_choice_free);
  choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
  g_assert_true (gtk_widget_get_visible (add));
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  gcal_conference_section_load_event (f->section, f->manager, f->event, FALSE, TRUE);
  g_clear_pointer (&choice, gcal_conference_choice_free);
  choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_null (choice->connection_uuid);
}
static void
new_event_account_switch_applies_default (Fixture *f, gconstpointer unused)
{
  const char *uuid = gcal_conference_connection_get_uuid (f->host_b);
  g_assert_true (gcal_conference_store_set_default (f->store, "source:destination", uuid, NULL));
  GtkWidget *add = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (f->section), GCAL_TYPE_CONFERENCE_SECTION, "add_row"));
  g_signal_emit_by_name (add, "activated");
  gcal_conference_section_set_target_calendar (f->section, f->b);
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpstr (choice->connection_uuid, ==, uuid);
  /* A deliberate choice is retained when switching calendars within the same account. */
  g_assert_true (gcal_conference_section_select_connection (f->section, NULL, NULL));
  gcal_conference_section_set_target_calendar (f->section, f->b);
  g_clear_pointer (&choice, gcal_conference_choice_free);
  choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
}

static void
empty_unavailable_busy_and_live_assignment (Fixture *f, gconstpointer unused)
{
  gcal_conference_section_set_busy (f->section, TRUE);
  g_assert_false (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  gcal_conference_section_set_busy (f->section, FALSE);
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (f->host_a), FALSE, NULL));
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_section_get_connections (f->section)), ==, 0);
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (f->host_a), TRUE, NULL));
  g_autoptr (GcalConferenceProvider) unavailable = gcal_test_conference_provider_new (0);
  gcal_conference_manager_add_provider (f->manager, unavailable);
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_section_get_connections (f->section)), ==, 1);
  g_assert_false (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
}
static void
all_day_and_read_only_controls (Fixture *f, gconstpointer unused)
{
  gcal_event_set_all_day (f->event, TRUE);
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_section_validate (f->section, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  gcal_event_set_all_day (f->event, FALSE);
  g_assert_true (gcal_conference_section_validate (f->section, NULL));
  gcal_conference_section_load_event (f->section, f->manager, f->event, FALSE, FALSE);
  g_assert_false (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
}
/* #64: the group says up front that an all-day event cannot have a service,
 * and the sentence follows the schedule both ways. */
static void
all_day_service_hint (Fixture *f, gconstpointer unused)
{
  static const char *all_day_hint = "A video conference needs meeting times. Choose Time Slot and set the start and end.";
  static const char *save_hint = "Save this event to create the video conference and add its join link.";
  /* The group keeps its description in a label: no message reads back as "". */
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP (f->section);
  gcal_event_set_all_day (f->event, TRUE);
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, all_day_hint);
  gcal_event_set_all_day (f->event, FALSE);
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, save_hint);
  gcal_event_set_all_day (f->event, TRUE);
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, all_day_hint);
  /* With a service, a schedule change replaces an older message, such as a
   * refusal, with the hint that now applies. */
  gcal_conference_section_show_message (f->section, "Other message");
  gcal_event_set_all_day (f->event, FALSE);
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, save_hint);
  g_assert_true (gcal_conference_section_select_connection (f->section, NULL, NULL));
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, "");
  /* Without one, the schedule leaves any message alone. */
  gcal_conference_section_show_message (f->section, "Other message");
  gcal_event_set_all_day (f->event, TRUE);
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, "Other message");
  /* An existing event gets the all-day hint, and loses it with Time Slot. */
  gcal_conference_section_load_event (f->section, f->manager, f->event, FALSE, TRUE);
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, all_day_hint);
  gcal_event_set_all_day (f->event, FALSE);
  g_assert_cmpstr (adw_preferences_group_get_description (group), ==, "");
}
static void
late_permission_reply_cannot_change_another_event (Fixture *f, gconstpointer unused)
{
  g_autoptr (ECalComponent) component = e_cal_component_clone (gcal_event_get_component (f->event));
  ICalProperty *organizer = i_cal_property_new_organizer ("mailto:inviter@example.org");
  i_cal_component_add_property (e_cal_component_get_icalcomponent (component), organizer);
  g_object_unref (organizer);
  g_autoptr (GcalEvent) invited = gcal_event_new (f->a, component, NULL);
  gcal_conference_section_load_event (f->section, f->manager, invited, FALSE, TRUE);
  g_assert_false (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
  gcal_test_calendar_complete_identity ("someone-else@example.org");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (gcal_conference_section_select_connection (f->section, gcal_conference_connection_get_uuid (f->host_a), NULL));
}
static void
managed_move_requires_explicit_removal (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup ("requested-event@example.org");
  op->recurrence_id = g_strdup ("");
  op->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->host_a), "host-a", "issuer", "owned-id", "https://zoom.us/j/123", NULL);
  g_assert_true (gcal_conference_event_apply (f->event, op->resource, NULL));
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  gcal_conference_section_load_event (f->section, f->manager, f->event, FALSE, TRUE);
  gcal_conference_section_set_target_calendar (f->section, f->b);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_section_validate (f->section, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_true (gcal_conference_section_select_connection (f->section, NULL, NULL));
  g_assert_true (gcal_conference_section_validate (f->section, NULL));
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
}

static void
scroll_editor_to_bottom (GtkWidget *widget)
{
  if (GTK_IS_SCROLLED_WINDOW (widget))
    {
      GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (widget));
      gtk_adjustment_set_value (adjustment, gtk_adjustment_get_upper (adjustment) - gtk_adjustment_get_page_size (adjustment));
    }
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    scroll_editor_to_bottom (child);
}
static void
capture_editor (GtkWidget *window)
{
  const char *path = g_getenv ("GCAL_EDITOR_SCREENSHOT");
  if (!path)
    return;
  gint64 deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND / 4;
  while (g_get_monotonic_time () < deadline)
    g_main_context_iteration (NULL, FALSE);
  scroll_editor_to_bottom (window);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_autoptr (GdkPaintable) paintable = gtk_widget_paintable_new (window);
  GtkSnapshot *snapshot = gtk_snapshot_new ();
  gdk_paintable_snapshot (paintable, snapshot, gtk_widget_get_width (window), gtk_widget_get_height (window));
  g_autoptr (GskRenderNode) node = gtk_snapshot_free_to_node (snapshot);
  g_assert_nonnull (node);
  GskRenderer *renderer = gtk_native_get_renderer (GTK_NATIVE (window));
  g_autoptr (GdkTexture) texture = gsk_renderer_render_texture (renderer, node, NULL);
  g_assert_true (gdk_texture_save_to_png (texture, path));
}

static void
dialog_waits_for_confirmed_save (Fixture *f, gconstpointer data)
{
  gboolean success = GPOINTER_TO_INT (data);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  g_assert_true (gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL));
  g_assert_true (gcal_event_editor_dialog_is_saving (dialog));
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  g_assert_cmpuint (f->default_sets, ==, 0);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  gcal_test_calendar_complete_create (success ? "actual-editor-event@example.org" : NULL);
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  if (success)
    {
      g_assert_null (gcal_event_editor_dialog_get_event (dialog));
      g_assert_cmpuint (f->default_sets, ==, 1);
    }
  else
    {
      g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
      g_assert_cmpuint (f->default_sets, ==, 0);
      capture_editor (GTK_WIDGET (window));
      adw_dialog_force_close (ADW_DIALOG (dialog));
    }
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #64: a save that did not happen says so in the banner under the header
 * bar, outside the scrolled page, where it is always in view. The section
 * messages stay where they were, far down that page. */
static AdwBanner *
save_banner (GcalEventEditorDialog *dialog)
{
  return ADW_BANNER (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "save_banner"));
}
/* #66: what the editor last announced to assistive technologies. */
static struct
{
  guint count;
  GtkAccessible *accessible;
  char *message;
  GtkAccessibleAnnouncementPriority priority;
} announced;
/* #77: the next save finishes refused as changed elsewhere, as a first
 * attempt's CONFLICT from a calendar service reaches the editor. */
GcalConferenceOperation *__real_gcal_event_save_finish (GAsyncResult *, gboolean *, GError **);
GcalConferenceOperation *__wrap_gcal_event_save_finish (GAsyncResult *, gboolean *, GError **);
GcalConferenceOperation *
__wrap_gcal_event_save_finish (GAsyncResult *result, gboolean *committed, GError **error)
{
  GcalConferenceOperation *operation = __real_gcal_event_save_finish (result, committed, error);
  if (!save_conflicts)
    return operation;
  save_conflicts = FALSE;
  g_clear_object (&operation);
  g_clear_error (error);
  if (committed)
    *committed = FALSE;
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "The calendar event changed or its ownership cannot be verified");
  return NULL;
}
void __real_gtk_accessible_announce (GtkAccessible *accessible, const char *message, GtkAccessibleAnnouncementPriority priority);
void __wrap_gtk_accessible_announce (GtkAccessible *accessible, const char *message, GtkAccessibleAnnouncementPriority priority);
void
__wrap_gtk_accessible_announce (GtkAccessible *accessible, const char *message, GtkAccessibleAnnouncementPriority priority)
{
  announced.count++;
  announced.accessible = accessible;
  g_free (announced.message);
  announced.message = g_strdup (message);
  announced.priority = priority;
  __real_gtk_accessible_announce (accessible, message, priority);
}
static void
announced_clear (void)
{
  g_free (announced.message);
  memset (&announced, 0, sizeof announced);
}
/* #66: the revealed banner was the last thing announced, with its own text. */
static void
assert_banner_announced (AdwBanner *banner)
{
  g_assert_cmpuint (announced.count, >, 0);
  g_assert_true (announced.accessible == GTK_ACCESSIBLE (banner));
  g_assert_cmpstr (announced.message, ==, adw_banner_get_title (banner));
  g_assert_cmpint (announced.priority, ==, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
}
static void
assert_not_saved_banner (GcalEventEditorDialog *dialog, const char *reason)
{
  AdwBanner *banner = save_banner (dialog);
  g_assert_true (adw_banner_get_revealed (banner));
  g_assert_null (gtk_widget_get_ancestor (GTK_WIDGET (banner), GTK_TYPE_SCROLLED_WINDOW));
  g_assert_true (g_str_has_prefix (adw_banner_get_title (banner), "Not saved: "));
  /* #66: "Not saved" is said once, never again by the reason after it. */
  g_autofree char *rest = g_utf8_strdown (adw_banner_get_title (banner) + strlen ("Not saved: "), -1);
  g_assert_null (strstr (rest, "not saved"));
  g_assert_null (strstr (rest, "not be saved"));
  if (reason)
    {
      g_autofree char *expected = g_strdup_printf ("Not saved: %s", reason);
      g_assert_cmpstr (adw_banner_get_title (banner), ==, expected);
    }
  assert_banner_announced (banner);
}
/* #66: a reason that already says the event was not saved is shown as it is. */
static void
assert_stated_not_saved_banner (GcalEventEditorDialog *dialog, const char *reason)
{
  AdwBanner *banner = save_banner (dialog);
  g_assert_true (adw_banner_get_revealed (banner));
  g_assert_cmpstr (adw_banner_get_title (banner), ==, reason);
  assert_banner_announced (banner);
}
/* What New Event opens (gcal-window.c, on_window_new_event_cb): an untitled
 * all-day event in the default calendar. */
static GcalEvent *
new_event_from_header_button (Fixture *f)
{
  g_autoptr (GDateTime) day = g_date_time_new_utc (2030, 12, 5, 0, 0, 0);
  g_autoptr (GDateTime) next_day = g_date_time_add_days (day, 1);
  g_autoptr (ECalComponent) component = gcal_util_build_component_from_details ("", day, next_day);
  return gcal_event_new (f->a, component, NULL);
}

/* #59: a confirmed refusal whose check is known shows a fixed sentence for it;
 * any other refusal keeps the generic message. Never the provider's text, and
 * the edits stay in the editor. */
typedef struct
{
  GcalConferenceError code;
  GcalConferenceRefusal refusal;
  const char *expected;
} RefusalCase;
#define GENERIC_FAILURE "The event could not be saved. Check the calendar account and conference connection. Your changes are still here."
static const RefusalCase refusal_cases[] = {
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE,
    "Zoom could not be added in this event’s time zone. Choose another time zone, then save again. Your changes are still here." },
  { GCAL_CONFERENCE_ERROR_INELIGIBLE, GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC,
    "Zoom’s two-way calendar sync is on for this account. Turn it off in Zoom’s settings, then save again. Your changes are still here." },
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE,
    "Zoom’s scheduling component could not be loaded or used. Your changes are still here." },
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED, GENERIC_FAILURE },
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_NONE, GENERIC_FAILURE },
  { GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE, GENERIC_FAILURE },
  { GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE, "Sign in to this conference connection in Settings, then save again." },
  /* #59: each form of the module check keeps the check's one sentence. */
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING,
    "Zoom’s scheduling component could not be loaded or used. Your changes are still here." },
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE,
    "Zoom’s scheduling component could not be loaded or used. Your changes are still here." },
  { GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC,
    "Zoom’s scheduling component could not be loaded or used. Your changes are still here." },
};
static void
dialog_names_confirmed_refusal (Fixture *f, gconstpointer data)
{
  const RefusalCase *refused = data;
  const char *expected = refused->expected;
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_test_conference_provider_fail_create_once_with_refusal (provider, refused->code, refused->refusal);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GcalEventEditorSection *summary = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (summary);
  gcal_event_set_summary (edited, "Refused planning");
  GcalConferenceSection *section = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
  g_assert_true (gcal_conference_section_select_connection (section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  const char *message = adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section));
  g_assert_nonnull (expected);
  g_assert_cmpstr (message, ==, expected);
  g_assert_null (strstr (message, "Request rejected"));
  if (g_str_equal (expected, GENERIC_FAILURE))
    assert_stated_not_saved_banner (dialog, expected);
  else
    assert_not_saved_banner (dialog, expected);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  g_assert_cmpstr (gcal_event_get_summary (edited), ==, "Refused planning");
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #59: the conference journal's operations and ownership, read back from the
 * file as a separate reader would. The store keeps SQLite's rollback journal,
 * so each commit is in the file at once. */
static GPtrArray *
journaled_operations (Fixture *f)
{
  GPtrArray *operations = g_ptr_array_new_with_free_func (g_object_unref);
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload FROM operations ORDER BY rowid", -1, &stmt, NULL), ==, SQLITE_OK);
  while (sqlite3_step (stmt) == SQLITE_ROW)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT, (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
      g_assert_no_error (error);
      GcalConferenceOperation *operation = gcal_conference_operation_deserialize (value, &error);
      g_assert_no_error (error);
      g_ptr_array_add (operations, operation);
    }
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return operations;
}
static guint
ownership_rows (Fixture *f)
{
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT COUNT(*) FROM ownership", -1, &stmt, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  guint rows = (guint) sqlite3_column_int (stmt, 0);
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return rows;
}

/* #59: a refused full-editor Zoom save on a brand-new event, with a stub Zoom
 * adapter. It is a synthetic model, not a replay of the owner's save: their
 * exact steps, including the switch to a time slot, are not confirmed. It
 * takes one path that reaches Zoom: New Event opens an untitled all-day
 * event, which is switched to a time slot, named, given the Zoom host and
 * saved. The adapter refuses before any save request, with UNSUPPORTED and
 * the check behind it. The journal then holds the row shape DevOps read live:
 * one row, DONE, reason UNSUPPORTED, not committed, no remote update, a
 * create for the chosen host with no earlier copy, and no ownership or
 * pending work. Those fields are the same for every check (here a missing
 * scheduler module and the calendar sync setting): only the row's refusal
 * number, and the editor's sentence, tell them apart. Nothing reaches the
 * calendar, and the edits stay in the editor. */
typedef struct
{
  GcalConferenceRefusal refusal;
  const char *expected;
} SnapshotCase;
static const SnapshotCase snapshot_cases[] = {
  { GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING,
    "Zoom’s scheduling component could not be loaded or used. Your changes are still here." },
  { GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_POLICY,
    "Calendar could not read this Zoom account’s calendar sync setting. Your changes are still here." },
};
static void
new_event_zoom_refusal_snapshot (Fixture *f, gconstpointer data)
{
  const SnapshotCase *refused = data;
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_test_conference_provider_fail_create_once_with_refusal (provider, GCAL_CONFERENCE_ERROR_UNSUPPORTED, refused->refusal);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  /* What New Event opens (gcal-window.c, on_window_new_event_cb). */
  g_autoptr (GDateTime) day = g_date_time_new_utc (2030, 12, 5, 0, 0, 0);
  g_autoptr (GDateTime) next_day = g_date_time_add_days (day, 1);
  g_autoptr (ECalComponent) component = gcal_util_build_component_from_details ("", day, next_day);
  g_autoptr (GcalEvent) event = gcal_event_new (f->a, component, NULL);
  g_assert_true (gcal_event_get_all_day (event));
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  GtkWidget *summary = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (summary));
  GtkWidget *schedule = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "schedule_section"));
  AdwViewStack *kind = ADW_VIEW_STACK (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "schedule_type_stack"));
  adw_view_stack_set_visible_child_name (kind, "time-slot");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  /* An all-day event cannot have a meeting; Time Slot gives it one hour. */
  g_assert_false (gcal_event_get_all_day (edited));
  g_assert_cmpint (g_date_time_difference (gcal_event_get_date_end (edited), gcal_event_get_date_start (edited)), ==, G_TIME_SPAN_HOUR);
  GtkWidget *title = GTK_WIDGET (gtk_widget_get_template_child (summary, GCAL_TYPE_SUMMARY_SECTION, "summary_entry"));
  gtk_editable_set_text (GTK_EDITABLE (title), "Zoom snapshot");
  GcalConferenceSection *section = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
  g_assert_true (gcal_conference_section_select_connection (section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_assert_true (gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL));
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (provider), ==, 1);
  /* The row as a separate reader sees it in the file. */
  g_autoptr (GPtrArray) operations = journaled_operations (f);
  g_assert_cmpuint (operations->len, ==, 1);
  GcalConferenceOperation *op = g_ptr_array_index (operations, 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_false (op->calendar_committed);
  g_assert_false (op->remote_update_attempted);
  g_assert_cmpint (op->write_kind, ==, GCAL_CALENDAR_WRITE_CREATE);
  g_assert_cmpuint (op->choice_kind, ==, GCAL_CONFERENCE_CHOICE_CONNECTION);
  g_assert_cmpstr (op->connection_uuid, ==, gcal_conference_connection_get_uuid (f->host_a));
  g_assert_null (op->before_ics);
  g_assert_null (op->resource);
  /* Only this tells one check from another. */
  g_assert_cmpint (op->refusal, ==, refused->refusal);
  g_assert_cmpuint (ownership_rows (f), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  /* Nothing reaches the calendar. The editor stays open with the check's
   * sentence and the edits. */
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_cmpuint (f->default_sets, ==, 0);
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section)), ==, refused->expected);
  assert_not_saved_banner (dialog, refused->expected);
  g_assert_cmpstr (gcal_event_get_summary (edited), ==, "Zoom snapshot");
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_late_save_cannot_close_reopened_event (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  g_autoptr (GcalEvent) next = gcal_event_new_from_event (f->event);
  e_cal_component_set_uid (gcal_event_get_component (next), "different-event@example.org");
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), next, TRUE);
  gcal_test_calendar_complete_create ("late-confirmed@example.org");
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_cmpstr (e_cal_component_get_uid (gcal_event_get_component (gcal_event_editor_dialog_get_event (dialog))), ==, "different-event@example.org");
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_cmpuint (f->default_sets, ==, 0);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}
static void
dialog_recurrence_cancel_does_not_save (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTAMP:20261105T000000Z\r\n"
      "DTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=DAILY;COUNT=3\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) series = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), series, FALSE);
  /* Alter a genuine editor field through its bound section. */
  GObject *section = gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section");
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (section));
  gcal_event_set_summary (edited, "Changed series");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  g_assert_nonnull (recurrence_callback);
  GcalAskRecurrenceCallback callback = recurrence_callback;
  recurrence_callback = NULL;
  callback (recurrence_event, GCAL_RECURRENCE_MOD_NONE, recurrence_data);
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates, ==, 0);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #75: All Future Events from the first meeting of a series whose stored
 * master now has another organizer (changed elsewhere since it was opened)
 * is refused with the invitee check's own reason, forwarded as a series
 * error. The banner says "Not saved" once, and nothing is written. The
 * series starts on a Thursday its Tuesday rule does not produce, as an
 * imported series can: the split planner cannot model it, so the save takes
 * the first-meeting path to the stored master without first comparing the
 * opened meeting with it (that comparison would report a conflict). */
static void
dialog_series_organizer_changed_not_saved_once (Fixture *f, gconstpointer unused)
{
  const char *master_ics = "BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4;BYDAY=TU\r\nSUMMARY:Series\r\nORGANIZER:mailto:organizer@example.org\r\nATTENDEE;CN=Original;PARTSTAT=ACCEPTED:mailto:original@example.org\r\nEND:VEVENT\r\n";
  g_autofree char *series_ics = own_series (f, master_ics);
  g_autoptr (GString) stored = g_string_new (series_ics);
  g_assert_cmpuint (g_string_replace (stored, "ORGANIZER:mailto:organizer@example.org", "ORGANIZER:mailto:delegate@example.org", 1), ==, 1);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autofree char *occurrence_ics = first_occurrence_ics (series_ics, "RECURRENCE-ID:20261105T150000Z");
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (occurrence_ics);
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  if (gcal_test_calendar_transport.identity_task)
    {
      gcal_test_calendar_complete_identity ("organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  GcalAttendeesSection *section = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  g_assert_true (gcal_attendees_section_add_email (section, "guest@example.org", NULL));
  gcal_test_calendar_transport.scheduling_enabled = TRUE;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  g_assert_nonnull (gcal_test_calendar_transport.identity_task);
  gcal_test_calendar_complete_identity ("organizer@example.org");
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  complete_series_lookup (stored->str);
  while (gcal_event_editor_dialog_is_saving (dialog))
    {
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      g_main_context_iteration (NULL, TRUE);
    }
  assert_not_saved_banner (dialog, "Only the original organizer can change meeting participants. Your changes are still here.");
  g_assert_cmpuint (gcal_test_calendar_transport.updates + gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_series_preserves_raw_recurrence_and_invitees (Fixture *f, gconstpointer data)
{
  gboolean change_rule = GPOINTER_TO_INT (data);
  const char *master_ics = "BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=MONTHLY;COUNT=8;BYDAY=1TH\r\nEXRULE:FREQ=YEARLY;BYMONTH=12\r\nRDATE:20261112T150000Z\r\nEXDATE:20261203T150000Z\r\nSUMMARY:Series\r\nORGANIZER:mailto:organizer@example.org\r\nATTENDEE;CN=Original;PARTSTAT=ACCEPTED:mailto:original@example.org\r\nATTENDEE;CN=Master;PARTSTAT=TENTATIVE:mailto:master@example.org\r\nEND:VEVENT\r\n";
  /* The series owns a room, so All Future Events from its first meeting
   * takes the whole-series path instead of a native or split save. */
  g_autofree char *series_ics = own_series (f, master_ics);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  /* All Future Events from the first meeting is the whole series. */
  g_autofree char *occurrence_ics = first_occurrence_ics (series_ics, "RECURRENCE-ID:20261105T150000Z");
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (occurrence_ics);
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  if (gcal_test_calendar_transport.identity_task)
    {
      gcal_test_calendar_complete_identity ("organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  GcalAttendeesSection *section = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  g_assert_true (gcal_attendees_section_add_email (section, "guest@example.org", NULL));
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (section));
  if (change_rule)
    {
      /* The edit replaces the whole raw rule set. */
      ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (edited));
      const ICalPropertyKind kinds[] = { I_CAL_RRULE_PROPERTY, I_CAL_EXRULE_PROPERTY, I_CAL_RDATE_PROPERTY, I_CAL_EXDATE_PROPERTY };
      for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
        for (ICalProperty *p; (p = i_cal_component_get_first_property (ical, kinds[i])); g_object_unref (p))
          i_cal_component_remove_property (ical, p);
      i_cal_component_take_property (ical, i_cal_property_new_from_string ("RRULE:FREQ=MONTHLY;COUNT=9;BYDAY=2TH"));
      i_cal_component_take_property (ical, i_cal_property_new_from_string ("EXDATE:20261210T150000Z"));
    }
  gcal_test_calendar_transport.scheduling_enabled = TRUE;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  g_assert_nonnull (gcal_test_calendar_transport.identity_task);
  gcal_test_calendar_complete_identity ("organizer@example.org");
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  complete_series_lookup (series_ics);
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
  g_autoptr (GcalConferenceOperation) operation = g_list_model_get_item (pending, 0);
  const char *ics = operation->desired_ics;
  g_assert_nonnull (strstr (ics, change_rule ? "RRULE:FREQ=MONTHLY;COUNT=9;BYDAY=2TH" : "RRULE:FREQ=MONTHLY;COUNT=8;BYDAY=1TH"));
  g_assert_nonnull (strstr (ics, change_rule ? "EXDATE:20261210T150000Z" : "EXDATE:20261203T150000Z"));
  if (!change_rule)
    {
      g_assert_nonnull (strstr (ics, "EXRULE:FREQ=YEARLY;BYMONTH=12"));
      g_assert_nonnull (strstr (ics, "RDATE:20261112T150000Z"));
    }
  else
    {
      g_assert_null (strstr (ics, "EXRULE:"));
      g_assert_null (strstr (ics, "RDATE:"));
      g_assert_null (strstr (ics, "EXDATE:20261203T150000Z"));
    }
  g_assert_nonnull (strstr (ics, "mailto:guest@example.org"));
  g_assert_nonnull (strstr (ics, "ATTENDEE;CN=Master;PARTSTAT=TENTATIVE:mailto:master@example.org"));
  g_assert_nonnull (strstr (ics, "ATTENDEE;CN=Original;PARTSTAT=ACCEPTED:mailto:original@example.org"));
  g_assert_null (strstr (ics, "RECURRENCE-ID"));
  while (!gcal_test_calendar_transport.updates)
    {
      /* A conference series re-verifies the organizer before inviting. */
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      if (gcal_test_calendar_transport.lookup_task)
        gcal_test_calendar_complete_lookup (operation->before_ics);
      g_main_context_iteration (NULL, TRUE);
    }
  gcal_test_calendar_complete_update (TRUE);
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static gboolean editor_offline;
gboolean __wrap_e_client_is_online (EClient *client);
gboolean __wrap_e_client_is_online (EClient *client) { return !editor_offline; }
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source);
/* Connected unless a test says otherwise (#49). */
static ESourceConnectionStatus editor_status = E_SOURCE_CONNECTION_STATUS_CONNECTED;
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source) { return editor_status; }
/* A refresh asked with a callback (an online-only write waiting for a
 * connection, #49), held for the test to answer. */
static GTask *editor_refresh;
static guint editor_refreshes;
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  editor_refreshes++;
  if (!callback)
    return;
  g_assert_null (editor_refresh);
  editor_refresh = g_task_new (client, cancel, callback, data);
}
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error);
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

static void
on_dialog_closed (AdwDialog *dialog, gpointer data)
{
  *(gboolean *) data = TRUE;
}

static void
free_component_slist (GSList *components)
{
  g_slist_free_full (components, g_object_unref);
}

/* Answers the native split's read of the stored series with @ics. Not
 * gcal_test_calendar_complete_lookup (): that waits for the caller's task,
 * here the write, which waits for its update (test-conference-calendar-write.c
 * does the same). Other lookups are answered as usual. */
static void
answer_lookup (const char *ics)
{
  if (g_task_get_source_tag (gcal_test_calendar_transport.lookup_task) != e_cal_client_get_objects_for_uid)
    {
      gcal_test_calendar_complete_lookup (ics);
      return;
    }
  g_autoptr (GTask) read = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
  g_task_return_pointer (read, g_slist_prepend (NULL, e_cal_component_new_from_string (ics)), (GDestroyNotify) free_component_slist);
}

/* #49: All Future Events of a later meeting of a plain series on a CalDAV
 * calendar that reads disconnected (back from suspend) waits for EDS to
 * connect, showing Saving…, then saves and closes: no Save again. */
static void
dialog_plain_split_waits_for_reconnect (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *master_ics = "BEGIN:VEVENT\r\nUID:plain@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART;TZID=Europe/London:20261102T150000\r\n"
    "DTEND;TZID=Europe/London:20261102T160000\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n";
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->a), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  gcal_calendar_write_backend_set_reconnect_bounds (gcal_manager_get_write_backend (f->calendar_manager), 10000, 8000);
  editor_status = E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  editor_refreshes = 0;
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  g_settings_set_value (gcal_context_get_settings (gcal_application_get_context (application)),
                        "weather-settings", g_variant_new ("(bbsmv)", FALSE, TRUE, "", NULL));
  g_autoptr (GDateTime) today = g_date_time_new_now_local ();
  /* A real Calendar window, without registering a GtkApplicationWindow before
   * the test application's startup. The dialog uses it as root or parent. */
  GtkWindow *calendar_window = mode == 2 ? NULL : GTK_WINDOW (g_object_new (GCAL_TYPE_WINDOW, "active-date", today, NULL));
  GtkWindow *window = mode == 0 ? calendar_window : GTK_WINDOW (adw_window_new ());
  if (mode == 1) gtk_window_set_transient_for (window, calendar_window);
  if (calendar_window) gtk_window_present (calendar_window);
  gtk_window_present (window);
  g_clear_pointer (&toast_message, g_free); toast_window = NULL;
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nRECURRENCE-ID:20261116T150000Z\r\nDTSTART;TZID=Europe/London:20261116T150000\r\nDTEND;TZID=Europe/London:20261116T160000\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  plain_split_without_manager = TRUE;
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gboolean closed = FALSE;
  g_signal_connect (dialog, "closed", G_CALLBACK (on_dialog_closed), &closed);
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  if (gcal_test_calendar_transport.identity_task)
    {
      gcal_test_calendar_complete_identity ("organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  GcalAttendeesSection *attendees = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  GtkButton *done = GTK_BUTTON (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "done_button"));
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (attendees));
  gcal_event_set_summary (edited, "Future meetings");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  if (gcal_test_calendar_transport.identity_task)
    gcal_test_calendar_complete_identity ("organizer@example.org");
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  complete_series_lookup (master_ics);
  /* Waiting: EDS asked to connect, nothing sent, the dialog saving. */
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!editor_refresh && gcal_event_editor_dialog_is_saving (dialog) && g_get_monotonic_time () < deadline)
    {
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      if (gcal_test_calendar_transport.lookup_task)
        {
          GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
          g_autoptr (GcalConferenceOperation) op = g_list_model_get_n_items (pending) ? g_list_model_get_item (pending, 0) : NULL;
          gcal_test_calendar_complete_lookup (op ? op->before_ics : NULL);
        }
      if (gcal_test_calendar_transport.query_task)
        gcal_test_calendar_complete_query (NULL);
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_nonnull (editor_refresh);
  g_assert_true (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_cmpstr (gtk_button_get_label (done), ==, "Saving…");
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  /* EDS connects. */
  g_autoptr (GTask) refresh = g_steal_pointer (&editor_refresh);
  g_task_return_boolean (refresh, TRUE);
  while (g_main_context_iteration (NULL, FALSE)) ;
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpstr (gtk_button_get_label (done), ==, "Saving…");
  editor_status = E_SOURCE_CONNECTION_STATUS_CONNECTED;
  g_object_notify (G_OBJECT (gcal_calendar_get_source (f->a)), "connection-status");
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!gcal_test_calendar_transport.updates && g_get_monotonic_time () < deadline)
    {
      /* The split reads the stored series before it is sent. */
      if (gcal_test_calendar_transport.lookup_task)
        answer_lookup (master_ics);
      if (gcal_test_calendar_transport.query_task)
        gcal_test_calendar_complete_query (NULL);
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      g_main_context_iteration (NULL, FALSE);
    }
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  gcal_test_calendar_complete_update (TRUE);
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (gcal_event_editor_dialog_is_saving (dialog) && g_get_monotonic_time () < deadline)
    {
      if (gcal_test_calendar_transport.lookup_task)
        answer_lookup (master_ics);
      if (gcal_test_calendar_transport.query_task)
        gcal_test_calendar_complete_query (NULL);
      g_main_context_iteration (NULL, FALSE);
    }
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  while (g_main_context_iteration (NULL, FALSE)) ;
  const char *warning = "The series was split, but its future meetings are in UTC. They will move by an hour at the next clock change. Open the first of them and set its time zone.";
  if (mode == 2)
    {
      GObject *section = gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section");
      g_assert_false (closed);
      g_assert_null (toast_message);
      g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section)), ==, warning);
      /* A real account/connection-model refresh emits section::changed and
       * asks the dialog to validate again. The saved pre-split event must
       * never become a second Save target. */
      GListModel *connections = gcal_conference_section_get_connections (GCAL_CONFERENCE_SECTION (section));
      g_assert_true (G_IS_LIST_STORE (connections));
      g_list_store_append (G_LIST_STORE (connections), f->host_a);
      g_signal_emit_by_name (dialog, "validation-requested");
      while (g_main_context_iteration (NULL, FALSE)) ;
      g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section)), ==, warning);
      /* GTK reports that it found the installed action even when Save is
       * disabled. The stale event must not start a second save. */
      gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
      while (g_main_context_iteration (NULL, FALSE)) ;
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      g_assert_null (recurrence_callback);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      /* Loading a valid event resets that terminal saved state. */
      gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, FALSE);
      GtkWidget *editor_page = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "editor_page"));
      g_assert_true (gtk_widget_is_sensitive (editor_page));
      g_assert_true (gtk_widget_is_sensitive (GTK_WIDGET (done)));
      adw_dialog_force_close (ADW_DIALOG (dialog));
    }
  else
    {
      g_assert_true (closed);
      g_assert_true (GCAL_IS_WINDOW (toast_window));
      g_assert_true (toast_window == calendar_window);
      g_assert_cmpstr (toast_message, ==, warning);
    }
  g_assert_cmpuint (editor_refreshes, ==, 1);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  editor_status = E_SOURCE_CONNECTION_STATUS_CONNECTED;
  gtk_window_destroy (window);
  if (calendar_window && calendar_window != window) gtk_window_destroy (calendar_window);
  g_clear_pointer (&toast_message, g_free); toast_window = NULL;
  plain_split_without_manager = FALSE;
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #20, #22: All Future Events (or, @data GCAL_RECURRENCE_MOD_THIS_ONLY, Only
 * This Event) of a later meeting of a plain series on a CalDAV calendar that
 * cannot reach its server sends nothing: the dialog stays open with the edit
 * and says which change was not saved, and why. */
static void
dialog_plain_split_offline_not_saved (Fixture *f, gconstpointer data)
{
  GcalRecurrenceModType mod = data ? GPOINTER_TO_UINT (data) : GCAL_RECURRENCE_MOD_THIS_AND_FUTURE;
  const char *master_ics = "BEGIN:VEVENT\r\nUID:plain@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T150000Z\r\n"
    "DTEND:20261102T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n";
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->a), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  editor_offline = TRUE;
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nRECURRENCE-ID:20261116T150000Z\r\nDTSTART:20261116T150000Z\r\nDTEND:20261116T160000Z\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  if (gcal_test_calendar_transport.identity_task)
    {
      gcal_test_calendar_complete_identity ("organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  GcalConferenceSection *section = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
  GcalAttendeesSection *attendees = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (attendees));
  gcal_event_set_summary (edited, "Future meetings");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  if (gcal_test_calendar_transport.identity_task)
    gcal_test_calendar_complete_identity ("organizer@example.org");
  answer_recurrence (mod);
  if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
    complete_series_lookup (master_ics);
  while (gcal_event_editor_dialog_is_saving (dialog))
    {
      /* Sent at once, it would wait here for a reply. */
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      if (gcal_test_calendar_transport.lookup_task)
        {
          GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
          g_autoptr (GcalConferenceOperation) op = g_list_model_get_n_items (pending) ? g_list_model_get_item (pending, 0) : NULL;
          gcal_test_calendar_complete_lookup (op ? op->before_ics : NULL);
        }
      g_main_context_iteration (NULL, TRUE);
    }
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  const char *message = adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section));
  const char *scope = mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE ? "this and future meetings" : "this meeting";
  g_autofree char *expected = g_strdup_printf ("This change to %s was not saved: the calendar cannot reach its server right now. "
                                               "Your changes are still here. Save again once it is back online.", scope);
  g_assert_cmpstr (message, ==, expected);
  assert_stated_not_saved_banner (dialog, expected);
  g_assert_cmpstr (gcal_event_get_summary (edited), ==, "Future meetings");
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  editor_offline = FALSE;
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

void __wrap_gcal_window_show_toast (GtkWindow *window, const gchar *message);
void
__wrap_gcal_window_show_toast (GtkWindow *window, const gchar *message)
{
  g_assert_true (GTK_IS_WINDOW (window));
  if (g_str_has_prefix (message, "The series was split")) g_assert_true (GCAL_IS_WINDOW (window));
  toast_window = window;
  g_free (toast_message);
  toast_message = g_strdup (message);
}

/* #23: a drag of one meeting of a series on a CalDAV calendar that cannot
 * reach its server is not sent: the window's toast says why, and nothing
 * stays pending. Back online, the same drag is saved with no toast. */
static void
view_drag_offline_shows_toast (Fixture *f, gconstpointer data)
{
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->a), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  GtkWidget *view = gtk_label_new (NULL);
  /* Not shown: the toast only needs the view's window. */
  adw_window_set_content (ADW_WINDOW (window), view);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nRECURRENCE-ID:20261116T150000Z\r\nDTSTART:20261116T150000Z\r\nDTEND:20261116T160000Z\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEvent) moved = gcal_event_new_from_event (occurrence);
  g_autoptr (GDateTime) start = g_date_time_new_utc (2026, 11, 16, 18, 0, 0), end = g_date_time_new_utc (2026, 11, 16, 19, 0, 0);
  gcal_event_set_date_start (moved, start); gcal_event_set_date_end (moved, end);
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  g_clear_pointer (&toast_message, g_free);
  editor_offline = TRUE;
  gcal_view_move_event (view, occurrence, moved, GCAL_RECURRENCE_MOD_THIS_ONLY);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!toast_message && g_get_monotonic_time () < deadline)
    {
      /* Sent at once, it would wait here for a reply. */
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      if (gcal_test_calendar_transport.lookup_task)
        {
          g_autoptr (GcalConferenceOperation) op = g_list_model_get_n_items (pending) ? g_list_model_get_item (pending, 0) : NULL;
          gcal_test_calendar_complete_lookup (op ? op->before_ics : NULL);
        }
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpstr (toast_message, ==, "This meeting was not moved: the calendar cannot reach its server right now. Try again once it is back online.");
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 0);
  g_clear_pointer (&toast_message, g_free);
  editor_offline = FALSE;
  gcal_view_move_event (view, occurrence, moved, GCAL_RECURRENCE_MOD_THIS_ONLY);
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!gcal_test_calendar_transport.updates && g_get_monotonic_time () < deadline)
    {
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      if (gcal_test_calendar_transport.lookup_task)
        {
          g_autoptr (GcalConferenceOperation) op = g_list_model_get_n_items (pending) ? g_list_model_get_item (pending, 0) : NULL;
          gcal_test_calendar_complete_lookup (op ? op->before_ics : NULL);
        }
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  gcal_test_calendar_complete_update (TRUE);
  deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (g_list_model_get_n_items (pending) && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 0);
  while (g_main_context_iteration (NULL, FALSE)) ;
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  g_assert_null (toast_message);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_calendar_selection_refreshes_conferences (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GObject *picker = gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "calendar_combo_row");
  GObject *section = gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section");
  GListModel *calendars = adw_combo_row_get_model (ADW_COMBO_ROW (picker));
  for (guint i = 0; i < g_list_model_get_n_items (calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (calendars, i);
      if (calendar == f->b)
        adw_combo_row_set_selected (ADW_COMBO_ROW (picker), i);
    }
  g_assert_true (gcal_calendar_combo_row_get_calendar (GCAL_CALENDAR_COMBO_ROW (picker)) == f->b);
  g_assert_true (gcal_conference_section_select_connection (GCAL_CONFERENCE_SECTION (section), gcal_conference_connection_get_uuid (f->host_b), NULL));
  g_assert_false (gcal_conference_section_select_connection (GCAL_CONFERENCE_SECTION (section), gcal_conference_connection_get_uuid (f->host_a), NULL));
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
assert_picker_has_account (GtkWidget *widget, const char *account, gboolean *found)
{
  if (GTK_IS_LABEL (widget) && g_strcmp0 (gtk_label_get_text (GTK_LABEL (widget)), account) == 0)
    *found = TRUE;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    assert_picker_has_account (child, account, found);
}

static void
calendar_picker_distinguishes_accounts (Fixture *f, gconstpointer unused)
{
  const char *names[] = { "Account Alpha", "Account Beta" };
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (ESource) root = e_source_new_with_uid (names[i], NULL, NULL);
      e_source_set_display_name (root, names[i]);
      e_source_get_extension (root, E_SOURCE_EXTENSION_COLLECTION);
      g_list_store_append (f->sources, root);
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      e_source_set_parent (gcal_calendar_get_source (calendar), names[i]);
      e_source_set_display_name (gcal_calendar_get_source (calendar), "Calendar");
    }
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GtkWidget *picker = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "calendar_combo_row"));
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      gcal_calendar_combo_row_set_calendar (GCAL_CALENDAR_COMBO_ROW (picker), calendar);
      while (g_main_context_iteration (NULL, FALSE))
        ;
      gboolean found = FALSE;
      assert_picker_has_account (picker, names[i], &found);
      g_assert_true (found);
    }
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
saved_conference_has_join_preview (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  const char *uri = "https://zoom.us/j/123456789?pwd=fixture&omn=fixture";
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->host_a), "host-a", "issuer", "123456789", uri, NULL);
  gcal_event_set_description (f->event, "Agenda");
  g_assert_true (gcal_conference_event_apply (f->event, resource, NULL));
  g_autoptr (GcalEventPopover) preview = GCAL_EVENT_POPOVER (g_object_ref_sink (gcal_event_popover_new (f->event)));
  GtkWidget *meetings = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (preview), GCAL_TYPE_EVENT_POPOVER, "meetings_box"));
  g_assert_true (gtk_widget_get_visible (meetings));
  GtkWidget *list = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (preview), GCAL_TYPE_EVENT_POPOVER, "meetings_listbox"));
  GtkWidget *meeting = gtk_widget_get_first_child (list);
  g_assert_nonnull (meeting);
  g_autofree char *actual = NULL;
  g_object_get (meeting, "url", &actual, NULL);
  g_assert_cmpstr (actual, ==, uri);
  GtkLabel *description = GTK_LABEL (gtk_widget_get_template_child (GTK_WIDGET (preview), GCAL_TYPE_EVENT_POPOVER, "description_label"));
  g_assert_cmpstr (gtk_label_get_text (description), ==, "Agenda");
  g_autoptr (GcalEventWidget) tile = GCAL_EVENT_WIDGET (g_object_ref_sink (gcal_event_widget_new (f->event)));
  /* The tooltip is built on hover; the join preview is the conference icon. */
  g_assert_true (gtk_widget_get_has_tooltip (GTK_WIDGET (tile)));
  g_assert_null (gtk_widget_get_tooltip_markup (GTK_WIDGET (tile)));
  GtkWidget *icon = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (tile), GCAL_TYPE_EVENT_WIDGET, "conference_icon_vertical"));
  g_assert_true (gtk_widget_get_visible (icon));
  g_assert_cmpstr (gtk_widget_get_tooltip_text (icon), ==, "Zoom");
  g_clear_object (&tile);
  g_clear_object (&preview);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
new_event_can_compose_invitation (Fixture *f, gconstpointer data)
{
  int mode = GPOINTER_TO_INT (data);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GcalAttendeesSection *section = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  g_assert_true (gtk_widget_get_visible (GTK_WIDGET (section)));
  g_assert_true (gcal_attendees_section_add_email (section, "guest@example.org", NULL));
  g_assert_cmpuint (g_list_model_get_n_items (gcal_event_get_attendees (gcal_event_editor_dialog_get_event (dialog))), ==, 0);
  gcal_test_calendar_transport.scheduling_enabled = mode != 0;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  if (mode == 0)
    {
      g_assert_null (gcal_test_calendar_transport.identity_task);
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      adw_dialog_force_close (ADW_DIALOG (dialog));
      gtk_window_destroy (window);
      while (pending_proxy_requests)
        g_main_context_iteration (NULL, TRUE);
      g_application_set_default (NULL);
      return;
    }
  g_assert_nonnull (gcal_test_calendar_transport.identity_task);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  if (mode == 2)
    adw_dialog_force_close (ADW_DIALOG (dialog));
  if (mode == 3)
    {
      GcalCalendarComboRow *picker = GCAL_CALENDAR_COMBO_ROW (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "calendar_combo_row"));
      gcal_calendar_combo_row_set_calendar (picker, f->b);
    }
  gcal_test_calendar_complete_identity ("organizer@example.org");
  if (mode == 2 || mode == 3)
    {
      while (g_main_context_iteration (NULL, FALSE))
        ;
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      adw_dialog_force_close (ADW_DIALOG (dialog));
      gtk_window_destroy (window);
      while (pending_proxy_requests)
        g_main_context_iteration (NULL, TRUE);
      g_application_set_default (NULL);
      return;
    }
  while (!gcal_test_calendar_transport.creates)
    g_main_context_iteration (NULL, TRUE);
  ICalComponent *actual = gcal_test_calendar_transport.created_component;
  ICalProperty *attendee = i_cal_component_get_first_property (actual, I_CAL_ATTENDEE_PROPERTY);
  g_assert_cmpstr (i_cal_property_get_attendee (attendee), ==, "mailto:guest@example.org");
  ICalProperty *organizer = i_cal_component_get_first_property (actual, I_CAL_ORGANIZER_PROPERTY);
  g_assert_cmpstr (i_cal_property_get_organizer (organizer), ==, "mailto:organizer@example.org");
  g_object_unref (attendee);
  g_object_unref (organizer);
  gcal_test_calendar_complete_create ("invitation@example.org");
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #77 M1: a one-off event refused as changed elsewhere is not called a
 * repeating one. */
static void
one_off_conflict_not_called_repeating (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_assert_false (gcal_event_has_recurrence (f->event));
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  save_conflicts = TRUE;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (gcal_event_editor_dialog_is_saving (dialog) && !gcal_test_calendar_transport.create_task)
    g_main_context_iteration (NULL, TRUE);
  if (gcal_test_calendar_transport.create_task)
    gcal_test_calendar_complete_create ("conflict@example.org");
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  g_assert_false (save_conflicts);
  assert_not_saved_banner (dialog, "This event was changed elsewhere. Close it and open it again to see the changes. Your changes are still here.");
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #66: saving again takes the last refusal down while the organizer
 * identity is looked up, rather than leaving it up as if the retry had
 * already failed. */
static void
retry_clears_not_saved_banner (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GcalAttendeesSection *section = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  g_assert_true (gcal_attendees_section_add_email (section, "guest@example.org", NULL));
  gcal_test_calendar_transport.scheduling_enabled = TRUE;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  gcal_test_calendar_complete_identity (NULL);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  assert_not_saved_banner (dialog, "The calendar’s organizer identity could not be verified. No invitation was sent.");
  guint announcements = announced.count;

  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  g_assert_nonnull (gcal_test_calendar_transport.identity_task);
  g_assert_true (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_false (adw_banner_get_revealed (save_banner (dialog)));
  /* Taking the banner down is not announced. */
  g_assert_cmpuint (announced.count, ==, announcements);

  gcal_test_calendar_complete_identity ("organizer@example.org");
  while (!gcal_test_calendar_transport.creates)
    g_main_context_iteration (NULL, TRUE);
  g_assert_false (adw_banner_get_revealed (save_banner (dialog)));
  gcal_test_calendar_complete_create ("retry@example.org");
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_existing_invitation_authorization (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean own = mode == 1 || mode == 5 || mode == 6;
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:invitation@example.org\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Meeting\r\nORGANIZER:mailto:%s@example.org\r\nATTENDEE;CN=Guest;PARTSTAT=ACCEPTED;RSVP=TRUE:mailto:guest@example.org\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER:-PT15M\r\nEND:VALARM\r\nEND:VEVENT\r\n", own ? "organizer" : "foreign");
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autoptr (GcalEvent) event = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, FALSE);
  g_assert_nonnull (gcal_test_calendar_transport.identity_task);
  gcal_test_calendar_complete_identity ("organizer@example.org");
  while (g_main_context_iteration (NULL, FALSE)) ;
  GcalEventEditorSection *section = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (section);
  if (mode == 2) gcal_event_remove_all_alarms (edited);
  else if (mode == 4)
    {
      GcalCalendarComboRow *picker = GCAL_CALENDAR_COMBO_ROW (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "calendar_combo_row"));
      gcal_calendar_combo_row_set_calendar (picker, f->b);
      if (gcal_test_calendar_transport.identity_task)
        {
          gcal_test_calendar_complete_identity ("organizer@example.org");
          while (g_main_context_iteration (NULL, FALSE)) ;
        }
    }
  else if (mode != 3) gcal_event_set_summary (edited, "Updated meeting");
  gcal_test_calendar_transport.scheduling_enabled = mode != 5;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  if (mode == 0 || mode == 1 || mode == 4 || mode == 6)
    {
      g_assert_nonnull (gcal_test_calendar_transport.identity_task);
      g_assert_cmpuint (gcal_test_calendar_transport.updates + gcal_test_calendar_transport.creates, ==, 0);
      if (mode == 6) gcal_test_calendar_transport.scheduling_enabled = FALSE;
      gcal_test_calendar_complete_identity ("organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  else g_assert_null (gcal_test_calendar_transport.identity_task);
  if (mode == 1 || mode == 2)
    {
      GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
      g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
      g_autoptr (GcalConferenceOperation) operation = g_list_model_get_item (pending, 0);
      g_assert_nonnull (strstr (operation->desired_ics, own ? "ORGANIZER:mailto:organizer@example.org" : "ORGANIZER:mailto:foreign@example.org"));
      g_assert_nonnull (strstr (operation->desired_ics, "ATTENDEE;CN=Guest;PARTSTAT=ACCEPTED;RSVP=TRUE:"));
      g_assert_nonnull (strstr (operation->desired_ics, "mailto:guest@example.org"));
      while (!gcal_test_calendar_transport.updates)
        {
          if (gcal_test_calendar_transport.lookup_task)
            gcal_test_calendar_complete_lookup (operation->before_ics);
          g_main_context_iteration (NULL, TRUE);
        }
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      gcal_test_calendar_complete_update (TRUE);
      while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
    }
  else
    {
      g_assert_null (gcal_test_calendar_transport.lookup_task);
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      g_assert_cmpuint (gcal_test_calendar_transport.updates + gcal_test_calendar_transport.creates, ==, 0);
      if (mode != 3) g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
      adw_dialog_force_close (ADW_DIALOG (dialog));
    }
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_recurrence_conversion_scope (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  gcal_conference_manager_add_provider (f->manager, provider);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:conversion@example.org\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Meeting\r\n%s%sEND:VEVENT\r\n", mode == 0 || mode >= 2 ? "RRULE:FREQ=DAILY;COUNT=3\r\n" : "", mode == 3 ? "RECURRENCE-ID:20261108T100000Z\r\n" : "");
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autoptr (GcalEvent) event = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, mode == 0);
  GcalEventEditorSection *section = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (section);
  if (mode == 1)
    {
      g_autoptr (GcalRecurrence) recurrence = gcal_recurrence_new ();
      recurrence->frequency = GCAL_RECURRENCE_DAILY;
      recurrence->limit_type = GCAL_RECURRENCE_COUNT;
      recurrence->limit.count = 3;
      gcal_event_set_recurrence (edited, recurrence);
    }
  else if (mode >= 2)
    {
      /* The schedule section removes both raw fields for "Does Not Repeat". */
      e_cal_component_set_rrules (gcal_event_get_component (edited), NULL);
      e_cal_component_set_recurid (gcal_event_get_component (edited), NULL);
      e_cal_component_abort_sequence (gcal_event_get_component (edited));
    }
  if (mode != 3)
    {
      GcalConferenceSection *conference = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
      g_assert_true (gcal_conference_section_select_connection (conference, gcal_conference_connection_get_uuid (f->host_a), NULL));
    }
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  g_assert_null (recurrence_callback);
  while (g_main_context_iteration (NULL, FALSE)) ;
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
  g_autoptr (GcalConferenceOperation) operation = g_list_model_get_item (pending, 0);
  g_assert_cmpint (operation->mod, ==, mode == 3 ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL);
  if (mode == 3) g_assert_nonnull (strstr (operation->desired_ics, "RECURRENCE-ID:20261108T100000Z"));
  while (!gcal_test_calendar_transport.updates && !gcal_test_calendar_transport.creates)
    {
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (operation->before_ics);
      g_main_context_iteration (NULL, TRUE);
    }
  if (mode == 0) gcal_test_calendar_complete_create ("conversion@example.org");
  else gcal_test_calendar_complete_update (TRUE);
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_series_date_shift (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean all_day = mode == 1;
  gboolean rejected = mode == 4 || mode == 5 || mode == 8 || mode == 11 || mode == 12;
  const char *rule = mode == 3 || mode == 7 || mode == 10 ? "RRULE:FREQ=WEEKLY;COUNT=4;BYDAY=SA\r\n" :
                     mode == 5 ? "RRULE:FREQ=MONTHLY;COUNT=4;BYDAY=4SA\r\n" :
                     mode == 8 ? "RRULE:FREQ=WEEKLY;COUNT=4;BYDAY=1SA\r\n" :
                     mode == 9 ? "RRULE:FREQ=WEEKLY;COUNT=4\r\n" :
                     mode == 11 ? "RRULE:FREQ=MONTHLY;COUNT=4\r\n" :
                     mode == 12 ? "RRULE:FREQ=YEARLY;COUNT=4\r\n" :
                     "RRULE:FREQ=DAILY;COUNT=4\r\n";
  const char *exceptions = mode == 4 || mode == 7 ? "EXDATE;TZID=America/New_York:20261107T230000\r\n" : "";
  g_autofree char *master_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:date-shift@example.org\r\nDTSTAMP:20261001T000000Z\r\n%s%s%sSUMMARY:Series\r\nEND:VEVENT\r\n", all_day ? "DTSTART;VALUE=DATE:20261024\r\nDTEND;VALUE=DATE:20261026\r\n" : "DTSTART;TZID=America/New_York:20261024T230000\r\nDTEND;TZID=America/New_York:20261025T001500\r\n", rule, exceptions);
  /* The series owns a room, so All Future Events from its first meeting
   * takes the whole-series path instead of a native or split save. */
  g_autofree char *series_ics = own_series (f, master_ics);
  /* All Future Events from the first meeting is the whole series. Like the
   * calendar's generated instances, a timed RECURRENCE-ID is in UTC. */
  g_autofree char *occurrence_ics = first_occurrence_ics (series_ics, all_day ? "RECURRENCE-ID;VALUE=DATE:20261024" : "RECURRENCE-ID:20261025T030000Z");
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (occurrence_ics);
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  GcalEventEditorSection *section = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (section);
  g_autoptr (GTimeZone) zone = g_time_zone_new_identifier (mode == 6 ? "Europe/Berlin" : "America/New_York");
  /* The same wall-clock edit as one week later: the first meeting moves to
   * Oct 25 (Oct 24 for the time-only mode 7). */
  g_autoptr (GDateTime) week_later_start = g_date_time_new (zone, 2026, mode == 7 ? 10 : 11, mode == 7 ? 31 : 1, all_day ? 0 : mode == 2 ? 22 : mode == 7 ? 23 : 3, all_day || mode == 2 ? 0 : 30, 0);
  g_autoptr (GDateTime) week_later_end = g_date_time_new (zone, 2026, 11, all_day ? 4 : mode == 2 ? 3 : 1, all_day ? 0 : mode == 2 ? 1 : mode == 7 ? 0 : 4, all_day || mode == 2 ? 0 : 45, 0);
  g_autoptr (GDateTime) start = g_date_time_add_days (week_later_start, -7);
  g_autoptr (GDateTime) end = g_date_time_add_days (week_later_end, -7);
  if (mode == 10)
    {
      ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (edited));
      ICalProperty *rrule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
      i_cal_component_remove_property (ical, rrule); g_object_unref (rrule);
      i_cal_component_take_property (ical, i_cal_property_new_from_string ("RRULE:FREQ=WEEKLY;COUNT=4;BYDAY=SU"));
    }
  gcal_event_set_date_start (edited, start);
  gcal_event_set_date_end (edited, end);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  complete_series_lookup (series_ics);
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  if (rejected)
    {
      g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
      AdwPreferencesGroup *conference = ADW_PREFERENCES_GROUP (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
      g_assert_true (gtk_widget_get_visible (GTK_WIDGET (conference)));
      g_assert_nonnull (strstr (adw_preferences_group_get_description (conference), "cannot be shifted safely"));
      adw_dialog_force_close (ADW_DIALOG (dialog));
    }
  else
    {
      g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
      g_autoptr (GcalConferenceOperation) operation = g_list_model_get_item (pending, 0);
      g_autoptr (ECalComponent) result = e_cal_component_new_from_string (operation->desired_ics);
      g_autoptr (GcalEvent) saved = gcal_event_new (f->a, result, NULL);
      GDateTime *actual_start = gcal_event_get_date_start (saved), *actual_end = gcal_event_get_date_end (saved);
      g_assert_cmpint (g_date_time_get_month (actual_start), ==, 10);
      g_assert_cmpint (g_date_time_get_day_of_month (actual_start), ==, mode == 7 ? 24 : 25);
      g_assert_cmpint (g_date_time_get_hour (actual_start), ==, all_day ? 0 : mode == 2 ? 22 : mode == 7 ? 23 : 3);
      g_assert_cmpint (g_date_time_get_minute (actual_start), ==, all_day || mode == 2 ? 0 : 30);
      g_assert_cmpint (g_date_time_get_day_of_month (actual_end), ==, all_day ? 28 : mode == 2 ? 27 : 25);
      g_assert_cmpint (g_date_time_get_hour (actual_end), ==, all_day ? 0 : mode == 2 ? 1 : mode == 7 ? 0 : 4);
      g_assert_cmpint (g_date_time_get_minute (actual_end), ==, all_day || mode == 2 ? 0 : 45);
      if (mode == 6)
        g_assert_cmpstr (g_time_zone_get_identifier (g_date_time_get_timezone (actual_start)), ==, "Europe/Berlin");
      if (mode == 3 || mode == 10) g_assert_nonnull (strstr (operation->desired_ics, "BYDAY=SU"));
      if (mode == 7) g_assert_nonnull (strstr (operation->desired_ics, exceptions));
      g_assert_null (strstr (operation->desired_ics, "RECURRENCE-ID"));
      while (!gcal_test_calendar_transport.updates)
        {
          if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (operation->before_ics);
          g_main_context_iteration (NULL, TRUE);
        }
      gcal_test_calendar_complete_update (TRUE);
      while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
    }
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_invalid_range_does_not_save (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GcalEventEditorSection *section = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (section);
  GDateTime *start = gcal_event_get_date_start (edited);
  g_autoptr (GDateTime) end = g_date_time_add_hours (start, GPOINTER_TO_INT (data));
  gcal_event_set_date_end (edited, end);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (g_main_context_iteration (NULL, FALSE)) ;
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates, ==, 0);
  g_assert_null (gcal_test_calendar_transport.identity_task);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  assert_not_saved_banner (dialog, NULL);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_keyboard_save_commits_focused_end_time (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  while (g_main_context_iteration (NULL, FALSE)) ;
  GtkWidget *schedule = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "schedule_section"));
  GtkWidget *chooser = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "end_date_time_chooser"));
  GtkWidget *entry = GTK_WIDGET (gtk_widget_get_template_child (chooser, GCAL_TYPE_DATE_TIME_CHOOSER, "time_row"));
  adw_dialog_set_focus (ADW_DIALOG (dialog), entry);
  gtk_widget_grab_focus (entry);
  gtk_editable_set_text (GTK_EDITABLE (entry), mode == 1 ? "invalid time" : mode == 2 ? "14:00" : "17:45");
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (schedule));
  g_assert_cmpint (g_date_time_get_hour (gcal_event_get_date_end (edited)), ==, 16);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (g_main_context_iteration (NULL, FALSE)) ;
  if (mode)
    {
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates, ==, 0);
      g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
      g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (entry)), ==, mode == 1 ? "invalid time" : "14:00");
      assert_not_saved_banner (dialog, NULL);
      if (mode == 1)
        {
          adw_dialog_force_close (ADW_DIALOG (dialog));
          gtk_window_destroy (window);
          while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
          g_application_set_default (NULL);
          return;
        }
      g_assert_cmpint (g_date_time_get_hour (gcal_event_get_date_end (edited)), ==, 14);
      adw_dialog_set_focus (ADW_DIALOG (dialog), entry);
      gtk_widget_grab_focus (entry);
      gtk_editable_set_text (GTK_EDITABLE (entry), "17:45");
      gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (i_cal_component_clone (gcal_test_calendar_transport.created_component));
  g_autoptr (GcalEvent) saved = gcal_event_new (f->a, component, NULL);
  g_assert_cmpint (g_date_time_get_hour (gcal_event_get_date_end (saved)), ==, 17);
  g_assert_cmpint (g_date_time_get_minute (gcal_event_get_date_end (saved)), ==, 45);
  gcal_test_calendar_complete_create ("focused-time@example.org");
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_series_week_boundaries (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *rule_text = mode >= 2 ? "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,SU;WKST=MO;UNTIL=20261123T090000Z" :
                          mode == 1 ? "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,SU;COUNT=8" :
                                      "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,SU;WKST=MO;COUNT=8";
  g_autofree char *master_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:week-boundary@example.org\r\nDTSTAMP:20261001T000000Z\r\nDTSTART:20261026T090000Z\r\nDTEND:20261026T100000Z\r\nRRULE:%s\r\nSUMMARY:Boundary\r\nEND:VEVENT\r\n", rule_text);
  /* The series owns a room, so All Future Events from its first meeting
   * takes the whole-series path instead of a native or split save. */
  g_autofree char *series_ics = own_series (f, master_ics);
  /* All Future Events from the first meeting is the whole series. */
  g_autofree char *occurrence_ics = first_occurrence_ics (series_ics, "RECURRENCE-ID:20261026T090000Z");
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (occurrence_ics);
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  GcalEventEditorSection *section = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (section);
  g_autoptr (GDateTime) start = g_date_time_new_utc (2026, 10, mode == 3 ? 26 : 27, mode == 3 ? 10 : 9, 0, 0), end = g_date_time_new_utc (2026, 10, mode == 3 ? 26 : 27, mode == 3 ? 11 : 10, 0, 0);
  gcal_event_set_date_start (edited, start); gcal_event_set_date_end (edited, end);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  complete_series_lookup (series_ics);
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
  g_autoptr (GcalConferenceOperation) operation = g_list_model_get_item (pending, 0);
  icalcomponent *saved = icalcomponent_new_from_string (operation->desired_ics);
  struct icalrecurrencetype before_rule = icalrecurrencetype_from_string (rule_text);
  struct icalrecurrencetype after_rule = icalproperty_get_rrule (icalcomponent_get_first_property (saved, ICAL_RRULE_PROPERTY));
  icalrecur_iterator *before = icalrecur_iterator_new (before_rule, icaltime_from_string ("20261026T090000Z"));
  icalrecur_iterator *after = icalrecur_iterator_new (after_rule, icalcomponent_get_dtstart (saved));
  guint count = 0;
  for (struct icaltimetype old = icalrecur_iterator_next (before); !icaltime_is_null_time (old); old = icalrecur_iterator_next (before))
    {
      icaltime_adjust (&old, mode == 3 ? 0 : 1, mode == 3 ? 1 : 0, 0, 0);
      /* End By is an inclusive fixed cutoff, not a requested occurrence count. */
      if (mode >= 2 && icaltime_compare (old, before_rule.until) > 0) break;
      struct icaltimetype actual = icalrecur_iterator_next (after);
      g_assert_false (icaltime_is_null_time (actual));
      g_assert_cmpint (icaltime_compare (actual, old), ==, 0);
      count++;
    }
  g_assert_true (icaltime_is_null_time (icalrecur_iterator_next (after)));
  g_assert_cmpuint (count, ==, mode >= 2 ? 4 : 8);
  if (mode >= 2) g_assert_cmpint (icaltime_compare (after_rule.until, before_rule.until), ==, 0);
  icalrecur_iterator_free (before); icalrecur_iterator_free (after); icalcomponent_free (saved);
  while (!gcal_test_calendar_transport.updates)
    {
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (operation->before_ics);
      g_main_context_iteration (NULL, TRUE);
    }
  gcal_test_calendar_complete_update (TRUE);
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* From the first meeting, Subsequent Events is the whole series. A conference
 * series must then be saved in place like All Events (same UID, same room),
 * never split into a new series. Mode 0 edits the title; mode 1 the time. */
static void
dialog_owned_series_future_from_first_is_all (Fixture *f, gconstpointer data)
{
  /* @data: 0, renamed; 1, rescheduled; 2, renamed on a CalDAV calendar that
   * cannot reach its server (#22). */
  gboolean reschedule = GPOINTER_TO_INT (data) == 1;
  gboolean offline = GPOINTER_TO_INT (data) == 2;
  const char *base = "BEGIN:VEVENT\r\nUID:first-series@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261115T150000Z\r\nDTEND:20261115T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=6\r\nSUMMARY:First series\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) master_component = e_cal_component_new_from_string (base);
  g_autoptr (GcalEvent) master = gcal_event_new (f->a, master_component, NULL);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->account_key = g_strdup ("source:source"); op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup ("first-series@example.org"); op->recurrence_id = g_strdup ("");
  op->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->host_a), "host-a", "issuer", "first-series-room", "https://zoom.us/j/777", NULL);
  g_assert_true (gcal_conference_event_apply (master, op->resource, NULL));
  op->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (master)));
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autofree char *master_ics = g_strdup (op->desired_ics);
  g_autoptr (ECalComponent) occurrence_component = e_cal_component_new_from_string (master_ics);
  i_cal_component_take_property (e_cal_component_get_icalcomponent (occurrence_component), i_cal_property_new_from_string ("RECURRENCE-ID:20261115T150000Z"));
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->a, occurrence_component, NULL);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), occurrence, FALSE);
  GcalEventEditorSection *section = GCAL_EVENT_EDITOR_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GcalEvent *edited = gcal_event_editor_section_get_event (section);
  if (reschedule)
    {
      g_autoptr (GDateTime) start = g_date_time_new_utc (2026, 11, 15, 17, 0, 0), end = g_date_time_new_utc (2026, 11, 15, 18, 0, 0);
      gcal_event_set_date_start (edited, start); gcal_event_set_date_end (edited, end);
    }
  else gcal_event_set_summary (edited, "Renamed first series");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  if (offline)
    {
      e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->a), E_SOURCE_EXTENSION_CALENDAR), "caldav");
      editor_offline = TRUE;
    }
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  if (offline)
    {
      /* All Future Events of the first meeting of a series with a room is the
       * whole series: not sent, the room and its record untouched. */
      while (gcal_event_editor_dialog_is_saving (dialog))
        {
          g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
          if (gcal_test_calendar_transport.lookup_task)
            {
              g_autoptr (GcalConferenceOperation) staged = g_list_model_get_n_items (pending) ? g_list_model_get_item (pending, 0) : NULL;
              gcal_test_calendar_complete_lookup (staged ? staged->before_ics : master_ics);
            }
          g_main_context_iteration (NULL, TRUE);
        }
      editor_offline = FALSE;
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
      g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 0);
      GcalConferenceSection *conference = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
      g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (conference)), ==,
                       "This change to all meetings in this series was not saved: the calendar cannot reach its server right now. "
                       "Your changes are still here. Save again once it is back online.");
      g_assert_cmpstr (gcal_event_get_summary (edited), ==, "Renamed first series");
      g_autoptr (GcalConferenceResource) kept = gcal_conference_store_lookup_owned (f->store, "source", "first-series@example.org", "", NULL, NULL);
      g_assert_nonnull (kept); g_assert_cmpstr (kept->remote_id, ==, "first-series-room");
      adw_dialog_force_close (ADW_DIALOG (dialog));
      gtk_window_destroy (window);
      while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
      g_application_set_default (NULL);
      return;
    }
  while (gcal_event_editor_dialog_is_saving (dialog) && !g_list_model_get_n_items (pending))
    {
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (master_ics);
      g_main_context_iteration (NULL, TRUE);
    }
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
  g_autoptr (GcalConferenceOperation) saving = g_list_model_get_item (pending, 0);
  g_assert_false (saving->split_series);
  g_assert_cmpint (saving->mod, ==, GCAL_RECURRENCE_MOD_ALL);
  g_assert_cmpstr (saving->event_uid, ==, "first-series@example.org");
  g_assert_null (strstr (saving->desired_ics, "RECURRENCE-ID"));
  g_assert_nonnull (strstr (saving->desired_ics, "https://zoom.us/j/777"));
  g_autoptr (ECalComponent) desired = e_cal_component_new_from_string (saving->desired_ics);
  g_autoptr (GcalEvent) saved = gcal_event_new (f->a, desired, NULL);
  if (reschedule) g_assert_cmpint (g_date_time_get_hour (gcal_event_get_date_start (saved)), ==, 17);
  else g_assert_cmpstr (gcal_event_get_summary (saved), ==, "Renamed first series");
  while (!gcal_test_calendar_transport.updates)
    {
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (saving->before_ics);
      g_main_context_iteration (NULL, TRUE);
    }
  gcal_test_calendar_complete_update (TRUE);
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "first-series@example.org", "", NULL, NULL);
  g_assert_nonnull (owned); g_assert_cmpstr (owned->remote_id, ==, "first-series-room");
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
dialog_all_day_invalid_end_survives_start_changes (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (ECalComponent) initial = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:invalid-date@example.org\r\nDTSTART;VALUE=DATE:20261105\r\nDTEND;VALUE=DATE:20261106\r\nSUMMARY:All day\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) event = gcal_event_new (f->a, initial, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, TRUE);
  while (g_main_context_iteration (NULL, FALSE)) ;
  GtkWidget *schedule = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "schedule_section"));
  GcalDateChooserRow *start_row = GCAL_DATE_CHOOSER_ROW (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "start_date_row"));
  GtkWidget *end_row = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "end_date_row"));
  adw_dialog_set_focus (ADW_DIALOG (dialog), end_row);
  gtk_widget_grab_focus (end_row);
  gtk_editable_set_text (GTK_EDITABLE (end_row), "invalid end date");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  for (guint day = 6; day <= 7; day++)
    {
      g_autoptr (GDateTime) date = g_date_time_new_utc (2026, 11, day, 0, 0, 0);
      gcal_date_chooser_row_set_date (start_row, date);
      while (g_main_context_iteration (NULL, FALSE)) ;
      g_assert_true (gtk_widget_has_css_class (end_row, "error"));
      g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (end_row)), ==, "invalid end date");
      gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
      g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
      g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates, ==, 0);
    }
  g_autoptr (GDateTime) end_date = g_date_time_new_utc (2026, 11, 10, 0, 0, 0);
  g_autofree char *text = g_date_time_format (end_date, "%x");
  adw_dialog_set_focus (ADW_DIALOG (dialog), end_row);
  gtk_widget_grab_focus (end_row);
  gtk_editable_set_text (GTK_EDITABLE (end_row), text);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (g_main_context_iteration (NULL, FALSE)) ;
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (i_cal_component_clone (gcal_test_calendar_transport.created_component));
  g_autoptr (GcalEvent) saved = gcal_event_new (f->a, component, NULL);
  g_assert_true (gcal_event_get_all_day (saved));
  g_assert_cmpint (g_date_time_get_day_of_month (gcal_event_get_date_start (saved)), ==, 7);
  g_assert_cmpint (g_date_time_get_day_of_month (gcal_event_get_date_end (saved)), ==, 11);
  gcal_test_calendar_complete_create ("valid-all-day@example.org");
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static void
assert_calendar_row_parents (GtkWidget *widget)
{
  if (GCAL_IS_CALENDAR_ROW (widget))
    g_assert_true (GTK_IS_LIST_BOX (gtk_widget_get_parent (widget)));
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    assert_calendar_row_parents (child);
}
static void
calendar_picker_uses_valid_row_parents (Fixture *f, gconstpointer unused)
{
  GtkWidget *window = adw_window_new ();
  GtkWidget *list = gtk_list_box_new ();
  GtkWidget *row = gcal_calendar_combo_row_new ();
  gtk_list_box_append (GTK_LIST_BOX (list), row);
  adw_window_set_content (ADW_WINDOW (window), list);
  adw_combo_row_set_model (ADW_COMBO_ROW (row), G_LIST_MODEL (f->calendars));
  gtk_window_present (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  assert_calendar_row_parents (row);
  gtk_window_destroy (GTK_WINDOW (window));
}

/* The editor's sections below @widget, how many of them name @dialog, and
 * the first of those. */
static guint
count_sections (GtkWidget *widget, GtkWidget *dialog, guint *linked, GtkWidget **first)
{
  guint n = GCAL_IS_EVENT_EDITOR_SECTION (widget);
  gboolean link = n && gcal_event_editor_section_get_dialog (GCAL_EVENT_EDITOR_SECTION (widget)) == dialog;
  if (link && !*first)
    *first = widget;
  *linked += link;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    n += count_sections (child, dialog, linked, first);
  return n;
}
/* #29 R13: the editor owns its sections, and they only point back at it. An
 * editor that is never shown is freed with its last reference, and with it
 * its sections. */
static void
unshown_editor_is_freed (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWidget *dialog = g_object_ref_sink (gcal_event_editor_dialog_new ());
  gpointer weak_dialog = dialog;
  g_object_add_weak_pointer (G_OBJECT (dialog), &weak_dialog);
  GtkWidget *page = GTK_WIDGET (gtk_widget_get_template_child (dialog, GCAL_TYPE_EVENT_EDITOR_DIALOG, "editor_page"));
  g_assert_nonnull (page);
  /* Its sections reach it while it lives (not every section is bound). */
  guint linked = 0;
  GtkWidget *first = NULL;
  guint sections = count_sections (page, dialog, &linked, &first);
  g_assert_cmpuint (sections, >, 0);
  g_assert_cmpuint (linked, >, 0);
  gpointer weak_section = first;
  g_object_add_weak_pointer (G_OBJECT (first), &weak_section);
  g_object_unref (dialog);
  g_assert_null (weak_dialog);
  g_assert_null (weak_section);
  /* Let the clock's logind request finish while the application lives:
   * freeing it cancels the request, whose warning then lands in whichever
   * test iterates the main loop next. */
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #64, from the #5 live run: after a refused Zoom save, the owner's next New
 * Event showed the refused event's title, calendar and service. The editor is
 * one shared dialog, so opening a new event must reset every part of it:
 * title, calendar, schedule, service and the not-saved banner. Variant 0
 * cancels the refused editor first; variant 1 opens the new event while the
 * refused one is still shown. */
static void
dialog_refused_save_then_new_event_is_clean (Fixture *f, gconstpointer data)
{
  gboolean cancel_first = GPOINTER_TO_INT (data) == 0;
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, provider);
  gcal_test_conference_provider_fail_create_once_with_refusal (provider, GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (GcalEvent) refused = new_event_from_header_button (f);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), refused, TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  GtkWidget *summary = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GtkWidget *title = GTK_WIDGET (gtk_widget_get_template_child (summary, GCAL_TYPE_SUMMARY_SECTION, "summary_entry"));
  GtkWidget *schedule = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "schedule_section"));
  AdwViewStack *kind = ADW_VIEW_STACK (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "schedule_type_stack"));
  GcalConferenceSection *section = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
  GtkWidget *add = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (section), GCAL_TYPE_CONFERENCE_SECTION, "add_row"));
  GtkWidget *service = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (section), GCAL_TYPE_CONFERENCE_SECTION, "connection_row"));
  GcalCalendarComboRow *calendar_row = GCAL_CALENDAR_COMBO_ROW (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "calendar_combo_row"));
  g_assert_false (adw_banner_get_revealed (save_banner (dialog)));
  /* The section message alone was far down a scrolled page. */
  g_assert_nonnull (gtk_widget_get_ancestor (GTK_WIDGET (section), GTK_TYPE_SCROLLED_WINDOW));

  adw_view_stack_set_visible_child_name (kind, "time-slot");
  gtk_editable_set_text (GTK_EDITABLE (title), "Old Zoom title");
  g_signal_emit_by_name (add, "activated");
  g_assert_true (gcal_conference_section_select_connection (section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_true (gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL));
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (provider), ==, 1);
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  assert_not_saved_banner (dialog, "Zoom’s scheduling component could not be loaded or used. Your changes are still here.");

  if (cancel_first)
    {
      GtkWidget *cancel = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "cancel_button"));
      gboolean closed = FALSE;
      g_signal_connect (dialog, "closed", G_CALLBACK (on_dialog_closed), &closed);
      g_signal_emit_by_name (cancel, "clicked");
      g_assert_null (gcal_event_editor_dialog_get_event (dialog));
      /* Let the close finish, as it does before anyone can click New Event. */
      gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
      while (!closed && g_get_monotonic_time () < deadline)
        g_main_context_iteration (NULL, FALSE);
      g_assert_true (closed);
      g_signal_handlers_disconnect_by_data (dialog, &closed);
    }

  /* The next New Event. */
  g_autoptr (GcalEvent) fresh = new_event_from_header_button (f);
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), fresh, TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  GcalEvent *edited = gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (summary));
  g_assert_nonnull (edited);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (title)), ==, "");
  const char *summary_text = gcal_event_get_summary (edited);
  g_assert_true (!summary_text || !*summary_text);
  g_assert_true (gcal_event_get_all_day (edited));
  g_assert_cmpstr (adw_view_stack_get_visible_child_name (kind), ==, "all-day");
  g_assert_true (gcal_calendar_combo_row_get_calendar (calendar_row) == f->a);
  g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (section);
  g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
  g_assert_null (choice->connection_uuid);
  g_assert_true (gtk_widget_get_visible (add));
  g_assert_false (gtk_widget_get_visible (service));
  const char *description = adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section));
  g_assert_true (!description || !*description);
  g_assert_false (adw_banner_get_revealed (save_banner (dialog)));
  /* Nothing else reached the provider or the calendar. */
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #64: New Event opens an all-day event. With a service chosen and the
 * schedule left on All Day, Save stops before anything is journaled. That
 * used to look like a Save button that did nothing. */
static void
dialog_all_day_service_is_not_saved_visibly (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, provider);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_set_default_size (window, 640, 900);
  gtk_window_present (window);
  g_autoptr (GcalEvent) event = new_event_from_header_button (f);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  GtkWidget *summary = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "summary_section"));
  GtkWidget *title = GTK_WIDGET (gtk_widget_get_template_child (summary, GCAL_TYPE_SUMMARY_SECTION, "summary_entry"));
  gtk_editable_set_text (GTK_EDITABLE (title), "Planning");
  GcalConferenceSection *section = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
  g_assert_true (gcal_conference_section_select_connection (section, gcal_conference_connection_get_uuid (f->host_a), NULL));
  g_assert_true (gcal_event_get_all_day (gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (summary))));
  /* Said when the service is chosen, before any Save. */
  g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section)), ==, "A video conference needs meeting times. Choose Time Slot and set the start and end.");
  g_assert_true (gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_nonnull (gcal_event_editor_dialog_get_event (dialog));
  assert_not_saved_banner (dialog, "Choose meeting start and end times before adding a video conference.");
  g_autoptr (GPtrArray) operations = journaled_operations (f);
  g_assert_cmpuint (operations->len, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (provider), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* #64: in the #5 live run every save used a service the owner says they did
 * not pick. Each row of the Service list must choose the connection it names. */
static void
service_row_chooses_named_connection (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceConnection) host_c = gcal_conference_connection_new ("3f1c3f52-6d55-4b8e-9d0b-2a8e6c1f7a10", "zoom", "host-c", "issuer", "host-c@example.net", "Another Host", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, host_c, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (host_c), TRUE, NULL));
  gcal_conference_section_load_event (f->section, f->manager, f->event, TRUE, TRUE);
  GtkWidget *add = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (f->section), GCAL_TYPE_CONFERENCE_SECTION, "add_row"));
  g_signal_emit_by_name (add, "activated");
  AdwComboRow *row = ADW_COMBO_ROW (gtk_widget_get_template_child (GTK_WIDGET (f->section), GCAL_TYPE_CONFERENCE_SECTION, "connection_row"));
  GListModel *labels = adw_combo_row_get_model (row);
  g_assert_cmpuint (g_list_model_get_n_items (labels), ==, 3);
  GcalConferenceConnection *hosts[] = { f->host_a, host_c };
  for (guint i = 1; i < 3; i++)
    {
      adw_combo_row_set_selected (row, i);
      g_autoptr (GtkStringObject) label = g_list_model_get_item (labels, i);
      g_autoptr (GcalConferenceChoice) choice = gcal_conference_section_dup_choice (f->section);
      g_assert_cmpint (choice->kind, ==, GCAL_CONFERENCE_CHOICE_CONNECTION);
      guint matches = 0;
      for (guint j = 0; j < G_N_ELEMENTS (hosts); j++)
        if (g_strcmp0 (choice->connection_uuid, gcal_conference_connection_get_uuid (hosts[j])) == 0)
          {
            g_assert_nonnull (strstr (gtk_string_object_get_string (label), gcal_conference_connection_get_name (hosts[j])));
            matches++;
          }
      g_assert_cmpuint (matches, ==, 1);
    }
  adw_combo_row_set_selected (row, 0);
  g_autoptr (GcalConferenceChoice) none = gcal_conference_section_dup_choice (f->section);
  g_assert_cmpint (none->kind, ==, GCAL_CONFERENCE_CHOICE_NONE);
}

static void
invitation_switch_calendar_after_failed_save_updates_organizer (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  if (gcal_test_calendar_transport.identity_task)
    {
      gcal_test_calendar_complete_identity ("first-organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  GcalAttendeesSection *section = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  g_assert_true (gcal_attendees_section_add_email (section, "guest@example.org", NULL));
  gcal_test_calendar_transport.scheduling_enabled = TRUE;

  /* First save attempt on calendar A fails during create after applying organizer A. */
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (!gcal_test_calendar_transport.create_task)
    {
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("first-organizer@example.org");
      g_main_context_iteration (NULL, TRUE);
    }
  gcal_test_calendar_complete_create (NULL);
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);

  /* Switch target calendar to B and save again without re-editing participants. */
  GcalCalendarComboRow *picker = GCAL_CALENDAR_COMBO_ROW (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "calendar_combo_row"));
  gcal_calendar_combo_row_set_calendar (picker, f->b);
  if (gcal_test_calendar_transport.identity_task)
    {
      gcal_test_calendar_complete_identity ("second-organizer@example.org");
      while (g_main_context_iteration (NULL, FALSE)) ;
    }
  guint creates_before = gcal_test_calendar_transport.creates;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  while (gcal_test_calendar_transport.creates == creates_before)
    {
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("second-organizer@example.org");
      g_main_context_iteration (NULL, TRUE);
    }

  /* ORGANIZER must now match calendar B's organizer identity, not stale A. */
  ICalComponent *actual = gcal_test_calendar_transport.created_component;
  ICalProperty *organizer = i_cal_component_get_first_property (actual, I_CAL_ORGANIZER_PROPERTY);
  g_assert_nonnull (organizer);
  g_assert_cmpstr (i_cal_property_get_organizer (organizer), ==, "mailto:second-organizer@example.org");
  g_object_unref (organizer);

  gcal_test_calendar_complete_create ("switched-invitation@example.org");
  while (gcal_event_editor_dialog_is_saving (dialog))
    g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

static GtkWidget *
find_button_by_icon (GtkWidget *root, const char *icon_name)
{
  if (GTK_IS_BUTTON (root) && g_strcmp0 (gtk_button_get_icon_name (GTK_BUTTON (root)), icon_name) == 0)
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child (root); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_button_by_icon (child, icon_name);
      if (found)
        return found;
    }
  return NULL;
}

static void
attendees_section_clears_error_on_new_event (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), f->event, TRUE);
  GcalAttendeesSection *section = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  GtkWidget *email_entry = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (section), GCAL_TYPE_ATTENDEES_SECTION, "email_entry"));
  g_assert_nonnull (email_entry);
  GtkWidget *add_button = find_button_by_icon (email_entry, "list-add-symbolic");
  g_assert_nonnull (add_button);

  /* Trigger an invalid-email error state. */
  gtk_editable_set_text (GTK_EDITABLE (email_entry), "not-an-email");
  g_signal_emit_by_name (add_button, "clicked");
  g_assert_true (gtk_widget_has_css_class (email_entry, "error"));

  /* Reopening the editor on another event must clear the error class and message. */
  g_autoptr (GcalEvent) second = new_event_from_header_button (f);
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), second, TRUE);
  g_assert_false (gtk_widget_has_css_class (email_entry, "error"));
  g_assert_cmpstr (adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section)),
                   ==, "Invitations are sent when you save the event.");

  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* The RRULE as libical renders it, for comparing an event's rule before and
 * after a load or a save. */
static gchar *
ical_rrule_value (ICalComponent *ical)
{
  ICalProperty *rrule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
  gchar *value = NULL;

  if (rrule)
    {
      value = i_cal_property_get_value_as_string (rrule);
      g_object_unref (rrule);
    }

  return value;
}

static gchar *
event_rrule_value (GcalEvent *event)
{
  return ical_rrule_value (e_cal_component_get_icalcomponent (gcal_event_get_component (event)));
}

/* Review focus 1: a recurrence the Repeat combo cannot express is shown as
 * GCAL_RECURRENCE_OTHER, with no end-repeat, occurrence-count or until row, so
 * opening it cannot rewrite the raw rule. Hourly repetition is valid iCalendar
 * outside the combo's Daily/Friday/Weekly/Monthly/Yearly choices, so it maps to
 * GCAL_RECURRENCE_OTHER. A positioned BYDAY rule (FREQ=MONTHLY;BYDAY=2TU,4TU)
 * still parses as Monthly in gcal_recurrence_parse_recurrence_rules() (mapping
 * it to OTHER is a follow-up), so keeps-count-and-until below checks that such
 * a rule survives opening and saving byte-identical. */
static void
schedule_section_custom_frequency_hides_limits (Fixture *f, gconstpointer unused)
{
  const char *ics = "BEGIN:VEVENT\r\nUID:custom-frequency@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T100000Z\r\nDTEND:20261102T110000Z\r\n"
    "RRULE:FREQ=HOURLY;INTERVAL=3;COUNT=18\r\nSUMMARY:Custom\r\nEND:VEVENT\r\n";
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autofree gchar *original_rule = ical_rrule_value (e_cal_component_get_icalcomponent (component));
  g_autoptr (GcalEvent) event = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, FALSE);

  GtkWidget *schedule = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "schedule_section"));
  GtkWidget *repeat = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "repeat_combo"));
  GtkWidget *duration = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "repeat_duration_combo"));
  GtkWidget *occurrences = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "number_of_occurrences_row"));
  GtkWidget *until = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "until_date_row"));

  g_assert_cmpuint (adw_combo_row_get_selected (ADW_COMBO_ROW (repeat)), ==, GCAL_RECURRENCE_OTHER);
  g_assert_cmpuint (g_list_model_get_n_items (adw_combo_row_get_model (ADW_COMBO_ROW (repeat))), ==, GCAL_RECURRENCE_OTHER + 1);
  g_assert_false (gtk_widget_get_visible (duration));
  g_assert_false (gtk_widget_get_visible (occurrences));
  g_assert_false (gtk_widget_get_visible (until));

  /* Opening the series does not rewrite its raw rule. */
  g_autofree gchar *loaded_rule = event_rrule_value (gcal_event_editor_dialog_get_event (dialog));
  g_assert_cmpstr (loaded_rule, ==, original_rule);

  adw_dialog_force_close (ADW_DIALOG (dialog));
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* Review focus 1 and 2: the until date and occurrence count of an existing
 * series, and a positioned BYDAY rule the Repeat combo shows as Monthly,
 * survive opening and saving it. Editing only the title must send the series
 * back with a byte-identical RRULE. */
static void
schedule_section_keeps_count_and_until (Fixture *f, gconstpointer unused)
{
  const char *rules[] = { "FREQ=WEEKLY;COUNT=5", "FREQ=WEEKLY;UNTIL=20261231T235959Z",
                          "FREQ=MONTHLY;BYDAY=2TU,4TU", "FREQ=MONTHLY;COUNT=6;BYDAY=2TU,4TU" };

  for (guint i = 0; i < G_N_ELEMENTS (rules); i++)
    {
      guint updates_before = gcal_test_calendar_transport.updates;
      guint creates_before = gcal_test_calendar_transport.creates;
      g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:keeps-limit@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
        "DTSTART:20261102T100000Z\r\nDTEND:20261102T110000Z\r\nRRULE:%s\r\nSUMMARY:Series\r\nEND:VEVENT\r\n", rules[i]);
      g_autoptr (GcalApplication) application = gcal_application_new ();
      g_application_set_default (G_APPLICATION (application));
      GtkWindow *window = GTK_WINDOW (adw_window_new ());
      gtk_window_present (window);
      g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
      g_autofree gchar *original_rule = ical_rrule_value (e_cal_component_get_icalcomponent (component));
      g_autoptr (GcalEvent) event = gcal_event_new (f->a, component, NULL);
      g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
      gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, FALSE);

      /* Opening the series does not rewrite its raw rule. */
      g_autofree gchar *loaded_rule = event_rrule_value (gcal_event_editor_dialog_get_event (dialog));
      g_assert_cmpstr (loaded_rule, ==, original_rule);

      /* A title-only edit forces a save; it must not touch the recurrence. */
      gcal_event_set_summary (gcal_event_editor_dialog_get_event (dialog), "Renamed series");
      g_assert_true (gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL));
      answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);

      gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
      while (gcal_test_calendar_transport.updates == updates_before &&
             gcal_test_calendar_transport.creates == creates_before &&
             g_get_monotonic_time () < deadline)
        {
          if (gcal_test_calendar_transport.identity_task)
            gcal_test_calendar_complete_identity ("organizer@example.org");
          if (gcal_test_calendar_transport.lookup_task)
            gcal_test_calendar_complete_lookup (ics);
          g_main_context_iteration (NULL, FALSE);
        }

      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, creates_before);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, updates_before + 1);
      g_autofree gchar *saved_rule = ical_rrule_value (gcal_test_calendar_transport.updated_component);
      g_assert_cmpstr (saved_rule, ==, original_rule);

      gcal_test_calendar_complete_update (TRUE);
      while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
      gtk_window_destroy (window);
      while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
      g_application_set_default (NULL);
    }
}

/* Save can run while the end-repeat date entry still has focus. A date typed
 * there has not reached the model yet; commit() must parse it instead of
 * letting refresh() overwrite the entry and saving the old UNTIL. */
static void
schedule_section_commits_until_without_focus_change (Fixture *f, gconstpointer unused)
{
  const char *ics = "BEGIN:VEVENT\r\nUID:typed-until@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T100000Z\r\nDTEND:20261102T110000Z\r\n"
    "RRULE:FREQ=WEEKLY;UNTIL=20261231T235959Z\r\nSUMMARY:Series\r\nEND:VEVENT\r\n";
  guint updates_before = gcal_test_calendar_transport.updates;
  guint creates_before = gcal_test_calendar_transport.creates;
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (window);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autoptr (GcalEvent) event = gcal_event_new (f->a, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (window), event, FALSE);
  while (g_main_context_iteration (NULL, FALSE)) ;

  GtkWidget *schedule = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "schedule_section"));
  GtkWidget *until = GTK_WIDGET (gtk_widget_get_template_child (schedule, GCAL_TYPE_SCHEDULE_SECTION, "until_date_row"));
  g_assert_true (gtk_widget_get_visible (until));

  /* Type a new end-repeat date, then Save without moving focus out of the
   * entry: the typed date must still reach the saved RRULE. */
  gtk_editable_set_text (GTK_EDITABLE (until), "01/15/2027");
  gcal_event_set_summary (gcal_event_editor_dialog_get_event (dialog), "Renamed series");
  g_assert_true (gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL));
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);

  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (gcal_test_calendar_transport.updates == updates_before &&
         gcal_test_calendar_transport.creates == creates_before &&
         g_get_monotonic_time () < deadline)
    {
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("organizer@example.org");
      if (gcal_test_calendar_transport.lookup_task)
        gcal_test_calendar_complete_lookup (ics);
      g_main_context_iteration (NULL, FALSE);
    }

  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, creates_before);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, updates_before + 1);
  g_autofree gchar *saved_rule = ical_rrule_value (gcal_test_calendar_transport.updated_component);
  g_assert_nonnull (saved_rule);
  g_assert_nonnull (strstr (saved_rule, "UNTIL=20270115"));
  g_assert_null (strstr (saved_rule, "20261231"));

  gcal_test_calendar_complete_update (TRUE);
  while (gcal_event_editor_dialog_is_saving (dialog)) g_main_context_iteration (NULL, TRUE);
  gtk_window_destroy (window);
  while (pending_proxy_requests) g_main_context_iteration (NULL, TRUE);
  g_application_set_default (NULL);
}

/* GTK asks a height-for-width label for its width at a height of 0 while a
 * dialog window is first allocated, and libadwaita owns that probe. It is a
 * layout question with no answer, not a failure of the editor, and which
 * subtest sees it depends on timing. gtk_test_init makes every warning fatal;
 * report this one and keep the rest fatal. */
static void
tolerate_layout_probe_handler (const gchar   *domain,
                               GLogLevelFlags level,
                               const gchar   *message,
                               gpointer       data)
{
  if ((level & G_LOG_LEVEL_WARNING) != 0 &&
      g_strcmp0 (domain, "Gtk") == 0 &&
      message != NULL &&
      strstr (message, "Trying to measure GtkLabel") != NULL &&
      strstr (message, "for width of 0") != NULL)
    {
      g_test_message ("Tolerated layout probe: %s", message);
      return;
    }

  g_log_default_handler (domain, level, message, data);

  if ((level & G_LOG_LEVEL_WARNING) != 0)
    abort ();
}

int
main (int argc, char **argv)
{
  GLogLevelFlags fatal;

  gtk_test_init (&argc, &argv, NULL);

  fatal = g_log_set_always_fatal (0);
  g_log_set_always_fatal (fatal & ~G_LOG_LEVEL_WARNING);
  g_log_set_default_handler (tolerate_layout_probe_handler, NULL);
  g_test_add ("/schedule-section/custom-frequency-hides-limits", Fixture, NULL, setup, schedule_section_custom_frequency_hides_limits, teardown);
  g_test_add ("/schedule-section/keeps-count-and-until", Fixture, NULL, setup, schedule_section_keeps_count_and_until, teardown);
  g_test_add ("/schedule-section/commits-until-without-focus-change", Fixture, NULL, setup, schedule_section_commits_until_without_focus_change, teardown);
  g_test_add ("/conference-editor/series-until-time-only-fixed-cutoff", Fixture, GUINT_TO_POINTER (3), setup, dialog_series_week_boundaries, teardown);
  g_test_add ("/conference-editor/owned-series-future-from-first-title-is-all", Fixture, GINT_TO_POINTER (FALSE), setup, dialog_owned_series_future_from_first_is_all, teardown);
  g_test_add ("/conference-editor/plain-split-offline-not-saved", Fixture, NULL, setup, dialog_plain_split_offline_not_saved, teardown);
  g_test_add ("/conference-editor/plain-split-waits-for-reconnect", Fixture, GUINT_TO_POINTER (0), setup, dialog_plain_split_waits_for_reconnect, teardown);
  g_test_add ("/conference-editor/plain-split-floating-window-warning", Fixture, GUINT_TO_POINTER (1), setup, dialog_plain_split_waits_for_reconnect, teardown);
  g_test_add ("/conference-editor/plain-split-no-window-inline-warning", Fixture, GUINT_TO_POINTER (2), setup, dialog_plain_split_waits_for_reconnect, teardown);
  g_test_add ("/conference-editor/view-drag-offline-toast", Fixture, NULL, setup, view_drag_offline_shows_toast, teardown);
  g_test_add ("/conference-editor/one-meeting-offline-not-saved", Fixture, GUINT_TO_POINTER (GCAL_RECURRENCE_MOD_THIS_ONLY), setup, dialog_plain_split_offline_not_saved, teardown);
  g_test_add ("/conference-editor/owned-series-future-from-first-time-is-all", Fixture, GINT_TO_POINTER (TRUE), setup, dialog_owned_series_future_from_first_is_all, teardown);
  g_test_add ("/conference-editor/owned-series-whole-offline-not-saved", Fixture, GINT_TO_POINTER (2), setup, dialog_owned_series_future_from_first_is_all, teardown);
  g_test_add ("/conference-editor/all-day-invalid-end-survives-start-changes", Fixture, NULL, setup, dialog_all_day_invalid_end_survives_start_changes, teardown);
  g_test_add ("/conference-editor/series-date-plain-monthly-rejected", Fixture, GUINT_TO_POINTER (11), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-plain-yearly-rejected", Fixture, GUINT_TO_POINTER (12), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-week-boundary-expansion", Fixture, GUINT_TO_POINTER (0), setup, dialog_series_week_boundaries, teardown);
  g_test_add ("/conference-editor/series-default-week-boundary-expansion", Fixture, GUINT_TO_POINTER (1), setup, dialog_series_week_boundaries, teardown);
  g_test_add ("/conference-editor/series-until-fixed-cutoff", Fixture, GUINT_TO_POINTER (2), setup, dialog_series_week_boundaries, teardown);
  g_test_add ("/conference-editor/keyboard-save-invalid-time-retained", Fixture, GUINT_TO_POINTER (1), setup, dialog_keyboard_save_commits_focused_end_time, teardown);
  g_test_add ("/conference-editor/keyboard-save-correct-invalid-model", Fixture, GUINT_TO_POINTER (2), setup, dialog_keyboard_save_commits_focused_end_time, teardown);
  g_test_add ("/conference-editor/keyboard-save-focused-end-time", Fixture, NULL, setup, dialog_keyboard_save_commits_focused_end_time, teardown);
  g_test_add ("/conference-editor/series-date-weekly-unconstrained", Fixture, GUINT_TO_POINTER (9), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-explicit-byday-not-shifted-twice", Fixture, GUINT_TO_POINTER (10), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/invalid-range-equal", Fixture, GINT_TO_POINTER (0), setup, dialog_invalid_range_does_not_save, teardown);
  g_test_add ("/conference-editor/invalid-range-before", Fixture, GINT_TO_POINTER (-1), setup, dialog_invalid_range_does_not_save, teardown);
  g_test_add ("/conference-editor/series-date-delta-dst", Fixture, GUINT_TO_POINTER (0), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-all-day-duration", Fixture, GUINT_TO_POINTER (1), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-multi-day-duration", Fixture, GUINT_TO_POINTER (2), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-weekly-byday", Fixture, GUINT_TO_POINTER (3), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-exceptions-rejected", Fixture, GUINT_TO_POINTER (4), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-monthly-constrained-rejected", Fixture, GUINT_TO_POINTER (5), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-edited-timezone", Fixture, GUINT_TO_POINTER (6), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-time-only-keeps-exceptions", Fixture, GUINT_TO_POINTER (7), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/series-date-ordinal-weekly-rejected", Fixture, GUINT_TO_POINTER (8), setup, dialog_series_date_shift, teardown);
  g_test_add ("/conference-editor/new-recurring-conference-scope", Fixture, GUINT_TO_POINTER (0), setup, dialog_recurrence_conversion_scope, teardown);
  g_test_add ("/conference-editor/oneoff-to-series-scope", Fixture, GUINT_TO_POINTER (1), setup, dialog_recurrence_conversion_scope, teardown);
  g_test_add ("/conference-editor/series-to-oneoff-scope", Fixture, GUINT_TO_POINTER (2), setup, dialog_recurrence_conversion_scope, teardown);
  g_test_add ("/conference-editor/detached-to-none-scope", Fixture, GUINT_TO_POINTER (3), setup, dialog_recurrence_conversion_scope, teardown);
  g_test_add ("/conference-editor/existing-invitation-foreign-title", Fixture, GUINT_TO_POINTER (0), setup, dialog_existing_invitation_authorization, teardown);
  g_test_add ("/conference-editor/existing-invitation-own-title", Fixture, GUINT_TO_POINTER (1), setup, dialog_existing_invitation_authorization, teardown);
  g_test_add ("/conference-editor/existing-invitation-local-alarm", Fixture, GUINT_TO_POINTER (2), setup, dialog_existing_invitation_authorization, teardown);
  g_test_add ("/conference-editor/existing-invitation-no-op", Fixture, GUINT_TO_POINTER (3), setup, dialog_existing_invitation_authorization, teardown);
  g_test_add ("/conference-editor/existing-invitation-foreign-move", Fixture, GUINT_TO_POINTER (4), setup, dialog_existing_invitation_authorization, teardown);
  g_test_add ("/conference-editor/existing-invitation-no-scheduling", Fixture, GUINT_TO_POINTER (5), setup, dialog_existing_invitation_authorization, teardown);
  g_test_add ("/conference-editor/existing-invitation-scheduling-recheck", Fixture, GUINT_TO_POINTER (6), setup, dialog_existing_invitation_authorization, teardown);
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-cursor-blink", FALSE, "gtk-enable-animations", FALSE, NULL);
  g_test_add ("/conference-editor/account-switch", Fixture, NULL, setup, account_filter_and_switch, teardown);
  g_test_add ("/conference-editor/defaults", Fixture, NULL, setup, defaults_only_apply_to_new_events, teardown);
  g_test_add ("/conference-editor/account-switch-default", Fixture, NULL, setup, new_event_account_switch_applies_default, teardown);
  g_test_add ("/conference-editor/availability-live-assignment", Fixture, NULL, setup, empty_unavailable_busy_and_live_assignment, teardown);
  g_test_add ("/conference-editor/all-day-readonly", Fixture, NULL, setup, all_day_and_read_only_controls, teardown);
  g_test_add ("/conference-editor/late-permission", Fixture, NULL, setup, late_permission_reply_cannot_change_another_event, teardown);
  g_test_add ("/conference-editor/managed-move", Fixture, NULL, setup, managed_move_requires_explicit_removal, teardown);
  g_test_add ("/conference-editor/dialog-confirmed-save", Fixture, GINT_TO_POINTER (TRUE), setup, dialog_waits_for_confirmed_save, teardown);
  g_test_add ("/conference-editor/dialog-save-failure", Fixture, GINT_TO_POINTER (FALSE), setup, dialog_waits_for_confirmed_save, teardown);
  g_test_add ("/conference-editor/refused-save-cancel-then-new-event-is-clean", Fixture, GINT_TO_POINTER (0), setup, dialog_refused_save_then_new_event_is_clean, teardown);
  g_test_add ("/conference-editor/refused-save-then-new-event-is-clean", Fixture, GINT_TO_POINTER (1), setup, dialog_refused_save_then_new_event_is_clean, teardown);
  g_test_add ("/conference-editor/all-day-service-hint", Fixture, NULL, setup, all_day_service_hint, teardown);
  g_test_add ("/conference-editor/all-day-service-not-saved-visibly", Fixture, NULL, setup, dialog_all_day_service_is_not_saved_visibly, teardown);
  g_test_add ("/conference-editor/service-row-chooses-named-connection", Fixture, NULL, setup, service_row_chooses_named_connection, teardown);
  g_test_add ("/conference-editor/refusal/timezone", Fixture, &refusal_cases[0], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/calendar-sync", Fixture, &refusal_cases[1], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/scheduler-module", Fixture, &refusal_cases[2], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/scheduler-module-missing", Fixture, &refusal_cases[7], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/scheduler-module-duplicate", Fixture, &refusal_cases[8], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/scheduler-module-classic", Fixture, &refusal_cases[9], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/unspecified", Fixture, &refusal_cases[3], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/none", Fixture, &refusal_cases[4], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/remote-failure", Fixture, &refusal_cases[5], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/refusal/auth-required", Fixture, &refusal_cases[6], setup, dialog_names_confirmed_refusal, teardown);
  g_test_add ("/conference-editor/new-event/zoom-refusal-snapshot/scheduler-module-missing", Fixture, &snapshot_cases[0], setup, new_event_zoom_refusal_snapshot, teardown);
  g_test_add ("/conference-editor/new-event/zoom-refusal-snapshot/calendar-policy", Fixture, &snapshot_cases[1], setup, new_event_zoom_refusal_snapshot, teardown);
  g_test_add ("/conference-editor/dialog-late-save", Fixture, NULL, setup, dialog_late_save_cannot_close_reopened_event, teardown);
  g_test_add ("/conference-editor/series-raw-recurrence-invitees", Fixture, NULL, setup, dialog_series_preserves_raw_recurrence_and_invitees, teardown);
  g_test_add ("/conference-editor/series-organizer-changed-not-saved-once", Fixture, NULL, setup, dialog_series_organizer_changed_not_saved_once, teardown);
  g_test_add ("/conference-editor/series-edited-raw-recurrence-invitees", Fixture, GINT_TO_POINTER (TRUE), setup, dialog_series_preserves_raw_recurrence_and_invitees, teardown);
  g_test_add ("/conference-editor/dialog-recurrence-cancel", Fixture, NULL, setup, dialog_recurrence_cancel_does_not_save, teardown);
  g_test_add ("/conference-editor/calendar-row-embedding", Fixture, NULL, setup, calendar_picker_uses_valid_row_parents, teardown);
  g_test_add ("/conference-editor/calendar-account-labels", Fixture, NULL, setup, calendar_picker_distinguishes_accounts, teardown);
  g_test_add ("/conference-editor/saved-conference-preview", Fixture, NULL, setup, saved_conference_has_join_preview, teardown);
  g_test_add ("/conference-editor/compose-invitation", Fixture, GINT_TO_POINTER (1), setup, new_event_can_compose_invitation, teardown);
  g_test_add ("/conference-editor/invitation-unsupported-calendar", Fixture, GINT_TO_POINTER (0), setup, new_event_can_compose_invitation, teardown);
  g_test_add ("/conference-editor/invitation-cancelled-identity", Fixture, GINT_TO_POINTER (2), setup, new_event_can_compose_invitation, teardown);
  g_test_add ("/conference-editor/invitation-stale-calendar", Fixture, GINT_TO_POINTER (3), setup, new_event_can_compose_invitation, teardown);
  g_test_add ("/conference-editor/retry-clears-not-saved-banner", Fixture, NULL, setup, retry_clears_not_saved_banner, teardown);
  g_test_add ("/conference-editor/one-off-conflict-not-called-repeating", Fixture, NULL, setup, one_off_conflict_not_called_repeating, teardown);
  g_test_add ("/conference-editor/dialog-calendar-selection", Fixture, NULL, setup, dialog_calendar_selection_refreshes_conferences, teardown);
  g_test_add ("/conference-editor/unshown-editor-is-freed", Fixture, NULL, setup, unshown_editor_is_freed, teardown);
  g_test_add ("/conference-editor/invitation-switch-calendar-updates-organizer", Fixture, NULL, setup, invitation_switch_calendar_after_failed_save_updates_organizer, teardown);
  g_test_add ("/conference-editor/attendees-section-clears-error-on-new-event", Fixture, NULL, setup, attendees_section_clears_error_on_new_event, teardown);
  return g_test_run ();
}
