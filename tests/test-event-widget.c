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

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
