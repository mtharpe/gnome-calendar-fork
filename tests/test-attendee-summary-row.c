/* test-attendee-summary-row.c
 *
 * The summary row owns its attendee store and the filtered model built on
 * it; finalize must release both.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>

#include "gcal-application.h"
#include "gcal-attendee-summary-row.h"
#include "gcal-event-attendee.h"

GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                      const char *name, const char *path, const char *interface,
                                      GCancellable *cancel, GError **error)
{
  return __real_g_dbus_proxy_new_for_bus_sync (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                               info, name, path, interface, cancel, error);
}

void __real_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_proxy_new_for_bus (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                 const char *name, const char *path, const char *interface,
                                 GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (bus == G_BUS_TYPE_SYSTEM)
    bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                   info, name, path, interface, cancel, callback, data);
}

/* Capture the models while the row is constructed; the weak pointers go NULL
 * as soon as the row releases its references. */
static gboolean capture_models;
static GListStore *captured_store;
static GtkFilterListModel *captured_model;

GListStore *__real_g_list_store_new (GType item_type);
GListStore *
__wrap_g_list_store_new (GType item_type)
{
  GListStore *store = __real_g_list_store_new (item_type);

  if (capture_models && item_type == GCAL_TYPE_EVENT_ATTENDEE)
    {
      captured_store = store;
      g_object_add_weak_pointer (G_OBJECT (store), (gpointer *) &captured_store);
    }

  return store;
}

GtkFilterListModel *__real_gtk_filter_list_model_new (GListModel *model, GtkFilter *filter);
GtkFilterListModel *
__wrap_gtk_filter_list_model_new (GListModel *model, GtkFilter *filter)
{
  GtkFilterListModel *filtered = __real_gtk_filter_list_model_new (model, filter);

  if (capture_models)
    {
      captured_model = filtered;
      g_object_add_weak_pointer (G_OBJECT (filtered), (gpointer *) &captured_model);
    }

  return filtered;
}

static void
row_releases_its_models (void)
{
  GtkWidget *window = gtk_window_new ();
  GtkWidget *list = gtk_list_box_new ();
  GtkWidget *row;

  capture_models = TRUE;
  row = g_object_new (GCAL_TYPE_ATTENDEE_SUMMARY_ROW, NULL);
  capture_models = FALSE;

  g_assert_nonnull (captured_store);
  g_assert_nonnull (captured_model);

  /* AdwActionRow subclasses may only be placed into a GtkListBox. */
  gtk_list_box_append (GTK_LIST_BOX (list), row);
  gtk_window_set_child (GTK_WINDOW (window), list);
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_null (captured_store);
  g_assert_null (captured_model);
}

static GcalEventAttendee *
new_attendee (const char *address)
{
  ECalComponentAttendee *raw = e_cal_component_attendee_new ();
  GcalEventAttendee *attendee;

  e_cal_component_attendee_set_value (raw, address);
  attendee = gcal_event_attendee_new (raw);
  e_cal_component_attendee_free (raw);
  return attendee;
}

/* #29 R11: the row holds each loaded attendee only through its own store, so
 * releasing the row and the caller's model frees the attendees, reloads
 * included. The row sits in a preferences group, a parent Adwaita accepts. */
static void
row_releases_loaded_attendees (void)
{
  GtkWidget *group = g_object_ref_sink (adw_preferences_group_new ());
  GtkWidget *row;
  GListStore *input = g_list_store_new (GCAL_TYPE_EVENT_ATTENDEE);
  GcalEventAttendee *first = new_attendee ("mailto:first@example.invalid");
  GcalEventAttendee *second = new_attendee ("mailto:second@example.invalid");

  capture_models = TRUE;
  row = g_object_new (GCAL_TYPE_ATTENDEE_SUMMARY_ROW, NULL);
  capture_models = FALSE;
  adw_preferences_group_add (ADW_PREFERENCES_GROUP (group), row);

  g_list_store_append (input, first);
  g_list_store_append (input, second);
  g_object_add_weak_pointer (G_OBJECT (first), (gpointer *) &first);
  g_object_add_weak_pointer (G_OBJECT (second), (gpointer *) &second);
  g_object_unref (first);
  g_object_unref (second);

  /* Loaded twice, as when invitation details are reopened. */
  g_object_set (row, "attendees", input, NULL);
  g_object_set (row, "attendees", input, NULL);
  g_object_unref (input);
  g_object_unref (group);
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_null (captured_store);
  g_assert_null (captured_model);
  g_assert_null (first);
  g_assert_null (second);
}

static void
on_row_notify (GObject    *object,
               GParamSpec *pspec,
               gpointer    user_data)
{
  guint *counts = user_data;

  if (g_strcmp0 (pspec->name, "attendees") == 0)
    counts[0]++;
  else if (g_strcmp0 (pspec->name, "num-accepted") == 0)
    counts[1]++;
}

static void
row_clears_subtitle_and_counts_on_null_attendees (void)
{
  GtkWidget *group = g_object_ref_sink (adw_preferences_group_new ());
  GtkWidget *row = g_object_new (GCAL_TYPE_ATTENDEE_SUMMARY_ROW, NULL);
  g_autoptr (GListStore) input = g_list_store_new (GCAL_TYPE_EVENT_ATTENDEE);
  ECalComponentAttendee *raw = e_cal_component_attendee_new ();
  g_autoptr (GcalEventAttendee) accepted = NULL;
  guint notify_counts[2] = { 0, 0 };
  guint num_accepted = 0;

  e_cal_component_attendee_set_value (raw, "mailto:accepted@example.invalid");
  e_cal_component_attendee_set_partstat (raw, I_CAL_PARTSTAT_ACCEPTED);
  accepted = gcal_event_attendee_new (raw);
  e_cal_component_attendee_free (raw);
  g_list_store_append (input, accepted);

  adw_preferences_group_add (ADW_PREFERENCES_GROUP (group), row);
  g_signal_connect (row, "notify", G_CALLBACK (on_row_notify), notify_counts);

  g_object_set (row, "attendees", input, NULL);
  g_object_get (row, "num-accepted", &num_accepted, NULL);
  g_assert_cmpuint (num_accepted, ==, 1);
  g_assert_nonnull (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)));
  g_assert_cmpstr (adw_action_row_get_subtitle (ADW_ACTION_ROW (row)), !=, "");
  /* PROP_ATTENDEES is writable-only; notify_summary_changed() must not notify it. */
  g_assert_cmpuint (notify_counts[0], ==, 0);
  g_assert_cmpuint (notify_counts[1], ==, 1);

  notify_counts[0] = 0;
  notify_counts[1] = 0;
  g_object_set (row, "attendees", NULL, NULL);
  g_object_get (row, "num-accepted", &num_accepted, NULL);
  g_assert_cmpuint (num_accepted, ==, 0);
  {
    const gchar *subtitle = adw_action_row_get_subtitle (ADW_ACTION_ROW (row));
    g_assert_true (!subtitle || !*subtitle);
  }
  g_assert_cmpuint (notify_counts[0], ==, 0);
  g_assert_cmpuint (notify_counts[1], ==, 1);

  g_object_unref (group);
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/attendee-summary-row/releases-models", row_releases_its_models);
  g_test_add_func ("/attendee-summary-row/releases-loaded-attendees", row_releases_loaded_attendees);
  g_test_add_func ("/attendee-summary-row/clears-on-null-attendees", row_clears_subtitle_and_counts_on_null_attendees);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
