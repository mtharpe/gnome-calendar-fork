/* test-month-popover.c
 *
 * The month popover owns its date, range and animation; dispose must release
 * all three.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>

#include "gcal-application.h"
#include "gcal-month-popover.h"
#include "gcal-range.h"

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

static gboolean capture_state;
static AdwAnimation *captured_animation;
static GcalRange *captured_range;
static guint range_freed;
static const GDateTime *tracked_date;
static guint date_freed;

AdwAnimation *__real_adw_timed_animation_new (GtkWidget *, double, double, guint, AdwAnimationTarget *);
AdwAnimation *
__wrap_adw_timed_animation_new (GtkWidget         *widget,
                                double             from,
                                double             to,
                                guint              duration,
                                AdwAnimationTarget *target)
{
  AdwAnimation *animation = __real_adw_timed_animation_new (widget, from, to, duration, target);

  if (capture_state)
    {
      captured_animation = animation;
      g_object_add_weak_pointer (G_OBJECT (animation), (gpointer *) &captured_animation);
    }

  return animation;
}

GcalRange *__real_gcal_range_new (GDateTime *, GDateTime *, GcalRangeType);
GcalRange *
__wrap_gcal_range_new (GDateTime     *start,
                       GDateTime     *end,
                       GcalRangeType  type)
{
  GcalRange *range = __real_gcal_range_new (start, end, type);

  if (capture_state)
    captured_range = range;

  return range;
}

void __real_gcal_range_unref (GcalRange *range);
void
__wrap_gcal_range_unref (GcalRange *range)
{
  if (range == captured_range)
    range_freed++;

  __real_gcal_range_unref (range);
}

void __real_g_date_time_unref (GDateTime *datetime);
void
__wrap_g_date_time_unref (GDateTime *datetime)
{
  if (datetime == tracked_date)
    date_freed++;

  __real_g_date_time_unref (datetime);
}

static void
popover_releases_date_range_and_animation (void)
{
  g_autoptr (GDateTime) date = g_date_time_new_utc (2026, 11, 16, 0, 0, 0);
  GtkWidget *popover;

  captured_animation = NULL;
  captured_range = NULL;
  range_freed = 0;
  date_freed = 0;

  capture_state = TRUE;
  popover = gcal_month_popover_new ();
  gcal_month_popover_set_date (GCAL_MONTH_POPOVER (popover), date);
  capture_state = FALSE;

  g_assert_nonnull (captured_animation);
  g_assert_nonnull (captured_range);

  tracked_date = gcal_month_popover_get_date (GCAL_MONTH_POPOVER (popover));
  g_assert_nonnull (tracked_date);

  g_object_ref_sink (popover);
  g_object_unref (popover);

  g_assert_null (captured_animation);
  g_assert_cmpuint (range_freed, ==, 1);
  g_assert_cmpuint (date_freed, ==, 1);

  tracked_date = NULL;
  captured_range = NULL;
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/month-popover/releases-date-range-animation",
                   popover_releases_date_range_and_animation);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
