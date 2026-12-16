/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-date-time-chooser.h"
#include "gcal-date-chooser-row.h"
#include "gcal-time-zone-dialog.h"
#include "gcal-application.h"
#include <locale.h>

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
  /* The optional logind proxy must never access a workstation system bus. */
  if (bus == G_BUS_TYPE_SYSTEM) bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
    info, name, path, interface, cancel, callback, data);
}
static GTimeZone *selected_time_zone;
GTimeZone *__real_gcal_time_zone_dialog_get_time_zone (GcalTimeZoneDialog *dialog);
GTimeZone *
__wrap_gcal_time_zone_dialog_get_time_zone (GcalTimeZoneDialog *dialog)
{
  return selected_time_zone ? selected_time_zone : __real_gcal_time_zone_dialog_get_time_zone (dialog);
}
static gpointer
part (GcalDateTimeChooser *chooser, const char *name)
{
  return gtk_widget_get_template_child (GTK_WIDGET (chooser), GCAL_TYPE_DATE_TIME_CHOOSER, name);
}
static GtkSpinButton *
find_hour_spin (GtkWidget *widget, GtkAdjustment *adjustment)
{
  if (GTK_IS_SPIN_BUTTON (widget) && gtk_spin_button_get_adjustment (GTK_SPIN_BUTTON (widget)) == adjustment)
    return GTK_SPIN_BUTTON (widget);
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkSpinButton *spin = find_hour_spin (child, adjustment);
      if (spin) return spin;
    }
  return NULL;
}
static GcalDateTimeChooser *
chooser_at (GcalTimeFormat format, const char *zone, gint month, gint day, gint hour)
{
  GcalDateTimeChooser *chooser = GCAL_DATE_TIME_CHOOSER (g_object_ref_sink (gcal_date_time_chooser_new ()));
  g_autoptr (GTimeZone) tz = g_time_zone_new_identifier (zone);
  g_autoptr (GDateTime) value = g_date_time_new (tz, 2026, month, day, hour, 30, 0);
  gcal_date_time_chooser_set_time_format (chooser, format);
  gcal_date_time_chooser_set_date_time (chooser, value);
  g_object_set (chooser, "editable", TRUE, NULL);
  return chooser;
}
static void
assert_value (GcalDateTimeChooser *chooser, const char *zone, gint month, gint day, gint hour, gint minute)
{
  GDateTime *actual = gcal_date_time_chooser_get_date_time (chooser);
  g_assert_cmpint (g_date_time_get_year (actual), ==, 2026);
  g_assert_cmpint (g_date_time_get_month (actual), ==, month);
  g_assert_cmpint (g_date_time_get_day_of_month (actual), ==, day);
  g_assert_cmpint (g_date_time_get_hour (actual), ==, hour);
  g_assert_cmpint (g_date_time_get_minute (actual), ==, minute);
  g_assert_cmpstr (g_time_zone_get_identifier (g_date_time_get_timezone (actual)), ==, zone);
}
static void
spin_hour (GcalDateTimeChooser *chooser, GtkSpinType direction)
{
  GtkSpinButton *spin = find_hour_spin (part (chooser, "time_popover"), part (chooser, "hour_adjustment"));
  g_assert_nonnull (spin);
  gtk_spin_button_spin (spin, direction, 1);
}
static void
wrap_24h (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "UTC", 11, 16, 23);
  spin_hour (chooser, GTK_SPIN_STEP_FORWARD);
  assert_value (chooser, "UTC", 11, 16, 0, 30);
  spin_hour (chooser, GTK_SPIN_STEP_BACKWARD);
  assert_value (chooser, "UTC", 11, 16, 23, 30);
}
static void
boundary_12h (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_12H, "UTC", 11, 16, 11);
  spin_hour (chooser, GTK_SPIN_STEP_FORWARD);
  assert_value (chooser, "UTC", 11, 16, 12, 30);
  spin_hour (chooser, GTK_SPIN_STEP_FORWARD);
  assert_value (chooser, "UTC", 11, 16, 13, 30);
  spin_hour (chooser, GTK_SPIN_STEP_BACKWARD);
  assert_value (chooser, "UTC", 11, 16, 12, 30);
  spin_hour (chooser, GTK_SPIN_STEP_BACKWARD);
  assert_value (chooser, "UTC", 11, 16, 11, 30);
  g_autoptr (GDateTime) late = g_date_time_new_utc (2026, 11, 16, 23, 30, 0);
  gcal_date_time_chooser_set_date_time (chooser, late);
  spin_hour (chooser, GTK_SPIN_STEP_FORWARD);
  assert_value (chooser, "UTC", 11, 16, 0, 30);
}
static void
period_keeps_civil_date_and_hour (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_12H, "America/New_York", 3, 8, 1);
  adw_toggle_group_set_active_name (part (chooser, "period_toggle_group"), "pm");
  assert_value (chooser, "America/New_York", 3, 8, 13, 30);
  adw_toggle_group_set_active_name (part (chooser, "period_toggle_group"), "am");
  assert_value (chooser, "America/New_York", 3, 8, 1, 30);
}
static void
format_switch_keeps_time (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "UTC", 11, 16, 23);
  gcal_date_time_chooser_set_time_format (chooser, GCAL_TIME_FORMAT_12H);
  assert_value (chooser, "UTC", 11, 16, 23, 30);
  gcal_date_time_chooser_set_time_format (chooser, GCAL_TIME_FORMAT_24H);
  assert_value (chooser, "UTC", 11, 16, 23, 30);
}
static void
entry_activation_commits_time (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_12H, "America/New_York", 11, 16, 9);
  AdwEntryRow *row = part (chooser, "time_row");
  gtk_editable_set_text (GTK_EDITABLE (row), "12:05 PM");
  g_signal_emit_by_name (row, "entry-activated");
  assert_value (chooser, "America/New_York", 11, 16, 12, 5);
  gtk_editable_set_text (GTK_EDITABLE (row), "12:05 AM");
  g_signal_emit_by_name (row, "entry-activated");
  assert_value (chooser, "America/New_York", 11, 16, 0, 5);
  gtk_editable_set_text (GTK_EDITABLE (row), "00:05 PM");
  g_signal_emit_by_name (row, "entry-activated");
  assert_value (chooser, "America/New_York", 11, 16, 0, 5);
}
static void
count_paint (GdkFrameClock *clock, guint *painted)
{
  (*painted)++;
}
static void
wait_for_paints (GtkWidget *widget, guint n)
{
  GdkFrameClock *clock = gtk_widget_get_frame_clock (widget);
  g_assert_nonnull (clock);
  guint painted = 0;
  gulong handler = g_signal_connect (clock, "after-paint", G_CALLBACK (count_paint), &painted);
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (painted < n)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      gdk_frame_clock_request_phase (clock, GDK_FRAME_CLOCK_PHASE_AFTER_PAINT);
      g_main_context_iteration (NULL, TRUE);
    }
  g_signal_handler_disconnect (clock, handler);
}
static void
wait_for_mapped (GtkWidget *widget, gboolean mapped)
{
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (gtk_widget_get_mapped (widget) != mapped)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, TRUE);
    }
}
static void
present_test_window (GtkWidget *window)
{
  gtk_window_set_default_size (GTK_WINDOW (window), 640, 600);
  g_object_set (gtk_widget_get_settings (window), "gtk-enable-animations", FALSE, NULL);
  gtk_window_present (GTK_WINDOW (window));
  wait_for_mapped (window, TRUE);
  wait_for_paints (window, 1);
}
static void
close_visible_dialog (AdwWindow *window, AdwDialog *dialog)
{
  adw_dialog_force_close (dialog);
  gint64 deadline = g_get_monotonic_time () + 20 * G_TIME_SPAN_SECOND;
  while (adw_window_get_visible_dialog (window) != NULL)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_main_context_iteration (NULL, TRUE);
    }
  wait_for_paints (GTK_WIDGET (window), 1);
}
static void
focused_save_commits_both_entries (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "America/Chicago", 11, 16, 9);
  GtkWidget *window = gtk_window_new ();
  g_object_ref_sink (window);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *save = gtk_button_new_with_label ("Save");
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (chooser));
  gtk_box_append (GTK_BOX (box), save);
  gtk_window_set_child (GTK_WINDOW (window), box);
  g_signal_connect_swapped (save, "clicked", G_CALLBACK (gcal_date_time_chooser_commit), chooser);
  present_test_window (window);
  GtkWidget *time = part (chooser, "time_row");
  gtk_widget_grab_focus (time);
  gtk_editable_set_text (GTK_EDITABLE (part (chooser, "date_row")), "11/20/2026");
  gtk_editable_set_text (GTK_EDITABLE (time), "13:45");
  /* Keyboard Save does not need to move focus to the button first. */
  g_signal_emit_by_name (save, "clicked");
  assert_value (chooser, "America/Chicago", 11, 20, 13, 45);
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE));
  g_object_unref (window);
}
static void
focus_loss_commits_time (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "UTC", 11, 16, 9);
  GtkWidget *window = gtk_window_new ();
  g_object_ref_sink (window);
  GtkWidget *box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  GtkWidget *other = gtk_button_new_with_label ("Other field");
  gtk_box_append (GTK_BOX (box), GTK_WIDGET (chooser));
  gtk_box_append (GTK_BOX (box), other);
  gtk_window_set_child (GTK_WINDOW (window), box);
  present_test_window (window);
  GtkWidget *time = part (chooser, "time_row");
  gtk_widget_grab_focus (time);
  gtk_editable_set_text (GTK_EDITABLE (time), "16:25");
  gtk_widget_grab_focus (other);
  while (g_main_context_iteration (NULL, FALSE));
  assert_value (chooser, "UTC", 11, 16, 16, 25);
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE));
  g_object_unref (window);
}
static void
nonexistent_civil_time_does_not_jump (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "America/New_York", 3, 8, 1);
  GtkWidget *time = part (chooser, "time_row");
  gtk_editable_set_text (GTK_EDITABLE (time), "02:30");
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (time)), ==, "02:30");
  assert_value (chooser, "America/New_York", 3, 8, 1, 30);
  g_assert_true (gtk_widget_has_css_class (time, "error"));
  gtk_editable_set_text (GTK_EDITABLE (time), "03:30");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  assert_value (chooser, "America/New_York", 3, 8, 3, 30);
  g_assert_false (gtk_widget_has_css_class (time, "error"));
}
static void
invalid_date_and_time_remain_until_corrected (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "America/Chicago", 11, 16, 9);
  GtkEditable *date = GTK_EDITABLE (part (chooser, "date_row"));
  GtkEditable *time = GTK_EDITABLE (part (chooser, "time_row"));
  gtk_editable_set_text (date, "not-a-date");
  gtk_editable_set_text (time, "13:45");
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gcal_date_chooser_row_commit (GCAL_DATE_CHOOSER_ROW (date)));
  g_assert_cmpstr (gtk_editable_get_text (date), ==, "not-a-date");
  g_assert_cmpstr (gtk_editable_get_text (time), ==, "13:45");
  g_assert_true (gtk_widget_has_css_class (GTK_WIDGET (date), "error"));
  assert_value (chooser, "America/Chicago", 11, 16, 9, 30);
  gtk_editable_set_text (date, "11/20/2026");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gtk_widget_has_css_class (GTK_WIDGET (date), "error"));
  assert_value (chooser, "America/Chicago", 11, 20, 13, 45);
  gtk_editable_set_text (time, "14:55garbage");
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_cmpstr (gtk_editable_get_text (time), ==, "14:55garbage");
  assert_value (chooser, "America/Chicago", 11, 20, 13, 45);
  gtk_editable_set_text (time, "14:55");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gtk_widget_has_css_class (GTK_WIDGET (time), "error"));
  assert_value (chooser, "America/Chicago", 11, 20, 14, 55);
}
static void
count_notify (GObject *object, GParamSpec *pspec, gpointer data)
{
  (*(guint *) data)++;
}
static void
unchanged_commit_does_not_notify (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "America/Chicago", 11, 16, 9);
  GcalDateChooserRow *date = part (chooser, "date_row");
  guint time_notifications = 0, date_notifications = 0;
  g_signal_connect (chooser, "notify::date-time", G_CALLBACK (count_notify), &time_notifications);
  g_signal_connect (date, "notify::date", G_CALLBACK (count_notify), &date_notifications);
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  g_autoptr (GDateTime) same_date = g_date_time_ref (gcal_date_chooser_row_get_date (date));
  gcal_date_chooser_row_set_date (date, same_date);
  g_assert_cmpuint (time_notifications, ==, 0);
  g_assert_cmpuint (date_notifications, ==, 0);
  assert_value (chooser, "America/Chicago", 11, 16, 9, 30);
}
static void
invalid_fields_survive_model_refresh (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "America/Chicago", 11, 16, 9);
  GcalDateChooserRow *date = part (chooser, "date_row");
  GtkEditable *time = GTK_EDITABLE (part (chooser, "time_row"));
  gtk_editable_set_text (GTK_EDITABLE (date), "not-a-date");
  g_assert_false (gcal_date_chooser_row_commit (date));
  g_autoptr (GDateTime) current_date = g_date_time_ref (gcal_date_chooser_row_get_date (date));
  gcal_date_chooser_row_set_date (date, current_date);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (date)), ==, "not-a-date");
  g_assert_false (gcal_date_chooser_row_commit (date));
  gtk_editable_set_text (GTK_EDITABLE (date), "11/16/2026");
  g_assert_true (gcal_date_chooser_row_commit (date));
  gtk_editable_set_text (time, "invalid-time");
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_autoptr (GDateTime) current = g_date_time_ref (gcal_date_time_chooser_get_date_time (chooser));
  gcal_date_time_chooser_set_date_time (chooser, current);
  g_assert_cmpstr (gtk_editable_get_text (time), ==, "invalid-time");
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_autoptr (GDateTime) changed = g_date_time_add_hours (current, 1);
  gcal_date_time_chooser_set_date_time (chooser, changed);
  g_assert_cmpstr (gtk_editable_get_text (time), ==, "invalid-time");
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  gtk_editable_set_text (GTK_EDITABLE (date), "not-a-date");
  g_assert_false (gcal_date_chooser_row_commit (date));
  gcal_date_time_chooser_reset_validation (chooser);
  gcal_date_time_chooser_set_date_time (chooser, changed);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (date)), !=, "not-a-date");
  g_assert_cmpstr (gtk_editable_get_text (time), !=, "invalid-time");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
}
static void
calendar_date_selection_keeps_gap_request (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "America/New_York", 3, 7, 2);
  GcalDateChooserRow *date = part (chooser, "date_row");
  GtkEditable *time = GTK_EDITABLE (part (chooser, "time_row"));
  g_autoptr (GDateTime) requested = g_date_time_new_utc (2026, 3, 8, 0, 0, 0);
  gcal_date_chooser_row_set_date (date, requested);
  assert_value (chooser, "America/New_York", 3, 7, 2, 30);
  g_assert_cmpint (g_date_time_get_day_of_month (gcal_date_chooser_row_get_date (date)), ==, 8);
  g_autoptr (GDateTime) previous_model = g_date_time_ref (gcal_date_time_chooser_get_date_time (chooser));
  gcal_date_time_chooser_set_date_time (chooser, previous_model);
  g_assert_cmpint (g_date_time_get_day_of_month (gcal_date_chooser_row_get_date (date)), ==, 8);
  g_assert_true (g_str_has_prefix (gtk_editable_get_text (time), "02:30"));
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  gtk_editable_set_text (time, "03:30");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  assert_value (chooser, "America/New_York", 3, 8, 3, 30);
}
static void
time_zone_selection_keeps_gap_request (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_24H, "UTC", 3, 8, 2);
  GtkWidget *window = adw_window_new ();
  g_object_ref_sink (window);
  adw_window_set_content (ADW_WINDOW (window), GTK_WIDGET (chooser));
  present_test_window (window);
  GtkWidget *content = part (chooser, "time_zone_button_content");
  GtkWidget *button = gtk_widget_get_ancestor (content, GTK_TYPE_BUTTON);
  g_assert_nonnull (button);
  g_signal_emit_by_name (button, "clicked");
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_true (GCAL_IS_TIME_ZONE_DIALOG (dialog));
  selected_time_zone = g_time_zone_new_identifier ("America/New_York");
  g_signal_emit_by_name (dialog, "timezone-selected");
  g_assert_cmpstr (adw_button_content_get_label (ADW_BUTTON_CONTENT (content)), ==, "America/New_York");
  assert_value (chooser, "UTC", 3, 8, 2, 30);
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  GtkEditable *time = GTK_EDITABLE (part (chooser, "time_row"));
  g_assert_true (g_str_has_prefix (gtk_editable_get_text (time), "02:30"));
  gtk_editable_set_text (time, "03:30");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  assert_value (chooser, "America/New_York", 3, 8, 3, 30);
  g_clear_pointer (&selected_time_zone, g_time_zone_unref);
  close_visible_dialog (ADW_WINDOW (window), dialog);
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE));
  g_object_unref (window);
}
/* These tests check the value the popover controls produce, not its dismissal.
 * An auto-hiding popover grabs the seat when it pops up; headless weston has
 * no seat, so the grab teardown aborts in gdk_seat_ungrab (NULL), and the grab
 * is also unreliable under headless mutter. Pop it up without autohide, and
 * wait for the popup surface to map and paint before mutating or tearing down
 * so Weston 15 never sees an xdg_popup created and destroyed unconfigured. */
