/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-meet.h"
#include "config.h"
#include "gcal-conference-event.h"
#include <json-glib/json-glib.h>
typedef struct
{
  GObject parent_instance;
  GcalConferenceHttp *http;
  GcalConferenceCredentials *credentials;
  GcalConferenceOAuth *oauth;
  gboolean enabled;
} GcalConferenceMeet;
typedef GObjectClass GcalConferenceMeetClass;
typedef struct
{
  GcalConferenceConnection *connection;
  GcalConferenceResource *resource;
} MeetCall;
static void provider_iface_init (GcalConferenceProviderInterface *iface);
G_DEFINE_TYPE_WITH_CODE (GcalConferenceMeet, gcal_conference_meet, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, provider_iface_init))
static const char *
get_id (GcalConferenceProvider *self)
{
  return "meet";
}
static GcalConferenceCapabilities
get_capabilities (GcalConferenceProvider *self)
{
  return ((GcalConferenceMeet *) self)->enabled ? GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK : 0;
}
static void
call_free (MeetCall *call)
{
  g_clear_object (&call->connection);
  g_clear_pointer (&call->resource, gcal_conference_resource_free);
  g_free (call);
}
static const char *
json_string (JsonObject *object, const char *name)
{
  JsonNode *node = json_object_get_member (object, name);
  return node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING ? json_node_get_string (node) : NULL;
}
static gboolean
valid_space_name (const char *name)
{
  /* Preserve the exact opaque API name, not the human meeting code. There is
   * exactly one non-empty resource segment after the fixed spaces prefix. */
  return name && g_str_has_prefix (name, "spaces/") && name[7] && !strchr (name + 7, '/') &&
         !strchr (name + 7, '?') && !strchr (name + 7, '#') &&
         !g_str_equal (name + 7, ".") && !g_str_equal (name + 7, "..");
}
static void
on_response (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  MeetCall *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_auth_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  if (!response)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR,
                               g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED) ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                               "Google Meet request was not confirmed; reconnect if authorization has expired");
      return;
    }
  guint status = gcal_conference_http_response_get_status (response);
  if (status != 200)
    {
      GcalConferenceError code = status == 401 ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : status == 403                                                                    ? GCAL_CONFERENCE_ERROR_INELIGIBLE
                                                                                   : status >= 500 || status == 408 || status == 409 || (status >= 200 && status < 400) ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME
                                                                                                                                                                        : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "Google Meet returned HTTP %u", status);
      return;
    }
  GBytes *body = gcal_conference_http_response_get_body (response);
  gsize size;
  const char *bytes = g_bytes_get_data (body, &size);
  g_autoptr (JsonParser) parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, bytes, size, NULL))
    goto invalid;
  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    goto invalid;
  JsonObject *object = json_node_get_object (root);
  const char *name = json_string (object, "name");
  const char *uri = json_string (object, "meetingUri");
  if (!valid_space_name (name) || (call->resource && g_strcmp0 (name, call->resource->remote_id)) ||
      !uri || !gcal_conference_event_validate_join_uri ("meet", uri))
    goto invalid;
  GcalConferenceResource *resource = gcal_conference_resource_new ("meet", gcal_conference_connection_get_uuid (call->connection),
                                                                   gcal_conference_connection_get_subject (call->connection), gcal_conference_connection_get_issuer (call->connection), name, uri, NULL);
  resource->capabilities = get_capabilities (g_task_get_source_object (task));
  g_task_return_pointer (task, resource, (GDestroyNotify) gcal_conference_resource_free);
  return;
