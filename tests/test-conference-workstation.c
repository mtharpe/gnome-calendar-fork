/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-workstation.h"
#include <json-glib/json-glib.h>

#define UUID "887a2fba-60a5-4f88-91ce-c1a113f2732b"
typedef struct { GcalConferenceHttp parent; guint writes; gboolean changed; gboolean fail_transport; } TestHttp;
typedef GcalConferenceHttpClass TestHttpClass;
G_DEFINE_TYPE (TestHttp, test_http, GCAL_TYPE_CONFERENCE_HTTP)
static void
send_http (GcalConferenceHttp *http, GcalConferenceHttpRequest *request, GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
  TestHttp *self = (TestHttp *) http;
  g_autoptr (GTask) task = g_task_new (http, cancel, cb, data);
  g_task_set_source_tag (task, gcal_conference_http_send_async);
  if (self->fail_transport)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Transport failure");
      return;
    }
  g_assert_cmpstr (gcal_conference_http_request_get_bearer (request), ==, "fixture-secret");
  const char *uri = gcal_conference_http_request_get_uri (request);
  const char *json = "{}";
  if (g_str_equal (uri, "https://www.googleapis.com/oauth2/v2/userinfo"))
    json = self->changed ? "{\"id\":\"222222\",\"email\":\"second@example.org\"}" : "{\"id\":\"111111\",\"email\":\"first@example.org\",\"name\":\"First\"}";
  else if (g_str_equal (uri, "https://graph.microsoft.com/v1.0/me?$select=id,mail,userPrincipalName,displayName"))
    json = "{\"id\":\"44739b36-d7fb-4c39-a370-e13e888fd78d\",\"mail\":\"person@example.org\",\"displayName\":\"Person\"}";
  else if (g_str_equal (uri, "https://graph.microsoft.com/v1.0/organization?$select=id"))
    json = "{\"value\":[{\"id\":\"d4023924-ab8f-4ed7-a530-e26a4557139a\"}]}";
  else
    {
      g_assert_cmpstr (gcal_conference_http_request_get_method (request), ==, "PATCH");
      g_assert_cmpstr (uri, ==, "https://www.googleapis.com/calendar/v3/calendars/calendar/events/exact-id");
      g_assert_cmpstr (gcal_conference_http_request_get_if_match (request), ==, "\"revision\"");
      self->writes++;
    }
  g_autoptr (GBytes) bytes = g_bytes_new (json, strlen (json));
  g_task_return_pointer (task, gcal_conference_http_response_new (200, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
}
static void test_http_init (TestHttp *self) {}
static void test_http_class_init (TestHttpClass *klass) { klass->send_async = send_http; }
typedef struct { GDBusConnection *bus; GcalConferenceWorkstation *auth; TestHttp *http; guint root_id, token_id, tokens; gboolean disabled; const char *provider; } Fixture;
static void
method (GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name, GVariant *args, GDBusMethodInvocation *invocation, gpointer data)
{
  Fixture *f = data;
  if (g_str_equal (name, "GetAccessToken"))
    {
      f->tokens++;
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(si)", "fixture-secret", 3600));
      return;
    }
  g_assert_cmpstr (name, ==, "GetManagedObjects");
  GVariantBuilder objects, interfaces, properties, empty;
  g_variant_builder_init (&objects, G_VARIANT_TYPE ("a{oa{sa{sv}}}"));
  g_variant_builder_init (&interfaces, G_VARIANT_TYPE ("a{sa{sv}}"));
  g_variant_builder_init (&properties, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&properties, "{sv}", "Id", g_variant_new_string ("123"));
  g_variant_builder_add (&properties, "{sv}", "ProviderType", g_variant_new_string (f->provider));
  g_variant_builder_add (&properties, "{sv}", "CalendarDisabled", g_variant_new_boolean (f->disabled));
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.Account", g_variant_builder_end (&properties));
  g_variant_builder_init (&empty, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.OAuth2Based", g_variant_builder_end (&empty));
  g_variant_builder_init (&empty, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.Calendar", g_variant_builder_end (&empty));
  g_variant_builder_add (&objects, "{o@a{sa{sv}}}", "/org/gnome/OnlineAccounts/Accounts/123", g_variant_builder_end (&interfaces));
  g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@a{oa{sa{sv}}})", g_variant_builder_end (&objects)));
}
static void
setup (Fixture *f, gconstpointer data)
{
  f->provider = "google";
  f->bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  g_assert_nonnull (f->bus);
  g_autoptr (GVariant) reply = g_dbus_connection_call_sync (f->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", g_variant_new ("(su)", "org.gnome.OnlineAccounts", 0), G_VARIANT_TYPE ("(u)"), 0, -1, NULL, NULL);
  g_assert_nonnull (reply);
  guint32 name_reply = 0;
  g_variant_get (reply, "(u)", &name_reply);
  g_assert_true (name_reply == 1 || name_reply == 4);
  const char *xml = "<node><interface name='org.freedesktop.DBus.ObjectManager'><method name='GetManagedObjects'><arg direction='out' type='a{oa{sa{sv}}}'/></method></interface><interface name='org.gnome.OnlineAccounts.OAuth2Based'><method name='GetAccessToken'><arg direction='out' type='s'/><arg direction='out' type='i'/></method></interface></node>";
  g_autoptr (GDBusNodeInfo) info = g_dbus_node_info_new_for_xml (xml, NULL);
  static const GDBusInterfaceVTable vtable = { .method_call = method };
  f->root_id = g_dbus_connection_register_object (f->bus, "/org/gnome/OnlineAccounts", info->interfaces[0], &vtable, f, NULL, NULL);
  f->token_id = g_dbus_connection_register_object (f->bus, "/org/gnome/OnlineAccounts/Accounts/123", info->interfaces[1], &vtable, f, NULL, NULL);
  f->http = g_object_new (test_http_get_type (), NULL);
  f->auth = gcal_conference_workstation_new (GCAL_CONFERENCE_HTTP (f->http), f->bus);
}
static void
teardown (Fixture *f, gconstpointer data)
{
  g_dbus_connection_unregister_object (f->bus, f->root_id);
  g_dbus_connection_unregister_object (f->bus, f->token_id);
  g_clear_object (&f->auth); g_clear_object (&f->http); g_clear_object (&f->bus);
}
static void done (GObject *s, GAsyncResult *r, gpointer p) { *(GAsyncResult **) p = g_object_ref (r); }
static GAsyncResult *wait_result (GAsyncResult **p) { while (!*p) g_main_context_iteration (NULL, TRUE); return g_steal_pointer (p); }
static GcalConferenceConnection *
connect_account (Fixture *f, const char *provider, const char *account, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_workstation_connect_async (f->auth, provider, account, UUID, NULL, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_conference_workstation_connect_finish (f->auth, result, error);
}
static void
google_and_changed_identity (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "meet", "goa:123", &error);
  g_assert_no_error (error);
  g_assert_cmpstr (gcal_conference_connection_get_subject (connection), ==, "111111");
  g_assert_cmpstr (gcal_conference_connection_get_issuer (connection), ==, "https://accounts.google.com");
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new_conditional ("PATCH", "https://www.googleapis.com/calendar/v3/calendars/calendar/events/exact-id", NULL, "application/json", NULL, "\"revision\"", NULL);
  for (int changed = 0; changed < 2; changed++)
    {
      f->http->changed = changed;
      GAsyncResult *pending = NULL;
      gcal_conference_workstation_send_async (f->auth, connection, "goa:123", request, NULL, done, &pending);
      g_autoptr (GAsyncResult) result = wait_result (&pending);
      g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_workstation_send_finish (f->auth, result, &error);
      if (changed)
        { g_assert_null (response); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH); }
      else
        { g_assert_no_error (error); g_assert_nonnull (response); }
    }
  g_assert_cmpuint (f->http->writes, ==, 1);
}
static void
teams_identity (Fixture *f, gconstpointer data)
{
  f->provider = "ms_graph";
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "teams", "goa:123", &error);
  g_assert_no_error (error);
  g_assert_cmpstr (gcal_conference_connection_get_subject (connection), ==, "44739b36-d7fb-4c39-a370-e13e888fd78d");
  g_assert_cmpstr (gcal_conference_connection_get_issuer (connection), ==, "https://login.microsoftonline.com/d4023924-ab8f-4ed7-a530-e26a4557139a/v2.0");
}
static void
reject_unavailable (Fixture *f, gconstpointer data)
{
  int variant = GPOINTER_TO_INT (data);
  f->disabled = variant == 0;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, variant == 1 ? "teams" : "meet", variant == 2 ? "goa:other" : "goa:123", &error);
  g_assert_null (connection);
  g_assert_nonnull (error);
  g_assert_cmpuint (f->tokens, ==, 0);
}
static void
reject_path_traversal_and_errors (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, "meet", "goa:123", &error);
  g_assert_no_error (error);
  const char *bad_uris[] = {
    "https://www.googleapis.com/calendar/v3/calendars/../oauth2/userinfo",
    "https://www.googleapis.com/calendar/v3/calendars/./events",
    "https://www.googleapis.com/calendar/v3/calendars/cal/..",
    "https://www.googleapis.com/calendar/v3/calendars/cal/.",
    "https://www.googleapis.com/calendar/v3/calendars//events",
    "https://www.googleapis.com/calendar/v3/calendars/a%2Fb/events",
    "https://www.googleapis.com/calendar/v3/calendars/%2e%2e/events",
    "https://www.googleapis.com/calendar/v3/calendars/a%5Cb/events",
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad_uris); i++)
    {
      g_autoptr (GcalConferenceHttpRequest) req = gcal_conference_http_request_new ("GET", bad_uris[i], NULL, NULL, NULL, NULL);
      g_assert_nonnull (req);
      GAsyncResult *pending = NULL;
      gcal_conference_workstation_send_async (f->auth, connection, "goa:123", req, NULL, done, &pending);
      g_autoptr (GAsyncResult) res = wait_result (&pending);
      g_assert_null (gcal_conference_workstation_send_finish (f->auth, res, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      g_clear_error (&error);
    }
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_cancellable_cancel (cancel);
  GAsyncResult *pending = NULL;
  gcal_conference_workstation_connect_async (f->auth, "meet", "goa:123", UUID, NULL, cancel, done, &pending);
  g_autoptr (GAsyncResult) res = wait_result (&pending);
  g_assert_null (gcal_conference_workstation_connect_finish (f->auth, res, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  f->http->fail_transport = TRUE;
  g_assert_null (connect_account (f, "meet", "goa:123", &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
}
int main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/workstation/google-identity-rechecked-before-write", Fixture, NULL, setup, google_and_changed_identity, teardown);
  g_test_add ("/workstation/teams-immutable-user-tenant", Fixture, NULL, setup, teams_identity, teardown);
  g_test_add ("/workstation/calendar-disabled", Fixture, GINT_TO_POINTER (0), setup, reject_unavailable, teardown);
  g_test_add ("/workstation/wrong-provider", Fixture, GINT_TO_POINTER (1), setup, reject_unavailable, teardown);
  g_test_add ("/workstation/wrong-account", Fixture, GINT_TO_POINTER (2), setup, reject_unavailable, teardown);
  g_test_add ("/workstation/path-traversal-cancel-transport", Fixture, NULL, setup, reject_path_traversal_and_errors, teardown);
  return g_test_run ();
}