static void
popup_time_popover (GcalDateTimeChooser *chooser)
{
  GtkWidget *popover = part (chooser, "time_popover");

  gtk_popover_set_autohide (GTK_POPOVER (popover), FALSE);
  gtk_popover_popup (GTK_POPOVER (popover));
  wait_for_mapped (popover, TRUE);
  wait_for_paints (popover, 1);
}
static void
popdown_time_popover (GcalDateTimeChooser *chooser)
{
  GtkWidget *popover = part (chooser, "time_popover");

  gtk_popover_popdown (GTK_POPOVER (popover));
  wait_for_mapped (popover, FALSE);
  while (g_main_context_iteration (NULL, FALSE));
}
static void
pending_date_popover_correction (gconstpointer data)
{
  gboolean period = GPOINTER_TO_INT (data);
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (period ? GCAL_TIME_FORMAT_12H : GCAL_TIME_FORMAT_24H,
    "America/New_York", 3, 7, 2);
  GtkWidget *window = adw_window_new ();
  g_object_ref_sink (window);
  adw_window_set_content (ADW_WINDOW (window), GTK_WIDGET (chooser));
  present_test_window (window);
  g_autoptr (GDateTime) requested = g_date_time_new_utc (2026, 3, 8, 0, 0, 0);
  gcal_date_chooser_row_set_date (part (chooser, "date_row"), requested);
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  popup_time_popover (chooser);
  if (period)
    adw_toggle_group_set_active_name (part (chooser, "period_toggle_group"), "pm");
  else
    spin_hour (chooser, GTK_SPIN_STEP_FORWARD);
  assert_value (chooser, "America/New_York", 3, 8, period ? 14 : 3, 30);
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  /* Close the popover before the window goes: destroying a window whose
   * popover still holds the seat grab ends in gdk_seat_ungrab (NULL). */
  popdown_time_popover (chooser);
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE));
  g_object_unref (window);
}
static void
pending_timezone_popover_correction (gconstpointer data)
{
  gboolean period = GPOINTER_TO_INT (data);
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (period ? GCAL_TIME_FORMAT_12H : GCAL_TIME_FORMAT_24H,
    "UTC", 3, 8, 2);
  GtkWidget *window = adw_window_new ();
  g_object_ref_sink (window);
  adw_window_set_content (ADW_WINDOW (window), GTK_WIDGET (chooser));
  present_test_window (window);
  GtkWidget *button = gtk_widget_get_ancestor (part (chooser, "time_zone_button_content"), GTK_TYPE_BUTTON);
  g_signal_emit_by_name (button, "clicked");
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_true (GCAL_IS_TIME_ZONE_DIALOG (dialog));
  selected_time_zone = g_time_zone_new_identifier ("America/New_York");
  g_signal_emit_by_name (dialog, "timezone-selected");
  g_clear_pointer (&selected_time_zone, g_time_zone_unref);
  /* Let the dialog close settle before mapping the popover so Weston 15 does
   * not see a transient dialog teardown and an xdg_popup commit in one turn. */
  close_visible_dialog (ADW_WINDOW (window), dialog);
  g_assert_false (gcal_date_time_chooser_commit (chooser));
  popup_time_popover (chooser);
  if (period)
    adw_toggle_group_set_active_name (part (chooser, "period_toggle_group"), "pm");
  else
    spin_hour (chooser, GTK_SPIN_STEP_FORWARD);
  assert_value (chooser, "America/New_York", 3, 8, period ? 14 : 3, 30);
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  /* Close the popover before the window goes: destroying a window whose
   * popover still holds the seat grab ends in gdk_seat_ungrab (NULL). */
  popdown_time_popover (chooser);
  gtk_window_destroy (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE));
  g_object_unref (window);
}
static void
get_date_time_is_transfer_none_and_parses_12h_caseless (void)
{
  g_autoptr (GcalDateTimeChooser) chooser = chooser_at (GCAL_TIME_FORMAT_12H, "UTC", 11, 16, 9);
  GDateTime *first = gcal_date_time_chooser_get_date_time (chooser);
  GDateTime *second = gcal_date_time_chooser_get_date_time (chooser);
  AdwEntryRow *row = part (chooser, "time_row");
  GtkSpinButton *spin = find_hour_spin (part (chooser, "time_popover"), part (chooser, "hour_adjustment"));

  g_assert_true (first == second);
  g_assert_nonnull (spin);
  g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (spin)), ==, "09");

  gtk_editable_set_text (GTK_EDITABLE (row), "7:15 pm");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  assert_value (chooser, "UTC", 11, 16, 19, 15);

  gtk_editable_set_text (GTK_EDITABLE (row), "7:15 am");
  g_assert_true (gcal_date_time_chooser_commit (chooser));
  assert_value (chooser, "UTC", 11, 16, 7, 15);
}

