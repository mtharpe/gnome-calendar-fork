/* test-agenda-view.c
 *
 * The agenda view owns its days model; destroying the view must release it.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>

#include "gcal-agenda-view.h"
#include "gcal-agenda-view-day.h"
#include "gcal-application.h"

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

static gboolean capture_days;
static GListStore *captured_days;

GListStore *__real_g_list_store_new (GType item_type);
GListStore *
__wrap_g_list_store_new (GType item_type)
{
  GListStore *store = __real_g_list_store_new (item_type);

  if (capture_days && item_type == GCAL_TYPE_AGENDA_VIEW_DAY)
    {
      captured_days = store;
      g_object_add_weak_pointer (G_OBJECT (store), (gpointer *) &captured_days);
    }

  return store;
}

static void
agenda_view_releases_its_days_model (void)
{
  GtkWidget *view;

  capture_days = TRUE;
  view = g_object_new (GCAL_TYPE_AGENDA_VIEW, NULL);
  capture_days = FALSE;

  g_assert_nonnull (captured_days);

  g_object_ref_sink (view);
  g_object_unref (view);
  while (g_main_context_iteration (NULL, FALSE))
    ;

  g_assert_null (captured_days);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/agenda-view/releases-days-model", agenda_view_releases_its_days_model);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
