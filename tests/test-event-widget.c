/* test-event-widget.c
 *
 * The month/week event widget is the focus target, and the custom-drawn
 * summary label must expose its text to assistive technology.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define G_LOG_DOMAIN "GcalEventWidgetTest"

#include <adwaita.h>
#include <libecal/libecal.h>

#include "gcal-application.h"
#include "gcal-event-widget.h"
#include "gcal-event-widget-pool.h"
#include "gcal-fading-label.h"
#include "gcal-month-view-row.h"
#include "gcal-range.h"
#include "gcal-stub-calendar.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define EVENT_ICS "BEGIN:VEVENT\nUID:widget@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Team sync\nEND:VEVENT\n"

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

static guint event_widget_measures;

/* The fading label owns its text string; finalize must release it. */
static const gchar *tracked_text;
static guint tracked_text_freed;

void __real_g_free (gpointer data);
void
__wrap_g_free (gpointer data)
{
  if (data && data == tracked_text)
    tracked_text_freed++;

  __real_g_free (data);
}

void __real_gtk_widget_measure (GtkWidget *widget, GtkOrientation orientation, int for_size,
                                int *minimum, int *natural, int *minimum_baseline, int *natural_baseline);
void
__wrap_gtk_widget_measure (GtkWidget *widget, GtkOrientation orientation, int for_size,
                           int *minimum, int *natural, int *minimum_baseline, int *natural_baseline)
{
  if (GCAL_IS_EVENT_WIDGET (widget))
    event_widget_measures++;

  __real_gtk_widget_measure (widget, orientation, for_size, minimum, natural, minimum_baseline, natural_baseline);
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
fading_label_releases_its_text (void)
{
  GtkWidget *label = g_object_new (GCAL_TYPE_FADING_LABEL, NULL);
  const gchar *text;

  g_object_set (label, "text", "Some long title", NULL);
  text = gcal_fading_label_get_text (GCAL_FADING_LABEL (label));
  g_assert_nonnull (text);

  tracked_text = text;
  tracked_text_freed = 0;

  g_object_ref_sink (label);
  g_object_unref (label);

  g_assert_cmpuint (tracked_text_freed, ==, 1);
  tracked_text = NULL;
}

static void
event_widget_has_accessible_name (void)
{
  g_autoptr (GcalEvent) event = make_event ();
  GtkWidget *window = gtk_window_new ();
  GtkWidget *widget = gcal_event_widget_new (event);

  g_assert_nonnull (widget);
  gtk_window_set_child (GTK_WINDOW (window), widget);
  gtk_window_present (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;

  gtk_test_accessible_assert_role (widget, GTK_ACCESSIBLE_ROLE_TOGGLE_BUTTON);
  gtk_test_accessible_assert_property (widget, GTK_ACCESSIBLE_PROPERTY_LABEL, "Team sync", NULL);

  gtk_window_destroy (GTK_WINDOW (window));
}

static void
fading_label_is_a_label (void)
{
  GtkWidget *window = gtk_window_new ();
  GtkWidget *label = g_object_new (GCAL_TYPE_FADING_LABEL, NULL);

  gcal_fading_label_set_text (GCAL_FADING_LABEL (label), "Standup");
  gtk_window_set_child (GTK_WINDOW (window), label);
  gtk_window_present (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;

  gtk_test_accessible_assert_role (label, GTK_ACCESSIBLE_ROLE_LABEL);
  gtk_test_accessible_assert_property (label, GTK_ACCESSIBLE_PROPERTY_LABEL, "Standup", NULL);

  gtk_window_destroy (GTK_WINDOW (window));
}

static void
event_tooltip_is_built_lazily (void)
{
  g_autoptr (GcalEvent) event = make_event ();
  GtkWidget *window = gtk_window_new ();
  GtkWidget *widget = gcal_event_widget_new (event);

  gtk_window_set_child (GTK_WINDOW (window), widget);
  gtk_window_present (GTK_WINDOW (window));
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_true (gtk_widget_get_has_tooltip (widget));
  /* The tooltip is formatted on demand, not while populating the view. */
  g_assert_null (gtk_widget_get_tooltip_markup (widget));

  gtk_window_destroy (GTK_WINDOW (window));
}

static void
month_row_does_not_remeasure_events (void)
{
  g_autoptr (GcalEvent) event = make_event ();
  g_autoptr (GListStore) model = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalEventWidgetPool) pool = gcal_event_widget_pool_new ();
  g_autoptr (GDateTime) start = g_date_time_new_utc (2026, 11, 15, 0, 0, 0);
  g_autoptr (GDateTime) end = g_date_time_new_utc (2026, 11, 22, 0, 0, 0);
  g_autoptr (GcalRange) range = gcal_range_new (start, end, GCAL_RANGE_DEFAULT);
  GtkWidget *window = gtk_window_new ();
  GtkWidget *row = gcal_month_view_row_new (pool);

  g_list_store_append (model, event);
  gcal_month_view_row_set_range (GCAL_MONTH_VIEW_ROW (row), range);
  gcal_month_view_row_set_model (GCAL_MONTH_VIEW_ROW (row), G_LIST_MODEL (model));
  gtk_window_set_child (GTK_WINDOW (window), row);
  gtk_window_set_default_size (GTK_WINDOW (window), 800, 600);
  gtk_window_present (GTK_WINDOW (window));
  gtk_test_widget_wait_for_draw (row);

  /* A same-size allocation must reuse the measured block heights. */
  event_widget_measures = 0;
  gtk_widget_queue_allocate (row);
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_cmpuint (event_widget_measures, ==, 0);

  gtk_window_destroy (GTK_WINDOW (window));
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
event_widget_tooltip_utf8_location_and_rtl_12h (void)
{
  /* Multibyte UTF-8 URL: 31 chars (<= 35) but 37 bytes (> 35). Must not crash
   * or truncate prematurely, and must remain valid UTF-8. */
  g_autoptr (GcalEvent) short_utf8 = make_event_from_ics (
    "BEGIN:VEVENT\nUID:utf8-short@example\nDTSTAMP:20261101T000000Z\n"
    "DTSTART:20261120T100500Z\nDTEND:20261120T112000Z\n"
    "SUMMARY:Cafe\nLOCATION:https://example.org/caf\xc3\xa9-\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\nEND:VEVENT\n");
  g_autoptr (GcalEvent) long_utf8 = make_event_from_ics (
    "BEGIN:VEVENT\nUID:utf8-long@example\nDTSTAMP:20261101T000000Z\n"
    "DTSTART:20261120T100500Z\nDTEND:20261120T112000Z\n"
    "SUMMARY:Long Cafe\nLOCATION:https://example.org/caf\xc3\xa9-room-with-very-long-name-\xc3\xa9\xc3\xa9\nEND:VEVENT\n");
  GtkWidget *widget = g_object_ref_sink (gcal_event_widget_new (short_utf8));
  g_autofree gchar *markup = gcal_event_widget_dup_tooltip_markup (GCAL_EVENT_WIDGET (widget), GCAL_TIME_FORMAT_24H);

  g_assert_nonnull (markup);
  g_assert_true (g_utf8_validate (markup, -1, NULL));
  g_assert_nonnull (strstr (markup, "https://example.org/caf\xc3\xa9-\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"));
  g_clear_pointer (&markup, g_free);

  gcal_event_widget_set_event (GCAL_EVENT_WIDGET (widget), long_utf8);
  markup = gcal_event_widget_dup_tooltip_markup (GCAL_EVENT_WIDGET (widget), GCAL_TIME_FORMAT_24H);
  g_assert_nonnull (markup);
  g_assert_true (g_utf8_validate (markup, -1, NULL));
  g_assert_nonnull (strstr (markup, "\xe2\x80\xa6"));
  g_clear_pointer (&markup, g_free);

  /* RTL 12-hour tooltip must format %I:%M (hour:minute), not %M:%I. */
  {
    g_autoptr (GDateTime) local_start = g_date_time_to_local (gcal_event_get_date_start (short_utf8));
    g_autofree gchar *expected_hm = g_date_time_format (local_start, "%I:%M");
    g_autofree gchar *wrong_mh = g_date_time_format (local_start, "%M:%I");

    gtk_widget_set_direction (widget, GTK_TEXT_DIR_RTL);
    gcal_event_widget_set_event (GCAL_EVENT_WIDGET (widget), short_utf8);

    markup = gcal_event_widget_dup_tooltip_markup (GCAL_EVENT_WIDGET (widget), GCAL_TIME_FORMAT_12H);
    g_assert_nonnull (markup);
    g_assert_nonnull (strstr (markup, expected_hm));
    if (g_strcmp0 (expected_hm, wrong_mh) != 0)
      g_assert_null (strstr (markup, wrong_mh));
  }

  g_object_unref (widget);
}

static void
month_row_get_cell_at_x_clamps_bounds (void)
{
  g_autoptr (GcalEventWidgetPool) pool = gcal_event_widget_pool_new ();
  GtkWidget *window = gtk_window_new ();
  GtkWidget *row = gcal_month_view_row_new (pool);
  gint width;

  /* Unallocated row (width == 0) must return NULL safely. */
  g_assert_null (gcal_month_view_row_get_cell_at_x (GCAL_MONTH_VIEW_ROW (row), 0.0));

  gtk_window_set_child (GTK_WINDOW (window), row);
  gtk_window_set_default_size (GTK_WINDOW (window), 700, 120);
  gtk_window_present (GTK_WINDOW (window));
  gtk_test_widget_wait_for_draw (row);

  width = gtk_widget_get_width (row);
  g_assert_cmpint (width, >, 0);
  g_assert_null (gcal_month_view_row_get_cell_at_x (GCAL_MONTH_VIEW_ROW (row), -1.0));
  g_assert_null (gcal_month_view_row_get_cell_at_x (GCAL_MONTH_VIEW_ROW (row), (gdouble) width));
  g_assert_nonnull (gcal_month_view_row_get_cell_at_x (GCAL_MONTH_VIEW_ROW (row), (gdouble) width - 0.5));

  gtk_window_destroy (GTK_WINDOW (window));
}

static GcalEvent *
make_invite_event (const gchar *organizer,
                   const gchar *partstat)
{
  g_autoptr (ESource) source = e_source_new_with_uid ("work-cal", NULL, NULL);
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (ECalComponent) component = NULL;
  g_autofree gchar *ics = g_strdup_printf (
    "BEGIN:VEVENT\nUID:rsvp@example\nDTSTAMP:20261101T000000Z\n"
    "DTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Design Review\n"
    "ORGANIZER:mailto:%s\n"
    "ATTENDEE;PARTSTAT=%s;RSVP=TRUE:mailto:me@work.example\n"
    "END:VEVENT\n",
    organizer, partstat);

  e_source_authentication_set_user (e_source_get_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION),
                                    "me@work.example");
  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL, "source", source, NULL);
  component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (calendar);
  g_assert_nonnull (component);
  return gcal_event_new (calendar, component, NULL);
}

static void
event_widget_invitation_css_classes (void)
{
  g_autoptr (GcalEvent) pending = make_invite_event ("boss@work.example", "NEEDS-ACTION");
  g_autoptr (GcalEvent) tentative = make_invite_event ("boss@work.example", "TENTATIVE");
  g_autoptr (GcalEvent) accepted = make_invite_event ("boss@work.example", "ACCEPTED");
  g_autoptr (GcalEvent) declined = make_invite_event ("boss@work.example", "DECLINED");
  g_autoptr (GcalEvent) own_event = make_invite_event ("me@work.example", "NEEDS-ACTION");
  GtkWidget *widget = g_object_ref_sink (gcal_event_widget_new (pending));
  g_autofree gchar *tooltip = NULL;

  g_assert_true (gtk_widget_has_css_class (widget, "invite-pending"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-tentative"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-declined"));
  tooltip = gcal_event_widget_dup_tooltip_markup (GCAL_EVENT_WIDGET (widget), GCAL_TIME_FORMAT_24H);
  g_assert_nonnull (strstr (tooltip, "Awaiting your response"));
  g_clear_pointer (&tooltip, g_free);

  gcal_event_widget_set_event (GCAL_EVENT_WIDGET (widget), tentative);
  g_assert_false (gtk_widget_has_css_class (widget, "invite-pending"));
  g_assert_true (gtk_widget_has_css_class (widget, "invite-tentative"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-declined"));
  tooltip = gcal_event_widget_dup_tooltip_markup (GCAL_EVENT_WIDGET (widget), GCAL_TIME_FORMAT_24H);
  g_assert_nonnull (strstr (tooltip, "Maybe"));
  g_clear_pointer (&tooltip, g_free);

  gcal_event_widget_set_event (GCAL_EVENT_WIDGET (widget), accepted);
  g_assert_false (gtk_widget_has_css_class (widget, "invite-pending"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-tentative"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-declined"));

  gcal_event_widget_set_event (GCAL_EVENT_WIDGET (widget), declined);
  g_assert_false (gtk_widget_has_css_class (widget, "invite-pending"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-tentative"));
  g_assert_true (gtk_widget_has_css_class (widget, "invite-declined"));
  tooltip = gcal_event_widget_dup_tooltip_markup (GCAL_EVENT_WIDGET (widget), GCAL_TIME_FORMAT_24H);
  g_assert_nonnull (strstr (tooltip, "Declined"));
  g_clear_pointer (&tooltip, g_free);

  gcal_event_widget_set_event (GCAL_EVENT_WIDGET (widget), own_event);
  g_assert_false (gtk_widget_has_css_class (widget, "invite-pending"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-tentative"));
  g_assert_false (gtk_widget_has_css_class (widget, "invite-declined"));

  g_object_unref (widget);
}

int
main (int argc, char **argv)
{
  int status;

  /* The shared test runner disables a11y; this test inspects the accessible
   * tree, so use GTK's test AT context. */
  g_setenv ("GTK_A11Y", "test", TRUE);
  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/event-widget/accessible-name", event_widget_has_accessible_name);
  g_test_add_func ("/event-widget/fading-label-role", fading_label_is_a_label);
  g_test_add_func ("/event-widget/fading-label-releases-text", fading_label_releases_its_text);
  g_test_add_func ("/event-widget/tooltip-is-lazy", event_tooltip_is_built_lazily);
  g_test_add_func ("/event-widget/month-row-no-remeasure", month_row_does_not_remeasure_events);
  g_test_add_func ("/event-widget/tooltip-utf8-location-and-rtl-12h", event_widget_tooltip_utf8_location_and_rtl_12h);
  g_test_add_func ("/event-widget/month-row-get-cell-at-x-bounds", month_row_get_cell_at_x_clamps_bounds);
  g_test_add_func ("/event-widget/invitation-css-classes", event_widget_invitation_css_classes);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