invalid:
  g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Google Meet did not confirm a valid space");
}
static void
run_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceResource *resource, gpointer tag, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceMeet *self = (GcalConferenceMeet *) provider;
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_autofree char *escaped = NULL;
  g_autofree char *uri = NULL;
  g_autoptr (GBytes) body = NULL;
  g_autoptr (GcalConferenceHttpRequest) request = NULL;
  g_task_set_source_tag (task, tag);
  g_task_set_check_cancellable (task, FALSE);
  if (!self->enabled)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Google Meet is unavailable in this build");
      return;
    }
  if (g_strcmp0 (gcal_conference_connection_get_issuer (connection), "https://accounts.google.com"))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Unsupported Google identity issuer");
      return;
    }
  if (resource)
    {
      if (!valid_space_name (resource->remote_id))
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Invalid recorded Google Meet space name");
          return;
        }
      escaped = g_uri_escape_string (resource->remote_id + 7, NULL, FALSE);
      uri = g_strconcat ("https://meet.googleapis.com/v2/spaces/", escaped, NULL);
    }
  else
    {
      uri = g_strdup ("https://meet.googleapis.com/v2/spaces");
      body = g_bytes_new_static ("{}", 2);
    }
  MeetCall *call = g_new0 (MeetCall, 1);
  call->connection = g_object_ref (connection);
  call->resource = resource ? gcal_conference_resource_copy (resource) : NULL;
  g_task_set_task_data (task, call, (GDestroyNotify) call_free);
  request = gcal_conference_http_request_new (resource ? "GET" : "POST", uri, NULL, body ? "application/json" : NULL, body, NULL);
  gcal_conference_auth_http_send_async (self->http, self->credentials, self->oauth, connection, request, cancel, on_response, g_object_ref (task));
}
static void
create_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  run_async (p, c, NULL, gcal_conference_provider_create_async, cancel, callback, data);
}
static void
inspect_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceResource *r, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  run_async (p, c, r, gcal_conference_provider_inspect_async, cancel, callback, data);
}
static void
provider_iface_init (GcalConferenceProviderInterface *iface)
{
  iface->get_id = get_id;
  iface->get_capabilities = get_capabilities;
  iface->create_async = create_async;
  iface->inspect_async = inspect_async;
}
static void
finalize (GObject *object)
{
  GcalConferenceMeet *self = (GcalConferenceMeet *) object;
  g_clear_object (&self->http);
  g_clear_object (&self->credentials);
  g_clear_object (&self->oauth);
  G_OBJECT_CLASS (gcal_conference_meet_parent_class)->finalize (object);
}
static void
gcal_conference_meet_class_init (GcalConferenceMeetClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}
static void
gcal_conference_meet_init (GcalConferenceMeet *self)
{
}
gboolean
gcal_conference_meet_register_oauth (GcalConferenceOAuth *oauth, const char *client, const char *redirect, gboolean verified, GError **error)
{
  if (!verified || !client || !*client)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Google desktop registration has not been verified for this build");
      return FALSE;
    }
  GcalConferenceOAuthConfig config = { "meet", client, "https://accounts.google.com/o/oauth2/v2/auth", "https://oauth2.googleapis.com/token", "https://openidconnect.googleapis.com/v1/userinfo",
                                       "https://accounts.google.com", "sub", "email", "name", redirect, GCAL_MEET_SCOPES };
  return gcal_conference_oauth_register (oauth, &config, error);
}
GcalConferenceProvider *
gcal_conference_meet_new_full (GcalConferenceHttp *http, GcalConferenceCredentials *credentials, GcalConferenceOAuth *oauth, const char *client, const char *redirect, gboolean verified)
{
  GcalConferenceMeet *self = g_object_new (gcal_conference_meet_get_type (), NULL);
  g_autoptr (GUri) uri = redirect ? g_uri_parse (redirect, G_URI_FLAGS_NONE, NULL) : NULL;
  self->http = g_object_ref (http);
  self->credentials = g_object_ref (credentials);
  self->oauth = oauth ? g_object_ref (oauth) : NULL;
  self->enabled = verified && client && *client && uri && g_strcmp0 (g_uri_get_scheme (uri), "http") == 0 &&
                  g_strcmp0 (g_uri_get_host (uri), "127.0.0.1") == 0 && g_uri_get_path (uri) && *g_uri_get_path (uri) &&
                  !g_uri_get_query (uri) && !g_uri_get_fragment (uri) && !g_uri_get_userinfo (uri);
  if (self->enabled && oauth)
    self->enabled = gcal_conference_meet_register_oauth (oauth, client, redirect, verified, NULL);
  return GCAL_CONFERENCE_PROVIDER (self);
}
GcalConferenceProvider *
gcal_conference_meet_new (GcalConferenceHttp *http, GcalConferenceCredentials *credentials)
{
  return gcal_conference_meet_new_full (http, credentials, NULL, CONFERENCE_MEET_CLIENT_ID, CONFERENCE_MEET_REDIRECT_URI, CONFERENCE_MEET_LIVE_VERIFIED);
}
