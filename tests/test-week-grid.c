/* test-week-grid.c
 *
 * The week grid's flattened per-column children are produced when the layout
 * is built; a same-size reallocation must not walk the range trees again. The
 * current-time line goes in today's column, also in a week whose clocks went
 * forward.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>
#include <libecal/libecal.h>
#include <math.h>

#include "gcal-application.h"
#include "gcal-event.h"
#include "gcal-event-widget.h"
#include "gcal-range-tree.h"
#include "gcal-stub-calendar.h"
#include "gcal-utils.h"
#include "gcal-week-grid.h"

#define EVENT_ICS "BEGIN:VEVENT\nUID:week@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Team sync\nEND:VEVENT\n"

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

static guint range_tree_reads;

GPtrArray *__real_gcal_range_tree_get_all_data (GcalRangeTree *tree);
GPtrArray *
__wrap_gcal_range_tree_get_all_data (GcalRangeTree *tree)
{
  range_tree_reads++;
  return __real_gcal_range_tree_get_all_data (tree);
}

/* When set, the application code's "now" */
static GDateTime *fake_now;

GDateTime *__real_g_date_time_new_now_local (void);
GDateTime *
__wrap_g_date_time_new_now_local (void)
{
  if (fake_now)
    return g_date_time_ref (fake_now);

  return __real_g_date_time_new_now_local ();
}

/* When TRUE, weeks start on Sunday whatever the desktop setting says */
static gboolean sunday_week_start;

GDesktopWeekday __real_gcal_context_get_week_start_day (GcalContext *self);
GDesktopWeekday
__wrap_gcal_context_get_week_start_day (GcalContext *self)
{
  if (sunday_week_start)
    return G_DESKTOP_WEEKDAY_SUNDAY;

  return __real_gcal_context_get_week_start_day (self);
}

static GcalEvent *
make_event (void)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (EVENT_ICS);
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);

  g_assert_nonnull (component);
  g_assert_nonnull (calendar);
  return gcal_event_new (calendar, component, NULL);
}

static void
week_grid_reuses_layout_children (void)
{
  g_autoptr (GcalEvent) event = make_event ();
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GDateTime) date = g_date_time_new_utc (2026, 11, 16, 0, 0, 0);
  GtkWidget *window = gtk_window_new ();
  GtkWidget *grid = g_object_new (GCAL_TYPE_WEEK_GRID, NULL);

  g_list_store_append (model, event);
  gcal_week_grid_set_model (GCAL_WEEK_GRID (grid), G_LIST_MODEL (model));
  gcal_week_grid_set_date (GCAL_WEEK_GRID (grid), date);
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 2927);
  gtk_window_set_child (GTK_WINDOW (window), grid);
  gtk_window_present (GTK_WINDOW (window));
  gtk_test_widget_wait_for_draw (grid);

  range_tree_reads = 0;
  gtk_widget_queue_allocate (grid);
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_cmpuint (range_tree_reads, ==, 0);
  gtk_window_destroy (GTK_WINDOW (window));
}

/* In a Sunday-start week whose Sunday has 23 hours (New York, 14 March 2027),
 * the current-time line at 00:30 on Monday belongs in Monday's column. */
static void
week_grid_now_strip_after_spring_forward (void)
{
  g_autofree gchar *saved_tz = g_strdup (g_getenv ("TZ"));
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GDateTime) week_start = NULL;
  g_autoptr (GDateTime) sunday = NULL;
  g_autoptr (GDateTime) date = NULL;
  GtkWidget *now_strip = NULL;
  GtkWidget *window;
  GtkWidget *grid;
  graphene_rect_t bounds;
  gdouble column_width;

  g_setenv ("TZ", "America/New_York", TRUE);
  sunday_week_start = TRUE;

  sunday = g_date_time_new_local (2027, 3, 14, 0, 0, 0);
  date = g_date_time_new_local (2027, 3, 17, 12, 0, 0);
  fake_now = g_date_time_new_local (2027, 3, 15, 0, 30, 0);

  /* The clocks went forward on Sunday, and the shown week starts that day */
  g_assert_false (g_date_time_is_daylight_savings (sunday));
  g_assert_true (g_date_time_is_daylight_savings (fake_now));
  week_start = gcal_date_time_get_start_of_week (date);
  g_assert_cmpint (gcal_date_time_compare_date (week_start, sunday), ==, 0);

  window = gtk_window_new ();
  grid = g_object_new (GCAL_TYPE_WEEK_GRID, NULL);
  gcal_week_grid_set_model (GCAL_WEEK_GRID (grid), G_LIST_MODEL (model));
  gcal_week_grid_set_date (GCAL_WEEK_GRID (grid), date);
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 2927);
  gtk_window_set_child (GTK_WINDOW (window), grid);
  gtk_window_present (GTK_WINDOW (window));
  gtk_test_widget_wait_for_draw (grid);

  for (GtkWidget *child = gtk_widget_get_first_child (grid);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      if (gtk_widget_has_css_class (child, "now-strip"))
        now_strip = child;
    }

  g_assert_nonnull (now_strip);
  g_assert_true (gtk_widget_get_child_visible (now_strip));
  g_assert_true (gtk_widget_compute_bounds (now_strip, grid, &bounds));

  /* Monday is the second column of the week */
  column_width = gtk_widget_get_width (grid) / (gdouble) GCAL_N_WEEKDAYS;
  g_assert_cmpint ((gint) round (bounds.origin.x / column_width), ==, 1);

  gtk_window_destroy (GTK_WINDOW (window));
  g_clear_pointer (&fake_now, g_date_time_unref);
  sunday_week_start = FALSE;

  if (saved_tz)
    g_setenv ("TZ", saved_tz, TRUE);
  else
    g_unsetenv ("TZ");
}

