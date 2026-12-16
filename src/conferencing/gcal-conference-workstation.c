/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-workstation.h"
#include <json-glib/json-glib.h>
#include <string.h>

#define GOA_NAME "org.gnome.OnlineAccounts"
#define GOA_ROOT "/org/gnome/OnlineAccounts"
struct _GcalConferenceWorkstation { GObject parent; GcalConferenceHttp *http; GDBusConnection *bus; };
G_DEFINE_FINAL_TYPE (GcalConferenceWorkstation, gcal_conference_workstation, G_TYPE_OBJECT)
typedef struct {
  char *provider, *account, *uuid, *token, *subject, *email, *name;
  GDBusConnection *bus;
  GcalConferenceConnection *existing;
  GcalConferenceHttpRequest *request;
} Call;
static void
call_free (Call *c)
{
  g_free (c->provider); g_free (c->account); g_free (c->uuid);
  if (c->token) { explicit_bzero (c->token, strlen (c->token)); g_free (c->token); }
  g_free (c->subject); g_free (c->email); g_free (c->name);
  g_clear_object (&c->bus); g_clear_object (&c->existing);
  g_clear_pointer (&c->request, gcal_conference_http_request_unref);
  g_free (c);
}
static void finalize (GObject *o)
{
  GcalConferenceWorkstation *self = GCAL_CONFERENCE_WORKSTATION (o);
  g_clear_object (&self->http); g_clear_object (&self->bus);
  G_OBJECT_CLASS (gcal_conference_workstation_parent_class)->finalize (o);
}
static void gcal_conference_workstation_class_init (GcalConferenceWorkstationClass *c) { G_OBJECT_CLASS (c)->finalize = finalize; }
static void gcal_conference_workstation_init (GcalConferenceWorkstation *s) {}
GcalConferenceWorkstation *gcal_conference_workstation_new (GcalConferenceHttp *http, GDBusConnection *bus)
{
  GcalConferenceWorkstation *self = g_object_new (GCAL_TYPE_CONFERENCE_WORKSTATION, NULL);
  self->http = g_object_ref (http); self->bus = bus ? g_object_ref (bus) : NULL;
  return self;
}
static void reject (GTask *task, GcalConferenceError code, const char *message) { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "%s", message); }
static const char *string (JsonObject *object, const char *key)
{
  JsonNode *n = object ? json_object_get_member (object, key) : NULL;
  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_STRING ? json_node_get_string (n) : NULL;
}
static JsonObject *parse (GcalConferenceHttpResponse *response, JsonParser *parser)
{
  if (!response || gcal_conference_http_response_get_status (response) != 200) return NULL;
  gsize size;
  const char *bytes = g_bytes_get_data (gcal_conference_http_response_get_body (response), &size);
  if (size > 1024 * 1024 || !json_parser_load_from_data (parser, bytes, size, NULL)) return NULL;
  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root)) return NULL;
  return json_node_get_object (root);
}
static void on_sent (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  GcalConferenceHttpResponse *response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  if (response) g_task_return_pointer (task, response, (GDestroyNotify) gcal_conference_http_response_free);
  else g_task_return_error (task, g_steal_pointer (&error));
}
static void
verified (GTask *task, const char *issuer)
{
  Call *c = g_task_get_task_data (task);
  GcalConferenceWorkstation *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (c->uuid, c->provider, c->subject, issuer, c->email ? c->email : "", c->name ? c->name : "", &error);
  if (!connection) { reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Workstation sign-in did not return a supported identity"); return; }
  if (c->existing && (g_strcmp0 (c->subject, gcal_conference_connection_get_subject (c->existing)) || g_strcmp0 (issuer, gcal_conference_connection_get_issuer (c->existing))))
    { reject (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "The workstation account's user or organization changed"); return; }
  if (!c->request) { g_task_return_pointer (task, g_steal_pointer (&connection), g_object_unref); return; }
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new_conditional (gcal_conference_http_request_get_method (c->request), gcal_conference_http_request_get_uri (c->request), c->token,
    gcal_conference_http_request_get_content_type (c->request), gcal_conference_http_request_get_body (c->request), gcal_conference_http_request_get_if_match (c->request), &error);
  if (!request) { g_task_return_error (task, g_steal_pointer (&error)); return; }
  gcal_conference_http_send_async (self->http, request, g_task_get_cancellable (task), on_sent, g_object_ref (task));
}
static void
on_organization (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  if (!response)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_task_return_error (task, g_steal_pointer (&error));
      else
        reject (task, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, "Could not verify workstation organization");
      return;
    }
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *object = parse (response, parser);
  JsonNode *node = object ? json_object_get_member (object, "value") : NULL;
  JsonArray *array = node && JSON_NODE_HOLDS_ARRAY (node) ? json_node_get_array (node) : NULL;
  JsonNode *item = array && json_array_get_length (array) == 1 ? json_array_get_element (array, 0) : NULL;
  const char *tenant = item && JSON_NODE_HOLDS_OBJECT (item) ? string (json_node_get_object (item), "id") : NULL;
  if (!tenant || !g_uuid_string_is_valid (tenant) || !g_ascii_strcasecmp (tenant, "9188040d-6c67-4c5b-b112-36a304b66dad"))
    { reject (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Microsoft did not confirm a supported work or school organization"); return; }
  g_autofree char *lower = g_ascii_strdown (tenant, -1);
  g_autofree char *issuer = g_strdup_printf ("https://login.microsoftonline.com/%s/v2.0", lower);
  verified (task, issuer);
}
static void
on_identity (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Call *c = g_task_get_task_data (task);
  GcalConferenceWorkstation *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  if (!response)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_task_return_error (task, g_steal_pointer (&error));
      else
        reject (task, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, "Could not verify workstation account identity");
      return;
    }
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *object = parse (response, parser);
  const char *subject = string (object, "id");
  gboolean google = g_str_equal (c->provider, "meet");
  gboolean valid = subject && *subject && (google ? strlen (subject) <= 128 && strspn (subject, "0123456789") == strlen (subject) : g_uuid_string_is_valid (subject));
  if (!valid) { reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Sign into this calendar account in Online Accounts"); return; }
  c->subject = google ? g_strdup (subject) : g_ascii_strdown (subject, -1);
  c->email = g_strdup (string (object, google ? "email" : "mail"));
  if (!google && !c->email) c->email = g_strdup (string (object, "userPrincipalName"));
  c->name = g_strdup (string (object, google ? "name" : "displayName"));
  if (google) { verified (task, "https://accounts.google.com"); return; }
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new ("GET", "https://graph.microsoft.com/v1.0/organization?$select=id", c->token, NULL, NULL, NULL);
  if (!request) { reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Workstation sign-in returned an invalid access token"); return; }
  gcal_conference_http_send_async (self->http, request, g_task_get_cancellable (task), on_organization, g_object_ref (task));
}
static void
on_token (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Call *c = g_task_get_task_data (task);
  GcalConferenceWorkstation *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (!reply && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    { g_task_return_error (task, g_steal_pointer (&error)); return; }
  const char *token = NULL;
  gint expires = 0;
  if (reply) g_variant_get (reply, "(&si)", &token, &expires);
  if (!token || !*token || expires <= 0) { reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Reconnect this account in Online Accounts"); return; }
  c->token = g_strdup (token);
  const char *uri = g_str_equal (c->provider, "meet") ? "https://www.googleapis.com/oauth2/v2/userinfo" : "https://graph.microsoft.com/v1.0/me?$select=id,mail,userPrincipalName,displayName";
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new ("GET", uri, c->token, NULL, NULL, NULL);
  if (!request) { reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Workstation sign-in returned an invalid access token"); return; }
  gcal_conference_http_send_async (self->http, request, g_task_get_cancellable (task), on_identity, g_object_ref (task));
}
static void
on_accounts (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Call *c = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (!reply && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    { g_task_return_error (task, g_steal_pointer (&error)); return; }
  g_autofree char *found = NULL;
  if (reply)
    {
      g_autoptr (GVariant) objects = g_variant_get_child_value (reply, 0);
      GVariantIter iter;
      const char *path;
      GVariant *interfaces;
      g_variant_iter_init (&iter, objects);
      while (g_variant_iter_next (&iter, "{&o@a{sa{sv}}}", &path, &interfaces))
        {
          g_autoptr (GVariant) entries = interfaces;
          g_autoptr (GVariant) account = g_variant_lookup_value (entries, "org.gnome.OnlineAccounts.Account", G_VARIANT_TYPE_VARDICT);
          g_autoptr (GVariant) oauth = g_variant_lookup_value (entries, "org.gnome.OnlineAccounts.OAuth2Based", G_VARIANT_TYPE_VARDICT);
          g_autoptr (GVariant) calendar = g_variant_lookup_value (entries, "org.gnome.OnlineAccounts.Calendar", G_VARIANT_TYPE_VARDICT);
          const char *id = NULL, *provider = NULL;
          gboolean disabled = TRUE;
          if (!account || !g_variant_lookup (account, "Id", "&s", &id) || g_strcmp0 (id, c->account + 4)) continue;
          if (found) { reject (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Workstation account ID is ambiguous"); return; }
          if (!oauth || !calendar || !g_variant_lookup (account, "ProviderType", "&s", &provider) ||
              g_strcmp0 (provider, g_str_equal (c->provider, "meet") ? "google" : "ms_graph") ||
              !g_variant_lookup (account, "CalendarDisabled", "b", &disabled) || disabled)
            { reject (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Enable Calendar for the matching Google or Microsoft account in Online Accounts"); return; }
          found = g_strdup (path);
        }
    }
  if (!found) { reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "This calendar's workstation account is unavailable"); return; }
  g_dbus_connection_call (c->bus, GOA_NAME, found, "org.gnome.OnlineAccounts.OAuth2Based", "GetAccessToken", NULL, G_VARIANT_TYPE ("(si)"), G_DBUS_CALL_FLAGS_NONE, 30000,
                          g_task_get_cancellable (task), on_token, g_object_ref (task));
}
static void get_accounts (GTask *task)
{
  Call *c = g_task_get_task_data (task);
  g_dbus_connection_call (c->bus, GOA_NAME, GOA_ROOT, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL, G_VARIANT_TYPE ("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 30000,
                          g_task_get_cancellable (task), on_accounts, g_object_ref (task));
}
static void on_bus (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Call *c = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  c->bus = g_bus_get_finish (result, &error);
  if (c->bus) get_accounts (task);
  else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) g_task_return_error (task, g_steal_pointer (&error));
  else reject (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Online Accounts is unavailable");
}
static gboolean allowed_request (const char *provider, GcalConferenceHttpRequest *request)
{
  const char *raw_uri = gcal_conference_http_request_get_uri (request);
  g_autoptr (GUri) uri = raw_uri ? g_uri_parse (raw_uri, G_URI_FLAGS_ENCODED, NULL) : NULL;
  const char *host = uri ? g_uri_get_host (uri) : NULL;
  const char *path = uri ? g_uri_get_path (uri) : NULL;
  if (!uri || !host || !*host || g_strcmp0 (g_uri_get_scheme (uri), "https") || g_uri_get_port (uri) > 0 || g_uri_get_fragment (uri) || g_uri_get_userinfo (uri) || !path) return FALSE;
  /* Check the raw path before GUri dot-segment normalization strips /./ or /../. */
  const char *authority = strstr (raw_uri, "://");
  const char *raw_path_start = authority ? strchr (authority + 3, '/') : NULL;
  if (!raw_path_start) return FALSE;
  const char *raw_path_end = strpbrk (raw_path_start, "?#");
  g_autofree char *raw_path = raw_path_end ? g_strndup (raw_path_start, raw_path_end - raw_path_start) : g_strdup (raw_path_start);
  g_autofree char *lower_raw = g_ascii_strdown (raw_path, -1);
  g_autofree char *lower_path = g_ascii_strdown (path, -1);
  if (strstr (lower_raw, "//") || strstr (lower_raw, "/./") || strstr (lower_raw, "/../") ||
      g_str_has_suffix (lower_raw, "/.") || g_str_has_suffix (lower_raw, "/..") ||
      strstr (lower_raw, "%2f") || strstr (lower_raw, "%2e") || strstr (lower_raw, "%5c") ||
      strchr (lower_raw, '\\') ||
      strstr (lower_path, "//") || strstr (lower_path, "/./") || strstr (lower_path, "/../") ||
      g_str_has_suffix (lower_path, "/.") || g_str_has_suffix (lower_path, "/..") ||
      strstr (lower_path, "%2f") || strstr (lower_path, "%2e") || strstr (lower_path, "%5c") ||
      strchr (lower_path, '\\'))
    return FALSE;
  if (g_str_equal (provider, "meet")) return !g_ascii_strcasecmp (host, "www.googleapis.com") &&
    (g_str_has_prefix (path, "/calendar/v3/calendars/") ||
     (g_str_equal (gcal_conference_http_request_get_method (request), "GET") &&
      (g_str_has_prefix (path, "/calendar/v3/users/me/calendarList/") || g_str_equal (path, "/calendar/v3/users/me/calendarList"))));
  return !g_ascii_strcasecmp (host, "graph.microsoft.com") &&
    (g_str_has_prefix (path, "/v1.0/me/calendars/") ||
     (g_str_equal (gcal_conference_http_request_get_method (request), "GET") && g_str_equal (path, "/v1.0/me/calendars")) ||
     g_str_has_prefix (path, "/v1.0/me/events/") || g_str_equal (path, "/v1.0/me/events") || g_str_equal (path, "/v1.0/me/calendar"));
}
static void start (GcalConferenceWorkstation *self, const char *provider, const char *account, const char *uuid, GcalConferenceConnection *existing, GcalConferenceHttpRequest *request, gpointer tag, GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, cb, data);
  g_task_set_source_tag (task, tag); g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task)) return;
  if ((!g_str_equal (provider, "meet") && !g_str_equal (provider, "teams")) || !account || !g_str_has_prefix (account, "goa:") || !account[4] ||
      !uuid || !g_uuid_string_is_valid (uuid) || (request && !allowed_request (provider, request)))
    { reject (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Choose the matching calendar's workstation account"); return; }
  Call *c = g_new0 (Call, 1);
  c->provider = g_strdup (provider); c->account = g_strdup (account); c->uuid = g_strdup (uuid);
  c->existing = existing ? g_object_ref (existing) : NULL;
  c->request = request ? gcal_conference_http_request_ref (request) : NULL;
  g_task_set_task_data (task, c, (GDestroyNotify) call_free);
  if (self->bus) { c->bus = g_object_ref (self->bus); get_accounts (task); }
  else g_bus_get (G_BUS_TYPE_SESSION, cancel, on_bus, g_object_ref (task));
}
void gcal_conference_workstation_connect_async (GcalConferenceWorkstation *s, const char *p, const char *a, const char *u, GcalConferenceConnection *e, GCancellable *c, GAsyncReadyCallback cb, gpointer d)
{ start (s, p, a, u, e, NULL, gcal_conference_workstation_connect_async, c, cb, d); }
GcalConferenceConnection *gcal_conference_workstation_connect_finish (GcalConferenceWorkstation *s, GAsyncResult *r, GError **e)
{ g_return_val_if_fail (g_task_is_valid (r, s) && g_async_result_is_tagged (r, gcal_conference_workstation_connect_async), NULL); return g_task_propagate_pointer (G_TASK (r), e); }
void gcal_conference_workstation_send_async (GcalConferenceWorkstation *s, GcalConferenceConnection *c, const char *a, GcalConferenceHttpRequest *r, GCancellable *x, GAsyncReadyCallback cb, gpointer d)
{ start (s, gcal_conference_connection_get_provider (c), a, gcal_conference_connection_get_uuid (c), c, r, gcal_conference_workstation_send_async, x, cb, d); }
GcalConferenceHttpResponse *gcal_conference_workstation_send_finish (GcalConferenceWorkstation *s, GAsyncResult *r, GError **e)
{ g_return_val_if_fail (g_task_is_valid (r, s) && g_async_result_is_tagged (r, gcal_conference_workstation_send_async), NULL); return g_task_propagate_pointer (G_TASK (r), e); }
