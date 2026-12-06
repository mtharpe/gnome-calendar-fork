/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-workstation.h"
#include <json-glib/json-glib.h>
#include <unistd.h>
static void done (GObject *s, GAsyncResult *r, gpointer p) { *(GAsyncResult **) p = g_object_ref (r); }
static GAsyncResult *wait_result (GAsyncResult **p) { while (!*p) g_main_context_iteration (NULL, TRUE); return g_steal_pointer (p); }
int main (int argc, char **argv)
{
  if (argc != 2 || (!g_file_test ("/run/.containerenv", G_FILE_TEST_EXISTS) && !g_file_test ("/.dockerenv", G_FILE_TEST_EXISTS))) return 2;
  g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  if (!bus) return 1;
  g_autoptr (GVariant) reply = g_dbus_connection_call_sync (bus, "org.gnome.OnlineAccounts", "/org/gnome/OnlineAccounts", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL, G_VARIANT_TYPE ("(a{oa{sa{sv}}})"), 0, 30000, NULL, NULL);
  if (!reply) return 1;
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  g_autoptr (GcalConferenceWorkstation) auth = gcal_conference_workstation_new (http, bus);
  g_autoptr (JsonArray) reports = json_array_new ();
  g_autoptr (GVariant) objects = g_variant_get_child_value (reply, 0);
  GVariantIter iter;
  const char *path;
  GVariant *interfaces;
  guint verified = 0;
  g_variant_iter_init (&iter, objects);
  while (g_variant_iter_next (&iter, "{&o@a{sa{sv}}}", &path, &interfaces))
    {
      g_autoptr (GVariant) entries = interfaces;
      g_autoptr (GVariant) account = g_variant_lookup_value (entries, "org.gnome.OnlineAccounts.Account", G_VARIANT_TYPE_VARDICT);
      const char *id = NULL, *type = NULL;
      if (!account || !g_variant_lookup (account, "Id", "&s", &id) || !g_variant_lookup (account, "ProviderType", "&s", &type)) continue;
      const char *provider = g_str_equal (type, "google") ? "meet" : g_str_equal (type, "ms_graph") ? "teams" : NULL;
      if (!provider) continue;
      g_autofree char *key = g_strconcat ("goa:", id, NULL);
      g_autofree char *uuid = g_uuid_string_random ();
      GAsyncResult *pending = NULL;
      gcal_conference_workstation_connect_async (auth, provider, key, uuid, NULL, NULL, done, &pending);
      g_autoptr (GAsyncResult) result = wait_result (&pending);
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalConferenceConnection) connection = gcal_conference_workstation_connect_finish (auth, result, &error);
      if (!connection)
        { g_print ("%s identity_verified=false error_code=%d\n", provider, error ? error->code : -1); continue; }
      JsonObject *report = json_object_new ();
      json_object_set_string_member (report, "provider", provider);
      json_object_set_string_member (report, "accountKey", key);
      json_object_set_string_member (report, "uuid", uuid);
      json_object_set_string_member (report, "subject", gcal_conference_connection_get_subject (connection));
      json_object_set_string_member (report, "issuer", gcal_conference_connection_get_issuer (connection));
      json_array_add_object_element (reports, report);
      verified++;
      g_print ("%s identity_verified=true\n", provider);
    }
  g_autoptr (JsonNode) root = json_node_new (JSON_NODE_ARRAY);
  json_node_set_array (root, reports);
  g_autofree char *json = json_to_string (root, TRUE);
  if (!g_file_set_contents_full (argv[1], json, -1, G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL)) return 1;
  g_print ("verified_accounts=%u; private identity record saved; no calendar writes\n", verified);
  return 0;
}
