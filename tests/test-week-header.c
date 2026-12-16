/* test-week-header.c
 *
 * Populating the week header must not re-sort the whole weekday array for
 * every added event, and the "today" style must follow the clock's day change,
 * also in a week whose clocks went forward.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>
#include <libecal/libecal.h>

#include "gcal-application.h"
#include "gcal-event.h"
#include "gcal-event-widget.h"
#include "gcal-stub-calendar.h"
#include "gcal-utils.h"
#include "gcal-week-header.h"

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

static guint compares;

gint __real_gcal_event_compare (GcalEvent *a, GcalEvent *b);
gint
__wrap_gcal_event_compare (GcalEvent *a, GcalEvent *b)
{
  compares++;
  return __real_gcal_event_compare (a, b);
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

static GDateTime *
local_time_on (GDateTime *day,
               gint       hour,
               gint       minute,
               gint       seconds)
{
  return g_date_time_new_local (g_date_time_get_year (day),
                                g_date_time_get_month (day),
                                g_date_time_get_day_of_month (day),
                                hour, minute, seconds);
}

static void
set_fake_now (GDateTime *now)
{
  g_clear_pointer (&fake_now, g_date_time_unref);
  fake_now = now;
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

/* TRUE when the column showing @day has the "today" style, FALSE when it is dimmed */
static gboolean
day_has_today_style (GcalWeekHeader *header,
                     GDateTime      *day)
{
  g_autofree gchar *number = g_strdup_printf ("%d", g_date_time_get_day_of_month (day));
  GtkWidget *weekdays_box;
  GtkWidget *column;

  weekdays_box = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (header),
                                                            GCAL_TYPE_WEEK_HEADER,
                                                            "weekdays_box"));
  g_assert_nonnull (weekdays_box);

  for (column = gtk_widget_get_first_child (weekdays_box);
       column != NULL;
       column = gtk_widget_get_next_sibling (column))
    {
      GtkWidget *name_label = gtk_widget_get_first_child (column);
      GtkWidget *number_label = gtk_widget_get_next_sibling (name_label);
      gboolean accent;

      if (!g_str_equal (gtk_label_get_label (GTK_LABEL (number_label)), number))
        continue;

      accent = gtk_widget_has_css_class (number_label, "accent");

      /* Both labels share one style: accented, or dimmed like every other day */
      g_assert_cmpint (gtk_widget_has_css_class (name_label, "accent"), ==, accent);
      g_assert_cmpint (gtk_widget_has_css_class (name_label, "dimmed"), ==, !accent);
      g_assert_cmpint (gtk_widget_has_css_class (number_label, "dimmed"), ==, !accent);

      return accent;
    }

  g_assert_not_reached ();
}

static GcalEvent *
make_event (guint index)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  g_autofree gchar *ics = g_strdup_printf (
    "BEGIN:VEVENT\nUID:week-header-%u@example\nDTSTAMP:20261101T000000Z\n"
    "DTSTART:202611%02uT100000Z\nDTEND:202611%02uT100000Z\nSUMMARY:Multi day\nEND:VEVENT\n",
    index, 16 + index % 5, 18 + index % 5);

  component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (component);
  g_assert_nonnull (calendar);
  return gcal_event_new (calendar, component, NULL);
}

static void
week_header_does_not_resort_per_event (void)
{
  const guint n_events = 40;
  g_autoptr (GcalWeekHeader) header = NULL;
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GDateTime) date = g_date_time_new_utc (2026, 11, 16, 0, 0, 0);

  for (guint i = 0; i < n_events; i++)
    {
      g_autoptr (GcalEvent) event = make_event (i);
      g_list_store_append (model, event);
    }

  header = GCAL_WEEK_HEADER (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_HEADER, NULL)));
  gcal_week_header_set_date (header, date);

  compares = 0;
  gcal_week_header_set_model (header, G_LIST_MODEL (model));
  g_test_message ("event comparisons while populating %u events: %u", n_events, compares);

  /* One sort per batch is O(n log n); re-sorting per event is O(n^2 log n). */
  g_assert_cmpuint (compares, <, 700);
}

