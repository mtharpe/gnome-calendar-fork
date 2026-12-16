/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-teams.h"
#include "config.h"
#include "gcal-conference-event.h"
#include <json-glib/json-glib.h>
#define PERSONAL_TENANT "9188040d-6c67-4c5b-b112-36a304b66dad"
typedef struct
{
  GObject parent_instance;
  GcalConferenceHttp *http;
  GcalConferenceCredentials *credentials;
  GcalConferenceOAuth *oauth;
  char *restricted_tenant;
  gboolean enabled;
} GcalConferenceTeams;
typedef GObjectClass GcalConferenceTeamsClass;
typedef enum
{
  CREATE,
  INSPECT,
  UPDATE,
  REMOVE,
  RECONCILE
} TeamsAction;
typedef struct
{
  TeamsAction action;
  GcalConferenceConnection *connection;
  GcalConferenceRequest *request;
  GcalConferenceResource *resource;
  char *tenant;
} TeamsCall;
static void provider_iface_init (GcalConferenceProviderInterface *iface);
G_DEFINE_TYPE_WITH_CODE (GcalConferenceTeams, gcal_conference_teams, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, provider_iface_init))
static const char *
get_id (GcalConferenceProvider *self)
{
  return "teams";
}
static GcalConferenceCapabilities
get_capabilities (GcalConferenceProvider *self)
{
  return ((GcalConferenceTeams *) self)->enabled ? GCAL_CONFERENCE_CAPABILITY_CREATE |
                                                       GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE
                                                 : 0;
}
static void
call_free (TeamsCall *call)
{
  g_clear_object (&call->connection);
  g_clear_pointer (&call->request, gcal_conference_request_free);
  g_clear_pointer (&call->resource, gcal_conference_resource_free);
  g_free (call->tenant);
  g_free (call);
}
static const char *
json_string (JsonObject *object, const char *name)
{
  JsonNode *node = object ? json_object_get_member (object, name) : NULL;
  return node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING ? json_node_get_string (node) : NULL;
}
static JsonObject *
json_object (JsonObject *object, const char *name)
{
  JsonNode *node = object ? json_object_get_member (object, name) : NULL;
  return node && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
}
static char *
connection_tenant (GcalConferenceConnection *connection, GError **error)
{
  g_autofree char *tenant = NULL;
  const char *issuer = gcal_conference_connection_get_issuer (connection);
  const char *prefix = "https://login.microsoftonline.com/";
  const char *suffix = "/v2.0";
  if (!g_str_has_prefix (issuer, prefix) || !g_str_has_suffix (issuer, suffix) ||
      strlen (issuer) != strlen (prefix) + 36 + strlen (suffix))
    goto unsupported;
  tenant = g_strndup (issuer + strlen (prefix), 36);
  if (!g_uuid_string_is_valid (tenant) || !g_uuid_string_is_valid (gcal_conference_connection_get_subject (connection)))
    goto unsupported;
  if (g_ascii_strcasecmp (tenant, PERSONAL_TENANT) == 0)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Teams meeting creation requires a work or school identity");
      return NULL;
    }
  return g_ascii_strdown (tenant, -1);
unsupported:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This Microsoft cloud or identity issuer is unsupported");
  return NULL;
}
static GcalConferenceResource *
parse_resource (GcalConferenceTeams *self, TeamsCall *call, GcalConferenceHttpResponse *response, GError **error)
{
  GBytes *body = gcal_conference_http_response_get_body (response);
  gsize size;
  const char *bytes = g_bytes_get_data (body, &size);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autoptr (GUri) uri = NULL;
  if (!json_parser_load_from_data (parser, bytes, size, NULL))
    goto invalid;
  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    goto invalid;
  JsonObject *object = json_node_get_object (root);
  const char *id = json_string (object, "id");
  const char *join = json_string (object, "joinWebUrl");
  JsonObject *user = json_object (json_object (json_object (json_object (object, "participants"), "organizer"), "identity"), "user");
  const char *owner = json_string (user, "id");
  const char *tenant = json_string (user, "tenantId");
  if (!id || !*id || g_str_equal (id, ".") || g_str_equal (id, "..") || !join || !gcal_conference_event_validate_join_uri ("teams", join) ||
      !owner || g_ascii_strcasecmp (owner, gcal_conference_connection_get_subject (call->connection)) ||
      !tenant || g_ascii_strcasecmp (tenant, call->tenant) ||
      (call->resource && g_strcmp0 (id, call->resource->remote_id)) ||
      ((call->action == CREATE || call->action == RECONCILE) &&
       g_strcmp0 (json_string (object, "externalId"), call->request->operation_uuid)))
    goto invalid;
  uri = g_uri_parse (join, G_URI_FLAGS_ENCODED, NULL);
  const char *host = g_uri_get_host (uri);
  if (g_ascii_strcasecmp (host, "teams.microsoft.com") && g_ascii_strcasecmp (host, "teams.cloud.microsoft"))
    goto invalid;
  GcalConferenceResource *resource = gcal_conference_resource_new ("teams", gcal_conference_connection_get_uuid (call->connection),
                                                                   gcal_conference_connection_get_subject (call->connection), gcal_conference_connection_get_issuer (call->connection), id, join, NULL);
  resource->capabilities = get_capabilities (GCAL_CONFERENCE_PROVIDER (self));
  return resource;
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Teams did not confirm this operation's meeting under the verified user and tenant");
  return NULL;
}
static void
on_response (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  TeamsCall *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_auth_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  if (!response)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR,
                               g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED) ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                               "Teams request was not confirmed; reconnect if authorization has expired");
      return;
    }
  guint status = gcal_conference_http_response_get_status (response);
  if (call->action == REMOVE && status == 404)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  if (status < 200 || status >= 300)
    {
      GcalConferenceError code = status == 401 ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : status == 403                                                                    ? GCAL_CONFERENCE_ERROR_INELIGIBLE
                                                                                   : status >= 500 || status == 408 || status == 409 || (status >= 300 && status < 400) ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME
                                                                                                                                                                        : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "Teams returned HTTP %u; check account permissions and licensing", status);
      return;
    }
  gboolean confirmed = call->action == REMOVE ? status == 204 : (call->action == CREATE || call->action == RECONCILE) ? status == 200 || status == 201
                                                                                                                      : status == 200;
  if (!confirmed)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Teams has not confirmed operation completion");
      return;
    }
  if (call->action == REMOVE)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  GcalConferenceResource *resource = parse_resource (g_task_get_source_object (task), call, response, &error);
  if (resource)
    g_task_return_pointer (task, resource, (GDestroyNotify) gcal_conference_resource_free);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}