static GcalEvent *
make_event_from_ics (const gchar *ics)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);

  g_assert_nonnull (component);
  g_assert_nonnull (calendar);
  return gcal_event_new (calendar, component, NULL);
}

static void
week_grid_non_local_timezone_event_allocates_in_local_column (void)
{
  g_autofree gchar *saved_tz = g_strdup (g_getenv ("TZ"));
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GDateTime) date = NULL;
  g_autoptr (GcalEvent) sunday_evening_utc_monday = NULL;
  GtkWidget *window;
  GtkWidget *grid;
  GtkWidget *event_widget = NULL;
  graphene_rect_t bounds;
  gdouble column_width;

  /* 2026-11-16 02:00 UTC is Sunday 2026-11-15 18:00 in America/Los_Angeles. */
  g_setenv ("TZ", "America/Los_Angeles", TRUE);
  sunday_week_start = TRUE;

  date = g_date_time_new_local (2026, 11, 18, 12, 0, 0);
  sunday_evening_utc_monday = make_event_from_ics (
    "BEGIN:VEVENT\nUID:tz-week@example\nDTSTAMP:20261101T000000Z\n"
    "DTSTART:20261116T020000Z\nDTEND:20261116T030000Z\nSUMMARY:Evening sync\nEND:VEVENT\n");

  g_list_store_append (model, sunday_evening_utc_monday);

  window = gtk_window_new ();
  grid = g_object_new (GCAL_TYPE_WEEK_GRID, NULL);
  gcal_week_grid_set_model (GCAL_WEEK_GRID (grid), G_LIST_MODEL (model));
  gcal_week_grid_set_date (GCAL_WEEK_GRID (grid), date);
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 2927);
  gtk_window_set_child (GTK_WINDOW (window), grid);
  gtk_window_present (GTK_WINDOW (window));
  gtk_test_widget_wait_for_draw (grid);

  for (GtkWidget *child = gtk_widget_get_first_child (grid);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      if (GCAL_IS_EVENT_WIDGET (child))
        event_widget = child;
    }

  g_assert_nonnull (event_widget);
  g_assert_true (gtk_widget_compute_bounds (event_widget, grid, &bounds));
  column_width = gtk_widget_get_width (grid) / (gdouble) GCAL_N_WEEKDAYS;
  /* Must be allocated in Sunday (column 0), not UTC Monday (column 1). */
  g_assert_cmpint ((gint) floor (bounds.origin.x / column_width), ==, 0);

  gtk_window_destroy (GTK_WINDOW (window));
  sunday_week_start = FALSE;

  if (saved_tz)
    g_setenv ("TZ", saved_tz, TRUE);
  else
    g_unsetenv ("TZ");
}

static void
week_grid_disconnects_model_on_dispose (void)
{
  g_autoptr (GcalEvent) event = make_event ();
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalWeekGrid) grid = GCAL_WEEK_GRID (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_GRID, NULL)));

  gcal_week_grid_set_model (grid, G_LIST_MODEL (model));
  g_object_run_dispose (G_OBJECT (grid));

  /* Mutating the model after dispose must not invoke callbacks on the disposed grid. */
  g_list_store_append (model, event);
  g_list_store_remove_all (model);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/week-grid/reuses-layout-children", week_grid_reuses_layout_children);
  g_test_add_func ("/week-grid/now-strip-after-spring-forward", week_grid_now_strip_after_spring_forward);
  g_test_add_func ("/week-grid/non-local-timezone-allocates-in-local-column", week_grid_non_local_timezone_event_allocates_in_local_column);
  g_test_add_func ("/week-grid/disconnects-model-on-dispose", week_grid_disconnects_model_on_dispose);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