static void
week_header_releases_events (void)
{
  GcalEvent *event = make_event (0);
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GDateTime) date = g_date_time_new_utc (2026, 11, 16, 0, 0, 0);
  g_autoptr (GcalWeekHeader) header = NULL;

  g_list_store_append (model, event);
  header = GCAL_WEEK_HEADER (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_HEADER, NULL)));
  gcal_week_header_set_date (header, date);
  gcal_week_header_set_model (header, G_LIST_MODEL (model));

  g_object_add_weak_pointer (G_OBJECT (header), (gpointer *) &header);
  g_object_add_weak_pointer (G_OBJECT (event), (gpointer *) &event);
  g_object_unref (event); /* the reference held by this test */
  g_clear_object (&header);
  g_clear_object (&model);
  for (gint64 d = g_get_monotonic_time () + 100 * G_TIME_SPAN_MILLISECOND; g_get_monotonic_time () < d;)
    { g_main_context_iteration (NULL, FALSE); g_usleep (1000); }

  g_assert_null (header);
  /* Nothing may keep the event alive after the header and model are gone. */
  g_assert_null (event);
}

/* At midnight the clock's day-changed must move the "today" style to the new day. */
static void
week_header_day_change_moves_today (void)
{
  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  g_autoptr (GDateTime) reference = g_date_time_new_local (2026, 11, 18, 12, 0, 0);
  g_autoptr (GDateTime) week_start = gcal_date_time_get_start_of_week (reference);
  g_autoptr (GDateTime) today = g_date_time_add_days (week_start, 1);
  g_autoptr (GDateTime) tomorrow = g_date_time_add_days (week_start, 2);
  g_autoptr (GcalWeekHeader) header = NULL;

  /* Both days are in the shown week, whatever day the week starts on */
  set_fake_now (local_time_on (today, 23, 59, 30));

  header = GCAL_WEEK_HEADER (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_HEADER, NULL)));
  gcal_week_header_set_date (header, reference);

  g_assert_true (day_has_today_style (header, today));
  g_assert_false (day_has_today_style (header, tomorrow));

  /* Midnight passes; the week view keeps its date */
  set_fake_now (local_time_on (tomorrow, 0, 0, 5));
  g_signal_emit_by_name (gcal_context_get_clock (context), "day-changed");

  g_assert_false (day_has_today_style (header, today));
  g_assert_true (day_has_today_style (header, tomorrow));

  set_fake_now (NULL);
}

/* In a Sunday-start week whose Sunday has 23 hours (New York, 14 March 2027),
 * the "today" style must still move to Monday at midnight. */