static GBytes *
request_body (const GcalConferenceRequest *request, gboolean external_id)
{
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  g_autoptr (JsonGenerator) generator = json_generator_new ();
  g_autoptr (JsonNode) root = NULL;
  g_autoptr (GDateTime) utc_start = g_date_time_to_utc (request->start);
  g_autoptr (GDateTime) utc_end = g_date_time_to_utc (request->end);
  g_autofree char *start = g_date_time_format (utc_start, "%Y-%m-%dT%H:%M:%SZ");
  g_autofree char *end = g_date_time_format (utc_end, "%Y-%m-%dT%H:%M:%SZ");
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "subject");
  json_builder_add_string_value (builder, request->title ? request->title : "");
  json_builder_set_member_name (builder, "startDateTime");
  json_builder_add_string_value (builder, start);
  json_builder_set_member_name (builder, "endDateTime");
  json_builder_add_string_value (builder, end);
  if (external_id)
    {
      json_builder_set_member_name (builder, "externalId");
      json_builder_add_string_value (builder, request->operation_uuid);
    }
  json_builder_end_object (builder);
  root = json_builder_get_root (builder);
  json_generator_set_root (generator, root);
  gsize size;
  char *json = json_generator_to_data (generator, &size);
  return g_bytes_new_take (json, size);
}
static void
run_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, const GcalConferenceResource *resource, TeamsAction action, gpointer tag, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceTeams *self = (GcalConferenceTeams *) provider;
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_autoptr (GError) error = NULL;
  g_autofree char *tenant = connection_tenant (connection, &error);
  g_autofree char *escaped = NULL, *uri = NULL;
  g_autoptr (GBytes) body = NULL;
  g_autoptr (GcalConferenceHttpRequest) http_request = NULL;
  g_task_set_source_tag (task, tag);
  g_task_set_check_cancellable (task, FALSE);
  if (!self->enabled)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Teams is unavailable in this build");
      return;
    }
  if (!tenant)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (self->restricted_tenant && g_strcmp0 (self->restricted_tenant, tenant))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "This build is restricted to a different Microsoft tenant");
      return;
    }
  if (request && request->recurring)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Teams recurring-series link lifetime has not been verified");
      return;
    }
  if (action == CREATE || action == RECONCILE || action == UPDATE)
    {
      if (!request || !request->start || !request->end || g_date_time_compare (request->start, request->end) >= 0 ||
          !request->operation_uuid || !g_uuid_string_is_valid (request->operation_uuid))
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Teams requires the original operation ID and timed meeting intent");
          return;
        }
      body = request_body (request, action != UPDATE);
    }
  if (action == CREATE || action == RECONCILE)
    uri = g_strdup ("https://graph.microsoft.com/v1.0/me/onlineMeetings/createOrGet");
  else
    {
      if (!resource || !resource->remote_id || !*resource->remote_id || g_str_equal (resource->remote_id, ".") || g_str_equal (resource->remote_id, ".."))
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Invalid recorded Teams meeting ID");
          return;
        }
      escaped = g_uri_escape_string (resource->remote_id, NULL, FALSE);
      uri = g_strconcat ("https://graph.microsoft.com/v1.0/me/onlineMeetings/", escaped, NULL);
    }
  TeamsCall *call = g_new0 (TeamsCall, 1);
  call->connection = g_object_ref (connection);
  call->tenant = g_steal_pointer (&tenant);
  call->action = action;
  call->request = request ? gcal_conference_request_copy (request) : NULL;
  call->resource = resource ? gcal_conference_resource_copy (resource) : NULL;
  g_task_set_task_data (task, call, (GDestroyNotify) call_free);
  http_request = gcal_conference_http_request_new (action == CREATE || action == RECONCILE ? "POST" : action == UPDATE ? "PATCH"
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
reconcile_async (GcalConferenceProvider *p, GcalConferenceConnection *c, const GcalConferenceRequest *r, GCancellable *x, GAsyncReadyCallback cb, gpointer d)
{
  run_async (p, c, r, NULL, RECONCILE, gcal_conference_provider_reconcile_async, x, cb, d);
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
  iface->reconcile_async = reconcile_async;
}
static void
finalize (GObject *object)
{
  GcalConferenceTeams *self = (GcalConferenceTeams *) object;
  g_clear_object (&self->http);
  g_clear_object (&self->credentials);
  g_clear_object (&self->oauth);
  g_free (self->restricted_tenant);
  G_OBJECT_CLASS (gcal_conference_teams_parent_class)->finalize (object);
}
static void
gcal_conference_teams_class_init (GcalConferenceTeamsClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}
static void
gcal_conference_teams_init (GcalConferenceTeams *self)
{
}
gboolean
gcal_conference_teams_register_oauth (GcalConferenceOAuth *oauth, const char *client, const char *redirect, const char *tenant, gboolean verified, GError **error)
{
  if (!verified || !client || !*client || (tenant && *tenant && (!g_uuid_string_is_valid (tenant) || g_ascii_strcasecmp (tenant, PERSONAL_TENANT) == 0)))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Microsoft native registration has not been verified for this build");
      return FALSE;
    }
  g_autofree char *authority = tenant && *tenant ? g_ascii_strdown (tenant, -1) : g_strdup ("organizations");
  g_autofree char *auth_uri = g_strdup_printf ("https://login.microsoftonline.com/%s/oauth2/v2.0/authorize", authority);
  g_autofree char *token_uri = g_strdup_printf ("https://login.microsoftonline.com/%s/oauth2/v2.0/token", authority);
  g_autofree char *issuer = g_strdup_printf ("https://login.microsoftonline.com/%s/v2.0", authority);
  GcalConferenceOAuthConfig config = { "teams", client, auth_uri, token_uri, "https://graph.microsoft.com/v1.0/me", issuer, "id", "userPrincipalName", "displayName", redirect, GCAL_TEAMS_SCOPES, "https://graph.microsoft.com/v1.0/organization" };
  return gcal_conference_oauth_register (oauth, &config, error);
}
GcalConferenceProvider *
gcal_conference_teams_new_full (GcalConferenceHttp *http, GcalConferenceCredentials *credentials, GcalConferenceOAuth *oauth, const char *client, const char *redirect, const char *tenant, gboolean verified)
{
  GcalConferenceTeams *self = g_object_new (gcal_conference_teams_get_type (), NULL);
  g_autoptr (GUri) uri = redirect ? g_uri_parse (redirect, G_URI_FLAGS_NONE, NULL) : NULL;
  self->http = g_object_ref (http);
  self->credentials = g_object_ref (credentials);
  self->oauth = oauth ? g_object_ref (oauth) : NULL;
  self->restricted_tenant = tenant && *tenant ? g_ascii_strdown (tenant, -1) : NULL;
  self->enabled = verified && client && *client && uri && g_strcmp0 (g_uri_get_scheme (uri), "http") == 0 && g_strcmp0 (g_uri_get_host (uri), "127.0.0.1") == 0 && g_uri_get_path (uri) && *g_uri_get_path (uri) && !g_uri_get_query (uri) && !g_uri_get_fragment (uri) && !g_uri_get_userinfo (uri) &&
                  (!self->restricted_tenant || (g_uuid_string_is_valid (self->restricted_tenant) && g_strcmp0 (self->restricted_tenant, PERSONAL_TENANT)));
  if (self->enabled && oauth)
    self->enabled = gcal_conference_teams_register_oauth (oauth, client, redirect, tenant, verified, NULL);
  return GCAL_CONFERENCE_PROVIDER (self);
}
GcalConferenceProvider *
gcal_conference_teams_new (GcalConferenceHttp *http, GcalConferenceCredentials *credentials)
{
  return gcal_conference_teams_new_full (http, credentials, NULL, CONFERENCE_TEAMS_CLIENT_ID, CONFERENCE_TEAMS_REDIRECT_URI, CONFERENCE_TEAMS_TENANT, CONFERENCE_TEAMS_LIVE_VERIFIED);
}