int
main (int argc, char **argv)
{
  setlocale (LC_ALL, "C");
  g_test_init (&argc, &argv, NULL);
  adw_init ();
  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));
  g_test_add_func ("/date-time-chooser/24h-wrap-keeps-day", wrap_24h);
  g_test_add_func ("/date-time-chooser/12h-noon-midnight-boundaries", boundary_12h);
  g_test_add_func ("/date-time-chooser/period-keeps-civil-time-dst", period_keeps_civil_date_and_hour);
  g_test_add_func ("/date-time-chooser/format-switch-keeps-time", format_switch_keeps_time);
  g_test_add_func ("/date-time-chooser/entry-activation-commits-time", entry_activation_commits_time);
  g_test_add_func ("/date-time-chooser/focused-save-commits-date-and-time", focused_save_commits_both_entries);
  g_test_add_func ("/date-time-chooser/focus-loss-commits-time", focus_loss_commits_time);
  g_test_add_func ("/date-time-chooser/nonexistent-civil-time-does-not-jump", nonexistent_civil_time_does_not_jump);
  g_test_add_func ("/date-time-chooser/invalid-input-remains-until-corrected", invalid_date_and_time_remain_until_corrected);
  g_test_add_func ("/date-time-chooser/unchanged-commit-no-notification", unchanged_commit_does_not_notify);
  g_test_add_func ("/date-time-chooser/invalid-fields-survive-model-refresh", invalid_fields_survive_model_refresh);
  g_test_add_func ("/date-time-chooser/calendar-date-gap-keeps-request", calendar_date_selection_keeps_gap_request);
  g_test_add_func ("/date-time-chooser/timezone-gap-keeps-request", time_zone_selection_keeps_gap_request);
  g_test_add_data_func ("/date-time-chooser/pending-date-hour-spin", GINT_TO_POINTER (FALSE), pending_date_popover_correction);
  g_test_add_data_func ("/date-time-chooser/pending-date-period-toggle", GINT_TO_POINTER (TRUE), pending_date_popover_correction);
  g_test_add_data_func ("/date-time-chooser/pending-timezone-hour-spin", GINT_TO_POINTER (FALSE), pending_timezone_popover_correction);
  g_test_add_data_func ("/date-time-chooser/pending-timezone-period-toggle", GINT_TO_POINTER (TRUE), pending_timezone_popover_correction);
  g_test_add_func ("/date-time-chooser/transfer-none-and-12h-caseless", get_date_time_is_transfer_none_and_parses_12h_caseless);
  return g_test_run ();
}
