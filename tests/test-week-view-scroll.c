/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where the week view's time grid starts when it is shown. */
#include "gcal-application.h"
#include "gcal-context.h"
#include "gcal-utils.h"
#include "gcal-view.h"
#include "gcal-week-view.h"

#include <adwaita.h>
#include <locale.h>

/* Same isolation as the date/time chooser test: no auto-started or system-bus services. */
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
  if (bus == G_BUS_TYPE_SYSTEM) bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
    info, name, path, interface, cancel, callback, data);
}

/* 60px * 48 rows + 47 lines, as in the view. */
#define HEIGHT_DEFAULT 2927

typedef struct
{
  GtkWidget *window;
  GtkWidget *stack;
  GtkWidget *view;
} Fixture;

static GSettings *
settings (void)
{
  return gcal_context_get_settings (gcal_application_get_context (GCAL_DEFAULT_APPLICATION));
}

static void
setup (Fixture *f, gconstpointer unused)
{
  g_settings_reset (settings (), "week-view-zoom-level");
}

static void
build (Fixture *f, GDateTime *date)
{
  f->view = g_object_new (GCAL_TYPE_WEEK_VIEW, NULL);
  if (date)
    gcal_view_set_date (GCAL_VIEW (f->view), date);
  /* Like the main window: the week view is a page of a view stack. */
  f->stack = adw_view_stack_new ();
  adw_view_stack_add_named (ADW_VIEW_STACK (f->stack), f->view, "week");
  adw_view_stack_set_visible_child (ADW_VIEW_STACK (f->stack), f->view);
  f->window = gtk_window_new ();
  gtk_window_set_default_size (GTK_WINDOW (f->window), 800, 600);
  gtk_window_set_child (GTK_WINDOW (f->window), f->stack);
}

static void
teardown (Fixture *f, gconstpointer unused)
{
  if (f->window)
    gtk_window_destroy (GTK_WINDOW (f->window));
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_settings_reset (settings (), "week-view-zoom-level");
}

static GtkAdjustment *
vadjustment (Fixture *f)
{
  GtkWidget *sw = (GtkWidget *) gtk_widget_get_template_child (f->view, GCAL_TYPE_WEEK_VIEW, "scrolled_window");
  return gtk_scrolled_window_get_vadjustment (GTK_SCROLLED_WINDOW (sw));
}

static void
count_paint (GdkFrameClock *clock, guint *painted)
{
  (*painted)++;
}

/* Returns once the widget's window has finished painting n more frames. */
static void
wait_for_paints (GtkWidget *widget, guint n)
{
  GdkFrameClock *clock = gtk_widget_get_frame_clock (GTK_WIDGET (gtk_widget_get_root (widget)));
  g_assert_nonnull (clock);
  guint painted = 0;
  gulong handler = g_signal_connect (clock, "after-paint", G_CALLBACK (count_paint), &painted);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (painted < n)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      gdk_frame_clock_request_phase (clock, GDK_FRAME_CLOCK_PHASE_AFTER_PAINT);
      g_main_context_iteration (NULL, TRUE);
    }
  g_signal_handler_disconnect (clock, handler);
}

/* Presents the window and waits until the grid has a real allocation and has painted. */
static void
show (Fixture *f)
{
  gtk_window_present (GTK_WINDOW (f->window));
  GtkWidget *sw = (GtkWidget *) gtk_widget_get_template_child (f->view, GCAL_TYPE_WEEK_VIEW, "scrolled_window");
  GtkAdjustment *adj = vadjustment (f);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (!gtk_widget_get_mapped (sw) || gtk_adjustment_get_page_size (adj) <= 0 || gtk_adjustment_get_upper (adj) <= 0)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, TRUE);
    }
  wait_for_paints (f->view, 2);
}

static gboolean
set_flag (gpointer data)
{
  *(gboolean *) data = TRUE;
  return G_SOURCE_REMOVE;
}

/* Runs the main loop for the given time, without showing anything. */
static void
spin_for (guint ms)
{
  gboolean done = FALSE;
  g_timeout_add (ms, set_flag, &done);
  while (!done)
    g_main_context_iteration (NULL, TRUE);
}

static gdouble
bottom (GtkAdjustment *adj)
{
  return gtk_adjustment_get_upper (adj) - gtk_adjustment_get_page_size (adj);
}

static gdouble
clamped (GtkAdjustment *adj, gdouble value)
{
  return CLAMP (value, gtk_adjustment_get_lower (adj), bottom (adj));
}

/* The current time is vertically centred (allowing for the minute ticking over). */
static void
assert_at_current_time (GtkAdjustment *adj, GDateTime *before)
{
  g_autoptr (GDateTime) after = g_date_time_new_now_local ();
  gdouble upper = gtk_adjustment_get_upper (adj);
  gdouble page = gtk_adjustment_get_page_size (adj);
  gdouble value = gtk_adjustment_get_value (adj);
  gdouble low = G_MAXDOUBLE, high = -G_MAXDOUBLE;
  GDateTime *times[] = { before, after };
  for (guint i = 0; i < G_N_ELEMENTS (times); i++)
    {
      gdouble minutes = g_date_time_get_hour (times[i]) * 60 + g_date_time_get_minute (times[i]);
      gdouble expected = clamped (adj, upper / GCAL_MINUTES_PER_DAY * minutes - page / 2.0);
      low = MIN (low, expected);
      high = MAX (high, expected);
    }
  if (value < low - 2 || value > high + 2)
    g_error ("value %.1f, expected %.1f..%.1f (upper %.1f, page %.1f)", value, low, high, upper, page);
  /* Unless now is so late that centring it really reaches the end of the day. */
  if (high < bottom (adj) - 2)
    g_assert_cmpfloat (value, <, bottom (adj) - 1);
}