static void
week_header_day_change_after_spring_forward (void)
{
  GcalContext *context = gcal_application_get_context (GCAL_DEFAULT_APPLICATION);
  g_autofree gchar *saved_tz = g_strdup (g_getenv ("TZ"));
  g_autoptr (GDateTime) week_start = NULL;
  g_autoptr (GDateTime) reference = NULL;
  g_autoptr (GDateTime) sunday = NULL;
  g_autoptr (GDateTime) monday = NULL;
  g_autoptr (GcalWeekHeader) header = NULL;

  g_setenv ("TZ", "America/New_York", TRUE);
  sunday_week_start = TRUE;

  reference = g_date_time_new_local (2027, 3, 17, 12, 0, 0);
  sunday = g_date_time_new_local (2027, 3, 14, 0, 0, 0);
  monday = g_date_time_new_local (2027, 3, 15, 0, 0, 0);

  /* The clocks went forward on Sunday, and the shown week starts that day */
  g_assert_false (g_date_time_is_daylight_savings (sunday));
  g_assert_true (g_date_time_is_daylight_savings (monday));
  week_start = gcal_date_time_get_start_of_week (reference);
  g_assert_cmpint (gcal_date_time_compare_date (week_start, sunday), ==, 0);

  set_fake_now (local_time_on (sunday, 23, 59, 30));

  header = GCAL_WEEK_HEADER (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_HEADER, NULL)));
  gcal_week_header_set_date (header, reference);

  g_assert_true (day_has_today_style (header, sunday));
  g_assert_false (day_has_today_style (header, monday));

  /* Monday 00:00:05 is less than 24 hours after the week started */
  set_fake_now (local_time_on (monday, 0, 0, 5));
  g_signal_emit_by_name (gcal_context_get_clock (context), "day-changed");

  g_assert_false (day_has_today_style (header, sunday));
  g_assert_true (day_has_today_style (header, monday));

  g_clear_object (&header);
  set_fake_now (NULL);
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
week_header_multiday_columns_dst_and_exclusive_midnight (void)
{
  g_autofree gchar *saved_tz = g_strdup (g_getenv ("TZ"));
  g_autoptr (GDateTime) reference = NULL;
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalWeekHeader) header = NULL;
  g_autoptr (GcalEvent) dst_span = NULL;
  g_autoptr (GcalEvent) midnight_end = NULL;
  GtkGrid *grid;
  gboolean found_dst = FALSE;
  gboolean found_midnight = FALSE;

  g_setenv ("TZ", "America/New_York", TRUE);
  sunday_week_start = TRUE;

  reference = g_date_time_new_local (2027, 3, 17, 12, 0, 0);

  /* Sunday 00:30 EST (05:30Z) to Monday 00:30 EDT (04:30Z): 23h across spring-forward,
   * must span Sunday (col 0) and Monday (col 1) -> width 2. */
  dst_span = make_event_from_ics (
    "BEGIN:VEVENT\nUID:dst-span@example\nDTSTAMP:20270301T000000Z\n"
    "DTSTART:20270314T053000Z\nDTEND:20270315T043000Z\nSUMMARY:DST Span\nEND:VEVENT\n");

  /* Sunday 22:00 EDT (2027-03-15 02:00Z) to Tuesday 00:00 EDT (2027-03-16 04:00Z):
   * exclusive midnight end must end on Monday (width 2), not spill into Tuesday. */
  midnight_end = make_event_from_ics (
    "BEGIN:VEVENT\nUID:midnight-end@example\nDTSTAMP:20270301T000000Z\n"
    "DTSTART:20270315T020000Z\nDTEND:20270316T040000Z\nSUMMARY:Midnight End\nEND:VEVENT\n");

  g_list_store_append (model, dst_span);
  g_list_store_append (model, midnight_end);

  header = GCAL_WEEK_HEADER (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_HEADER, NULL)));
  gcal_week_header_set_date (header, reference);
  gcal_week_header_set_model (header, G_LIST_MODEL (model));

  grid = GTK_GRID (gtk_widget_get_template_child (GTK_WIDGET (header), GCAL_TYPE_WEEK_HEADER, "grid"));
  g_assert_nonnull (grid);

  for (GtkWidget *child = gtk_widget_get_first_child (GTK_WIDGET (grid));
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    {
      GcalEvent *ev;
      gint col, row, width, height;

      if (!GCAL_IS_EVENT_WIDGET (child))
        continue;

      ev = gcal_event_widget_get_event (GCAL_EVENT_WIDGET (child));
      gtk_grid_query_child (grid, child, &col, &row, &width, &height);

      if (g_strcmp0 (gcal_event_get_summary (ev), "DST Span") == 0)
        {
          g_assert_cmpint (col, ==, 0);
          g_assert_cmpint (width, ==, 2);
          found_dst = TRUE;
        }
      else if (g_strcmp0 (gcal_event_get_summary (ev), "Midnight End") == 0)
        {
          g_assert_cmpint (col, ==, 0);
          g_assert_cmpint (width, ==, 2);
          found_midnight = TRUE;
        }
    }

  g_assert_true (found_dst);
  g_assert_true (found_midnight);

  g_clear_object (&header);
  sunday_week_start = FALSE;

  if (saved_tz)
    g_setenv ("TZ", saved_tz, TRUE);
  else
    g_unsetenv ("TZ");
}

static void
week_header_disconnects_model_on_dispose (void)
{
  g_autoptr (GcalEvent) event = make_event (0);
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalWeekHeader) header = GCAL_WEEK_HEADER (g_object_ref_sink (g_object_new (GCAL_TYPE_WEEK_HEADER, NULL)));

  gcal_week_header_set_model (header, G_LIST_MODEL (model));
  g_object_run_dispose (G_OBJECT (header));

  /* Mutating the model after dispose must not touch the disposed header. */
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

  g_test_add_func ("/week-header/no-resort-per-event", week_header_does_not_resort_per_event);
  g_test_add_func ("/week-header/releases-events", week_header_releases_events);
  g_test_add_func ("/week-header/day-change-moves-today", week_header_day_change_moves_today);
  g_test_add_func ("/week-header/day-change-after-spring-forward", week_header_day_change_after_spring_forward);
  g_test_add_func ("/week-header/multiday-columns-dst-and-midnight", week_header_multiday_columns_dst_and_exclusive_midnight);
  g_test_add_func ("/week-header/disconnects-model-on-dispose", week_header_disconnects_model_on_dispose);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
