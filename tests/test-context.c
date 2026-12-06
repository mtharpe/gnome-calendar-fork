/* test-context.c
 *
 * A GcalContext owns its GSettings and search engine; finalize must release
 * both.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <gio/gio.h>

#include "gcal-application.h"
#include "gcal-context.h"
#include "gcal-search-engine.h"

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

/* The test needs the search engine, not a live EDS source registry. */
void __real_gcal_manager_startup (GcalManager *manager);
void
__wrap_gcal_manager_startup (GcalManager *manager)
{
}

/* The settings portal has no owner in the isolation bus; answer its reads. */
static GVariant *
portal_reply (const char *key)
{
  const char *value = g_strcmp0 (key, "week-start-day") == 0 ? "monday" : "24h";

  return g_variant_ref_sink (g_variant_new ("(v)", g_variant_new_string (value)));
}

GVariant *__real_g_dbus_proxy_call_sync (GDBusProxy *, const gchar *, GVariant *, GDBusCallFlags, gint, GCancellable *, GError **);
GVariant *
__wrap_g_dbus_proxy_call_sync (GDBusProxy     *proxy,
                               const gchar    *method,
                               GVariant       *parameters,
                               GDBusCallFlags  flags,
                               gint            timeout,
                               GCancellable   *cancellable,
                               GError        **error)
{
  if (g_strcmp0 (method, "ReadOne") == 0)
    {
      const gchar *namespace_name = NULL;
      const gchar *key = NULL;

      g_variant_get (parameters, "(&s&s)", &namespace_name, &key);
      return portal_reply (key);
    }

  return __real_g_dbus_proxy_call_sync (proxy, method, parameters, flags, timeout, cancellable, error);
}

static void
context_releases_settings_and_search_engine (void)
{
  GcalContext *context = gcal_context_new ();
  GcalSearchEngine *search_engine;
  GSettings *settings;

  gcal_context_startup (context);

  search_engine = gcal_context_get_search_engine (context);
  settings = gcal_context_get_settings (context);
  g_assert_nonnull (search_engine);
  g_assert_nonnull (settings);

  g_object_add_weak_pointer (G_OBJECT (search_engine), (gpointer *) &search_engine);
  g_object_add_weak_pointer (G_OBJECT (settings), (gpointer *) &settings);

  /* Startup queued recovery with a reference on the context. */
  for (gint64 deadline = g_get_monotonic_time () + 400 * G_TIME_SPAN_MILLISECOND;
       g_get_monotonic_time () < deadline;)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  g_object_unref (context);

  g_assert_null (search_engine);
  g_assert_null (settings);
}

int
main (int argc, char **argv)
{
  int status;

  g_test_init (&argc, &argv, NULL);

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/context/releases-settings-and-search-engine",
                   context_releases_settings_and_search_engine);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
