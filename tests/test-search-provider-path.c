/* test-search-provider-path.c
 *
 * GNOME Shell calls the search provider named in the installed
 * <app-id>.search-provider.ini. Its bus name, desktop ID and object path must
 * be the ones the running application exports, for every identity the build
 * can produce: public, private drop-in and development (#73).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "config.h"

#include <adwaita.h>
#include <string.h>

#include "gcal-application.h"

#define SHELL_GROUP "Shell Search Provider"
#define SEARCH_INTERFACE "org.gnome.Shell.SearchProvider2"

GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                      const char *name, const char *path, const char *interface,
                                      GCancellable *cancel, GError **error)
{
  if (bus == G_BUS_TYPE_SYSTEM)
    bus = G_BUS_TYPE_SESSION;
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

static char *
ini_value (const char *key)
{
  g_autoptr (GKeyFile) ini = g_key_file_new ();
  g_autoptr (GError) error = NULL;
  char *value;

  g_key_file_load_from_file (ini, SEARCH_PROVIDER_INI, G_KEY_FILE_NONE, &error);
  g_assert_no_error (error);
  value = g_key_file_get_string (ini, SHELL_GROUP, key, &error);
  g_assert_no_error (error);
  return value;
}

/* Introspects @path on @name from a second connection, as GNOME Shell would. */
static gboolean
exports_search_interface (GDBusConnection *client,
                          const char      *name,
                          const char      *path)
{
  g_autoptr (GVariant) reply = NULL;
  g_autoptr (GError) error = NULL;
  const char *xml;

  reply = g_dbus_connection_call_sync (client, name, path, "org.freedesktop.DBus.Introspectable",
                                       "Introspect", NULL, G_VARIANT_TYPE ("(s)"),
                                       G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);
  g_assert_no_error (error);
  g_variant_get (reply, "(&s)", &xml);
  return strstr (xml, "\"" SEARCH_INTERFACE "\"") != NULL;
}

static void
ini_names_this_identity (void)
{
  g_autofree char *bus_name = ini_value ("BusName");
  g_autofree char *desktop_id = ini_value ("DesktopId");
  g_autofree char *object_path = ini_value ("ObjectPath");

  g_assert_cmpstr (bus_name, ==, APPLICATION_ID);
  g_assert_cmpstr (desktop_id, ==, APPLICATION_ID ".desktop");
  g_assert_cmpstr (object_path, ==, SEARCH_PROVIDER_OBJECT_PATH);
  g_assert_true (g_variant_is_object_path (object_path));
}

static void
application_exports_at_ini_path (void)
{
  g_autoptr (GApplication) reference = NULL;
  g_autoptr (GcalApplication) application = NULL;
  g_autoptr (GDBusConnection) connection = NULL;
  g_autoptr (GDBusConnection) client = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree char *object_path = ini_value ("ObjectPath");
  g_autofree char *parent_path = NULL;
  GApplicationClass *klass;

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  client = g_dbus_connection_new_for_address_sync (g_getenv ("DBUS_SESSION_BUS_ADDRESS"),
                                                   G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                   G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                                   NULL, NULL, &error);
  g_assert_no_error (error);

  /* Calendar code finds its context through the default application: make that
   * the GcalApplication, not the reference created below. */
  application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  /* GLib's own object path for APPLICATION_ID, as a registered GApplication gets
   * it. Non-unique: it never owns the bus name, so parallel tests cannot clash. */
  reference = g_application_new (APPLICATION_ID, G_APPLICATION_NON_UNIQUE);
  g_assert_true (g_application_register (reference, NULL, &error));
  g_assert_no_error (error);
  /* Whatever GLib made the default while creating or registering the reference. */
  g_application_set_default (G_APPLICATION (application));
  parent_path = g_strdup (g_application_get_dbus_object_path (reference));
  g_assert_nonnull (parent_path);

  /* Calendar's registration hook, without starting the whole application. */
  klass = G_APPLICATION_GET_CLASS (application);
  g_assert_true (klass->dbus_register (G_APPLICATION (application), connection, parent_path, &error));
  g_assert_no_error (error);

  g_assert_true (exports_search_interface (client, g_dbus_connection_get_unique_name (connection), object_path));

  klass->dbus_unregister (G_APPLICATION (application), connection, parent_path);
  g_assert_false (exports_search_interface (client, g_dbus_connection_get_unique_name (connection), object_path));

  g_application_set_default (NULL);
}

int
main (int argc, char **argv)
{
  /* The suite runs under dbus-run-session (tools/run-sdk-tests.sh). GTestDBus
   * would reset XDG_RUNTIME_DIR and with it the Broadway display. */
  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_test_add_func ("/search-provider-path/ini-names-this-identity", ini_names_this_identity);
  g_test_add_func ("/search-provider-path/application-exports-at-ini-path", application_exports_at_ini_path);

  return g_test_run ();
}
