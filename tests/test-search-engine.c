/* test-search-engine.c
 *
 * Every search must replace the previous timeline subscriber instead of
 * leaving a stale model in the timeline.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>

#include "gcal-application.h"
#include "gcal-manager.h"
#include "gcal-search-engine.h"
#include "gcal-timeline.h"
#include "gcal-timeline-subscriber.h"

static guint added, removed;
static GString *ops_order;

void __real_gcal_timeline_add_subscriber (GcalTimeline *, GcalTimelineSubscriber *);
void
__wrap_gcal_timeline_add_subscriber (GcalTimeline *timeline, GcalTimelineSubscriber *subscriber)
{
  added++;
  if (ops_order)
    g_string_append_c (ops_order, 'A');
  __real_gcal_timeline_add_subscriber (timeline, subscriber);
}

void __real_gcal_timeline_remove_subscriber (GcalTimeline *, GcalTimelineSubscriber *);
void
__wrap_gcal_timeline_remove_subscriber (GcalTimeline *timeline, GcalTimelineSubscriber *subscriber)
{
  removed++;
  if (ops_order)
    g_string_append_c (ops_order, 'R');
  __real_gcal_timeline_remove_subscriber (timeline, subscriber);
}

/* The engine attaches to the default application's context and manager. */
static GcalManager *test_manager;

GcalManager *__real_gcal_context_get_manager (GcalContext *context);
GcalManager *
__wrap_gcal_context_get_manager (GcalContext *context)
{
  if (!test_manager)
    test_manager = gcal_manager_new ();

  return test_manager;
}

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

static void
search_replaces_its_subscriber (void)
{
  g_autoptr (GcalSearchEngine) engine = gcal_search_engine_new ();

  ops_order = g_string_new (NULL);
  gcal_search_engine_search (engine, "one", NULL, NULL, NULL);
  gcal_search_engine_search (engine, "two", NULL, NULL, NULL);

  g_assert_cmpuint (added, ==, 2);
  g_assert_cmpuint (removed, ==, 1);
  /* The second subscriber is added before the first is removed so the timeline
   * range never collapses to empty in between. */
  g_assert_cmpstr (ops_order->str, ==, "AAR");
  g_string_free (ops_order, TRUE);
  ops_order = NULL;
}

int
main (int argc, char **argv)
{
  int status;

  g_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/search-engine/replaces-subscriber", search_replaces_its_subscriber);

  status = g_test_run ();
  g_application_set_default (NULL);
  g_clear_object (&test_manager);
  return status;
}