static void
opens_at_current_time (Fixture *f, gconstpointer unused)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  build (f, now);
  show (f);
  assert_at_current_time (vadjustment (f), now);
}

static void
late_mapping (Fixture *f, gconstpointer unused)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  g_autoptr (GDateTime) other = g_date_time_add_weeks (now, 3);
  build (f, other);
  /* Coming back to today's week asks for a position while nothing is shown yet. */
  gcal_view_set_date (GCAL_VIEW (f->view), now);
  spin_for (300);
  show (f);
  assert_at_current_time (vadjustment (f), now);
}

static void
other_week_shows_8am (Fixture *f, gconstpointer unused)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  g_autoptr (GDateTime) other = g_date_time_add_weeks (now, 3);
  build (f, other);
  show (f);
  GtkAdjustment *adj = vadjustment (f);
  gdouble expected = clamped (adj, gtk_adjustment_get_upper (adj) / GCAL_MINUTES_PER_DAY * 8 * 60);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adj), expected, 2);
  g_assert_cmpfloat (gtk_adjustment_get_value (adj), <, bottom (adj) - 1);
}

static void
restored_zoom_not_bottom (Fixture *f, gconstpointer unused)
{
  g_settings_set_double (settings (), "week-view-zoom-level", 2.0);
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  build (f, now);
  show (f);
  GtkAdjustment *adj = vadjustment (f);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_upper (adj), HEIGHT_DEFAULT * 2.0, 2);
  GtkWidget *content = (GtkWidget *) gtk_widget_get_template_child (f->view, GCAL_TYPE_WEEK_VIEW, "content");
  g_assert_cmpint (gtk_widget_get_height (content), >=, HEIGHT_DEFAULT * 2 - 2);
  assert_at_current_time (adj, now);
}

static void
manual_scroll_kept (Fixture *f, gconstpointer unused)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  build (f, now);
  show (f);
  GtkAdjustment *adj = vadjustment (f);
  gtk_adjustment_set_value (adj, 100);
  gdouble page = gtk_adjustment_get_page_size (adj);
  /* A taller grid: a new allocation with a different page size. */
  GtkWidget *sw = (GtkWidget *) gtk_widget_get_template_child (f->view, GCAL_TYPE_WEEK_VIEW, "scrolled_window");
  gtk_widget_set_size_request (sw, -1, (int) page + 150);
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;
  while (gtk_adjustment_get_page_size (adj) == page)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      wait_for_paints (f->view, 1);
    }
  wait_for_paints (f->view, 2);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adj), 100, 0.5);
}

static void
today_in_shown_week (Fixture *f, gconstpointer unused)
{
  g_autoptr (GDateTime) now = g_date_time_new_now_local ();
  g_autoptr (GDateTime) next = g_date_time_add_days (now, 1);
  g_autoptr (GDateTime) previous = g_date_time_add_days (now, -1);
  GDateTime *other = gcal_date_time_week_equal (now, next) ? next : previous;
  build (f, now);
  show (f);
  GtkAdjustment *adj = vadjustment (f);
  /* Another day of the same week keeps where the user scrolled to... */
  gtk_adjustment_set_value (adj, 100);
  gcal_view_set_date (GCAL_VIEW (f->view), other);
  wait_for_paints (f->view, 2);
  g_assert_cmpfloat_with_epsilon (gtk_adjustment_get_value (adj), 100, 0.5);
  /* ...going back to today (the window's Today action) shows the current time. */
  gcal_view_set_date (GCAL_VIEW (f->view), now);
  wait_for_paints (f->view, 2);
  assert_at_current_time (adj, now);
}

int
main (int argc, char **argv)
{
  setlocale (LC_ALL, "C");
  g_setenv ("GTK_A11Y", "test", TRUE);
  gtk_test_init (&argc, &argv, NULL);
  adw_init ();
  g_object_set (gtk_settings_get_default (), "gtk-cursor-blink", FALSE, "gtk-enable-animations", FALSE, NULL);
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  g_test_add ("/week-view-scroll/opens-at-current-time", Fixture, NULL, setup, opens_at_current_time, teardown);
  g_test_add ("/week-view-scroll/late-mapping", Fixture, NULL, setup, late_mapping, teardown);
  g_test_add ("/week-view-scroll/other-week-shows-8am", Fixture, NULL, setup, other_week_shows_8am, teardown);
  g_test_add ("/week-view-scroll/restored-zoom-not-bottom", Fixture, NULL, setup, restored_zoom_not_bottom, teardown);
  g_test_add ("/week-view-scroll/manual-scroll-kept", Fixture, NULL, setup, manual_scroll_kept, teardown);
  g_test_add ("/week-view-scroll/today-in-shown-week", Fixture, NULL, setup, today_in_shown_week, teardown);
  int status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
