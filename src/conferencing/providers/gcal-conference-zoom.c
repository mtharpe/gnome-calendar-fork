/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-zoom.h"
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
} GcalConferenceZoom;
typedef GObjectClass GcalConferenceZoomClass;
typedef enum
{
  CREATE,
  INSPECT,
  UPDATE,
  REMOVE
} ZoomAction;
typedef struct
{
  ZoomAction action;
  GcalConferenceConnection *connection;
  GcalConferenceRequest *request;
  GcalConferenceResource *resource;
} ZoomCall;
static void provider_iface_init (GcalConferenceProviderInterface *iface);
G_DEFINE_TYPE_WITH_CODE (GcalConferenceZoom, gcal_conference_zoom, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, provider_iface_init))
static const char *
get_id (GcalConferenceProvider *self)
{
  return "zoom";
}
static GcalConferenceCapabilities
get_capabilities (GcalConferenceProvider *provider)
{
  return ((GcalConferenceZoom *) provider)->enabled ? GCAL_CONFERENCE_CAPABILITY_CREATE |
                                                          GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK
                                                    : 0;
}
static void
call_free (ZoomCall *call)
{
  g_clear_object (&call->connection);
  g_clear_pointer (&call->request, gcal_conference_request_free);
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
valid_meeting_id (const char *id)
{
  if (!id)
    return FALSE;
  gsize len = strlen (id);
  if (len < 9 || len > 11)
    return FALSE;
  for (const char *p = id; *p; p++)
    if (!g_ascii_isdigit (*p))
      return FALSE;
  return TRUE;
}
static GcalConferenceResource *
parse_resource (GcalConferenceZoom *self, ZoomCall *call, GcalConferenceHttpResponse *response, GError **error)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  GBytes *body = gcal_conference_http_response_get_body (response);
  gsize size;
  const char *bytes = g_bytes_get_data (body, &size);
  g_autofree char *id = NULL;
  g_autoptr (GUri) parsed_join = NULL;
  g_autofree char *expected_path = NULL;
  JsonNode *root;
  JsonObject *object;
  const char *host, *join;
  if (!json_parser_load_from_data (parser, bytes, size, NULL))
    goto invalid;
  root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    goto invalid;
  object = json_node_get_object (root);
  host = json_string (object, "host_id");
  join = json_string (object, "join_url");
  JsonNode *node = json_object_get_member (object, "id");
  if (node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_INT64 && json_node_get_int (node) > 0)
    id = g_strdup_printf ("%" G_GINT64_FORMAT, json_node_get_int (node));
  else if (json_string (object, "id"))
    id = g_strdup (json_string (object, "id"));
  if (!valid_meeting_id (id) || !host || g_strcmp0 (host, gcal_conference_connection_get_subject (call->connection)) ||
      (call->resource && g_strcmp0 (id, call->resource->remote_id)) || !join ||
      !gcal_conference_event_validate_join_uri ("zoom", join))
    goto invalid;
  parsed_join = g_uri_parse (join, G_URI_FLAGS_ENCODED, NULL);
  expected_path = g_strconcat ("/j/", id, NULL);
  if (!parsed_join || g_strcmp0 (g_uri_get_path (parsed_join), expected_path) || g_uri_get_fragment (parsed_join))
    goto invalid;
  gboolean series_link = FALSE;
  JsonNode *type_node = json_object_get_member (object, "type");
  if (type_node)
    {
      if (!JSON_NODE_HOLDS_VALUE (type_node) || json_node_get_value_type (type_node) != G_TYPE_INT64)
        goto invalid;
      gint64 meeting_type = json_node_get_int (type_node);
      if (meeting_type != 2 && meeting_type != 3)
        goto invalid;
      series_link = (meeting_type == 3);
      if (call->action == CREATE && call->request && series_link != call->request->recurring)
        goto invalid;
    }
  else if (call->action == CREATE && call->request)
    series_link = call->request->recurring;
  else
    goto invalid;
  GcalConferenceResource *resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (call->connection),
                                                                   host, gcal_conference_connection_get_issuer (call->connection), id, join, NULL);
  /* SERIES_LINK describes this meeting, not the provider: type 2 creates a
   * fixed-time meeting that is not a reusable series link. */
  resource->capabilities = get_capabilities (GCAL_CONFERENCE_PROVIDER (self)) & ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  if (series_link)
    resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  /* start_url, ZAK, host keys and other response fields never enter a resource. */
  return resource;
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Zoom did not confirm a valid meeting owned by this host");
  return NULL;
}
static void
on_response (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceZoom *self = g_task_get_source_object (task);
  ZoomCall *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_auth_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  guint status = response ? gcal_conference_http_response_get_status (response) : 0;
  if (!response)
    {
      if (g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED))
        g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Reconnect this Zoom identity");
      else
        g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Zoom request was not confirmed");
      return;
    }
  if (call->action == REMOVE && status == 404)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  if (status < 200 || status >= 300)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR,
                               status == 401 ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : status >= 500 || status == 408 || status == 409 || (status >= 300 && status < 400) ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME
                                                                                                                                                                        : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE,
                               "Zoom returned HTTP %u", status);
      return;
    }
  guint expected_status = call->action == CREATE ? 201 : call->action == INSPECT ? 200
                                                                                 : 204;
  if (status != expected_status)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                               "Zoom did not confirm completion of the requested operation");
      return;
    }
  if (call->action == REMOVE)
    g_task_return_boolean (task, TRUE);
  else if (call->action == UPDATE)
    {
      GcalConferenceResource *updated = gcal_conference_resource_copy (call->resource);
      updated->capabilities = get_capabilities (GCAL_CONFERENCE_PROVIDER (self)) & ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
      if (call->request && call->request->recurring)
        updated->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
      g_task_return_pointer (task, updated, (GDestroyNotify) gcal_conference_resource_free);
    }
  else
    {
      GcalConferenceResource *resource = parse_resource (self, call, response, &error);
      if (resource)
        g_task_return_pointer (task, resource, (GDestroyNotify) gcal_conference_resource_free);
      else
        g_task_return_error (task, g_steal_pointer (&error));
    }
}
static GBytes *
request_body (const GcalConferenceRequest *request)
{
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  g_autoptr (JsonGenerator) generator = json_generator_new ();
  g_autoptr (JsonNode) root = NULL;
  g_autoptr (GDateTime) utc = g_date_time_to_utc (request->start);
  g_autofree char *start = g_date_time_format (utc, "%Y-%m-%dT%H:%M:%SZ");
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "topic");
  json_builder_add_string_value (builder, request->title ? request->title : "");
  json_builder_set_member_name (builder, "type");
  json_builder_add_int_value (builder, request->recurring ? 3 : 2);
  if (!request->recurring)
    {
      json_builder_set_member_name (builder, "start_time");
      json_builder_add_string_value (builder, start);
      json_builder_set_member_name (builder, "duration");
      json_builder_add_int_value (builder, (g_date_time_difference (request->end, request->start) + G_TIME_SPAN_MINUTE - 1) / G_TIME_SPAN_MINUTE);
    }
  json_builder_set_member_name (builder, "timezone");
  json_builder_add_string_value (builder, "UTC");
  json_builder_set_member_name (builder, "settings");
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "use_pmi");
  json_builder_add_boolean_value (builder, FALSE);
  json_builder_end_object (builder);
  json_builder_end_object (builder);
  root = json_builder_get_root (builder);
  json_generator_set_root (generator, root);
  gsize size;
  char *json = json_generator_to_data (generator, &size);
  return g_bytes_new_take (json, size);
}
static void
run_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, const GcalConferenceResource *resource, ZoomAction action, gpointer tag, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceZoom *self = (GcalConferenceZoom *) provider;
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) body = NULL;
  g_autofree char *escaped = NULL;
  g_autofree char *uri = NULL;
  g_autoptr (GcalConferenceHttpRequest) http_request = NULL;
  g_task_set_source_tag (task, tag);
  g_task_set_check_cancellable (task, FALSE);
  if (!self->enabled)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Zoom is unavailable in this build");
      return;
    }
  if (g_strcmp0 (gcal_conference_connection_get_issuer (connection), "https://zoom.us"))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Unsupported Zoom identity issuer");
      return;
    }
  if (action != CREATE)
    {
      if (!resource || !valid_meeting_id (resource->remote_id))
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Invalid recorded Zoom meeting ID");
          return;
        }
      escaped = g_uri_escape_string (resource->remote_id, NULL, FALSE);
      uri = g_strconcat ("https://api.zoom.us/v2/meetings/", escaped, NULL);
    }
  else
    uri = g_strdup ("https://api.zoom.us/v2/users/me/meetings");
  if (action == CREATE || action == UPDATE)
    {
      if (!request || !request->start || !request->end || g_date_time_compare (request->start, request->end) >= 0)
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Zoom requires meeting start and end times");
          return;
        }
      body = request_body (request);
    }
  ZoomCall *call = g_new0 (ZoomCall, 1);
  call->action = action;
  call->connection = g_object_ref (connection);
  call->request = request ? gcal_conference_request_copy (request) : NULL;
  call->resource = resource ? gcal_conference_resource_copy (resource) : NULL;
  g_task_set_task_data (task, call, (GDestroyNotify) call_free);
  http_request = gcal_conference_http_request_new (action == CREATE ? "POST" : action == UPDATE ? "PATCH"
                                                                           : action == REMOVE   ? "DELETE"
                                                                                                : "GET",
                                                   uri, NULL, body ? "application/json" : NULL, body, &error);
  if (!http_request)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  gcal_conference_auth_http_send_async (self->http, self->credentials, self->oauth, connection, http_request, cancel, on_response, g_object_ref (task));
}
static void
create_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceRequest *r, GCancellable *x, GAsyncReadyCallback cb, gpointer d)
{
  run_async (p, c, r, NULL, CREATE, gcal_conference_provider_create_async, x, cb, d);
}
static void
inspect_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceResource *r, GCancellable *x, GAsyncReadyCallback cb, gpointer d)
{
  run_async (p, c, NULL, r, INSPECT, gcal_conference_provider_inspect_async, x, cb, d);
}
static void
update_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceRequest *r, const GcalConferenceResource *s, GCancellable *x, GAsyncReadyCallback cb, gpointer d)
{
  run_async (p, c, r, s, UPDATE, gcal_conference_provider_update_async, x, cb, d);
}
static void
delete_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceResource *r, GCancellable *x, GAsyncReadyCallback cb, gpointer d)
{
  run_async (p, c, NULL, r, REMOVE, gcal_conference_provider_delete_async, x, cb, d);
}
static void
provider_iface_init (GcalConferenceProviderInterface *iface)
{
  iface->get_id = get_id;
  iface->get_capabilities = get_capabilities;
  iface->create_async = create_async;
  iface->inspect_async = inspect_async;
  iface->update_async = update_async;
  iface->delete_async = delete_async;
}
static void
finalize (GObject *object)
{
  GcalConferenceZoom *self = (GcalConferenceZoom *) object;
  g_clear_object (&self->http);
  g_clear_object (&self->credentials);
  g_clear_object (&self->oauth);
  G_OBJECT_CLASS (gcal_conference_zoom_parent_class)->finalize (object);
}
static void
gcal_conference_zoom_class_init (GcalConferenceZoomClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}
static void
gcal_conference_zoom_init (GcalConferenceZoom *self)
{
}
gboolean
gcal_conference_zoom_register_oauth (GcalConferenceOAuth *oauth, const char *client, const char *redirect, gboolean verified, GError **error)
{
  if (!verified || !client || !*client)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Zoom native registration has not been verified for this build");
      return FALSE;
    }
  GcalConferenceOAuthConfig config = { "zoom", client, "https://zoom.us/oauth/authorize", "https://zoom.us/oauth/token", "https://api.zoom.us/v2/users/me",
                                       "https://zoom.us", "id", "email", "display_name", redirect, GCAL_ZOOM_SCOPES };
  return gcal_conference_oauth_register (oauth, &config, error);
}
GcalConferenceProvider *
gcal_conference_zoom_new_full (GcalConferenceHttp *http, GcalConferenceCredentials *credentials, GcalConferenceOAuth *oauth, const char *client, const char *redirect, gboolean verified)
{
  GcalConferenceZoom *self = g_object_new (gcal_conference_zoom_get_type (), NULL);
  g_autoptr (GUri) uri = redirect ? g_uri_parse (redirect, G_URI_FLAGS_NONE, NULL) : NULL;
  self->http = g_object_ref (http);
  self->credentials = g_object_ref (credentials);
  self->oauth = oauth ? g_object_ref (oauth) : NULL;
  self->enabled = verified && client && *client && uri && g_strcmp0 (g_uri_get_scheme (uri), "http") == 0 &&
                  g_strcmp0 (g_uri_get_host (uri), "127.0.0.1") == 0 && g_uri_get_path (uri) && *g_uri_get_path (uri) &&
                  !g_uri_get_query (uri) && !g_uri_get_fragment (uri) && !g_uri_get_userinfo (uri);
  if (self->enabled && oauth)
    self->enabled = gcal_conference_zoom_register_oauth (oauth, client, redirect, verified, NULL);
  return GCAL_CONFERENCE_PROVIDER (self);
}
GcalConferenceProvider *
gcal_conference_zoom_new (GcalConferenceHttp *http, GcalConferenceCredentials *credentials)
{
  return gcal_conference_zoom_new_full (http, credentials, NULL, CONFERENCE_ZOOM_CLIENT_ID, CONFERENCE_ZOOM_REDIRECT_URI, CONFERENCE_ZOOM_LIVE_VERIFIED);
}
