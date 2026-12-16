/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-oauth.h"
#include <errno.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <stdlib.h>
#include <sys/random.h>

/* All metadata is copied at registration, and again for each in-flight flow.
 * Changing registry configuration cannot change a pending token recipient. */
typedef struct
{
  char *provider_id, *client_id, *authorization_uri, *token_uri, *identity_uri;
  char *issuer, *subject_member, *email_member, *name_member, *redirect_uri, *scopes, *organization_uri;
} OAuthConfig;
typedef struct
{
  GcalConferenceHttp *http;
  GcalConferenceCredentials *credentials;
  GcalConferenceStore *store;
  GHashTable *configs;
  GHashTable *refreshing;
  guint timeout_ms;
} GcalConferenceOAuthPrivate;
typedef struct
{
  OAuthConfig *config;
  SoupServer *server;
  GCancellable *network;
  GcalConferenceConnection *existing;
  GcalConferenceConnection *verified;
  GcalConferenceTokens *tokens;
  char *state, *verifier, *redirect;
  char *identity_subject, *identity_email, *identity_name;
  GSource *timeout_source;
  gulong cancel_id;
  gboolean consumed, done, refresh, committing, locked;
} OAuthFlow;

enum
{
  PROP_0,
  PROP_HTTP,
  PROP_CREDENTIALS,
  PROP_STORE,
  PROP_TIMEOUT,
  N_PROPS
};
static GParamSpec *properties[N_PROPS];
G_DEFINE_TYPE_WITH_PRIVATE (GcalConferenceOAuth, gcal_conference_oauth, G_TYPE_OBJECT)

static void
config_free (OAuthConfig *c)
{
  if (!c)
    return;
  g_free (c->provider_id);
  g_free (c->client_id);
  g_free (c->authorization_uri);
  g_free (c->token_uri);
  g_free (c->identity_uri);
  g_free (c->issuer);
  g_free (c->subject_member);
  g_free (c->email_member);
  g_free (c->name_member);
  g_free (c->redirect_uri);
  g_free (c->organization_uri);
  g_free (c->scopes);
  g_free (c);
}
static OAuthConfig *
config_copy (const OAuthConfig *c)
{
  OAuthConfig *copy = g_new0 (OAuthConfig, 1);
#define COPY_FIELD(field) copy->field = g_strdup (c->field)
  COPY_FIELD (provider_id);
  COPY_FIELD (client_id);
  COPY_FIELD (authorization_uri);
  COPY_FIELD (token_uri);
  COPY_FIELD (identity_uri);
  COPY_FIELD (issuer);
  COPY_FIELD (subject_member);
  COPY_FIELD (email_member);
  COPY_FIELD (name_member);
  COPY_FIELD (redirect_uri);
  COPY_FIELD (scopes);
  COPY_FIELD (organization_uri);
#undef COPY_FIELD
  return copy;
}
static void
clear_secret (char **value)
{
  if (*value)
    explicit_bzero (*value, strlen (*value));
  g_clear_pointer (value, g_free);
}
static void
flow_stop (GTask *task)
{
  OAuthFlow *flow = g_task_get_task_data (task);
  GCancellable *cancel = g_task_get_cancellable (task);
  if (flow->timeout_source)
    {
      g_source_destroy (flow->timeout_source);
      g_clear_pointer (&flow->timeout_source, g_source_unref);
    }
  if (cancel && flow->cancel_id)
    {
      g_cancellable_disconnect (cancel, flow->cancel_id);
      flow->cancel_id = 0;
    }
  if (flow->server)
    {
      soup_server_disconnect (flow->server);
      soup_server_remove_handler (flow->server, NULL);
    }
  g_cancellable_cancel (flow->network);
  clear_secret (&flow->state);
  clear_secret (&flow->verifier);
}
static void
flow_free (OAuthFlow *flow)
{
  if (flow->timeout_source)
    {
      g_source_destroy (flow->timeout_source);
      g_clear_pointer (&flow->timeout_source, g_source_unref);
    }
  config_free (flow->config);
  g_clear_object (&flow->server);
  g_clear_object (&flow->network);
  g_clear_object (&flow->existing);
  g_clear_object (&flow->verified);
  g_clear_pointer (&flow->tokens, gcal_conference_tokens_free);
  clear_secret (&flow->state);
  clear_secret (&flow->verifier);
  g_free (flow->redirect);
  g_free (flow->identity_subject);
  g_free (flow->identity_email);
  g_free (flow->identity_name);
  g_free (flow);
}
static void
finish_flow (GTask *task, GError *error)
{
  GcalConferenceOAuth *self = g_task_get_source_object (task);
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  OAuthFlow *flow = g_task_get_task_data (task);
  if (flow->done)
    {
      g_clear_error (&error);
      return;
    }
  flow->done = TRUE;
  if (flow->locked && flow->existing)
    g_hash_table_remove (priv->refreshing, gcal_conference_connection_get_uuid (flow->existing));
  flow_stop (task);
  if (error)
    g_task_return_error (task, error);
  else if (flow->refresh)
    g_task_return_pointer (task, g_steal_pointer (&flow->tokens), (GDestroyNotify) gcal_conference_tokens_free);
  else
    g_task_return_pointer (task, g_object_ref (flow->verified), g_object_unref);
}
static void
fail_flow (GTask *task, GQuark domain, gint code, const char *message)
{
  finish_flow (task, g_error_new_literal (domain, code, message));
}
static gboolean
cancel_on_context (gpointer data)
{
  GTask *task = data;
  OAuthFlow *flow = g_task_get_task_data (task);
  /* Once keyring persistence starts, report its confirmed result. Cancellation
   * must not conceal a refresh-token rotation that was durably stored. */
  if (!flow->done && !flow->committing)
    fail_flow (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conference sign-in was cancelled");
  return G_SOURCE_REMOVE;
}
static void
on_cancelled (GCancellable *cancel, gpointer data)
{
  GTask *task = data;
  GSource *source = g_idle_source_new ();
  g_source_set_callback (source, cancel_on_context, g_object_ref (task), g_object_unref);
  g_source_attach (source, g_task_get_context (task));
  g_source_unref (source);
}
static gboolean
on_timeout (gpointer data)
{
  GTask *task = data;
  OAuthFlow *flow = g_task_get_task_data (task);
  if (flow->timeout_source)
    {
      g_source_destroy (flow->timeout_source);
      g_clear_pointer (&flow->timeout_source, g_source_unref);
    }
  if (!flow->committing)
    fail_flow (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Conference sign-in timed out");
  return G_SOURCE_REMOVE;
}
static char *
base64url (const guchar *bytes, gsize size)
{
  char *value = g_base64_encode (bytes, size);
  g_strdelimit (value, "+", '-');
  g_strdelimit (value, "/", '_');
  char *padding = strchr (value, '=');
  if (padding)
    *padding = 0;
  return value;
}
static char *
random_value (GError **error)
{
  guchar bytes[32];
  gsize offset = 0;
  while (offset < sizeof bytes)
    {
      ssize_t n = getrandom (bytes + offset, sizeof bytes - offset, 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Secure randomness is unavailable");
          return NULL;
        }
      offset += n;
    }
  char *value = base64url (bytes, sizeof bytes);
  explicit_bzero (bytes, sizeof bytes);
  return value;
}
static const char *
json_string (JsonObject *object, const char *name)
{
  JsonNode *node = name ? json_object_get_member (object, name) : NULL;
  return node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING
             ? json_node_get_string (node)
             : NULL;
}
static JsonObject *
response_object (GcalConferenceHttpResponse *response, JsonParser *parser)
{
  GBytes *body = gcal_conference_http_response_get_body (response);
  gsize size;
  const char *data = g_bytes_get_data (body, &size);
  if (!json_parser_load_from_data (parser, data, size, NULL))
    return NULL;
  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    return NULL;
  return json_node_get_object (root);
}
static void
on_credentials_stored (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (g_task_get_source_object (task));
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_credentials_replace_finish (GCAL_CONFERENCE_CREDENTIALS (source), result, &error))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Conference credentials could not be securely stored");
      return;
    }
  if (!gcal_conference_store_put_connection (priv->store, flow->verified, &error))
    {
      /* A securely stored orphan can be replaced on the next explicit connect;
       * it is never assigned or made available without metadata confirmation. */
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Conference connection could not be saved");
      return;
    }
  finish_flow (task, NULL);
}
static void
complete_identity (GTask *task, const char *subject, const char *issuer, const char *email, const char *name)
{
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (g_task_get_source_object (task));
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *uuid = NULL;
  if (flow->existing &&
      (g_strcmp0 (subject, gcal_conference_connection_get_subject (flow->existing)) != 0 ||
       g_strcmp0 (issuer, gcal_conference_connection_get_issuer (flow->existing)) != 0 ||
       g_strcmp0 (flow->config->provider_id, gcal_conference_connection_get_provider (flow->existing)) != 0))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Sign-in selected a different conference host or organization");
      return;
    }
  uuid = flow->existing ? g_strdup (gcal_conference_connection_get_uuid (flow->existing)) : g_uuid_string_random ();
  flow->verified = gcal_conference_connection_new (uuid, flow->config->provider_id, subject, issuer,
                                                   email ? email : "", name ? name : subject, &error);
  if (!flow->verified)
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference identity response is invalid");
      return;
    }
  if (g_task_get_cancellable (task) && g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    {
      fail_flow (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conference sign-in was cancelled");
      return;
    }
  flow->committing = TRUE;
  gcal_conference_credentials_replace_async (priv->credentials, flow->verified, flow->tokens, NULL,
                                             on_credentials_stored, g_object_ref (task));
}
static void
on_organization (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *object;
  g_autofree char *tenant = NULL, *issuer = NULL;
  if (flow->done)
    return;
  if (!response || gcal_conference_http_response_get_status (response) != 200 || !(object = response_object (response, parser)))
    goto invalid;
  JsonNode *node = json_object_get_member (object, "value");
  if (!node || !JSON_NODE_HOLDS_ARRAY (node))
    goto invalid;
  JsonArray *organizations = json_node_get_array (node);
  if (json_array_get_length (organizations) != 1)
    goto invalid;
  JsonNode *entry = json_array_get_element (organizations, 0);
  if (!JSON_NODE_HOLDS_OBJECT (entry))
    goto invalid;
  const char *id = json_string (json_node_get_object (entry), "id");
  if (!id || !g_uuid_string_is_valid (id) || g_ascii_strcasecmp (id, "9188040d-6c67-4c5b-b112-36a304b66dad") == 0)
    goto invalid;
  tenant = g_ascii_strdown (id, -1);
  issuer = g_strconcat ("https://login.microsoftonline.com/", tenant, "/v2.0", NULL);
  if (g_strcmp0 (flow->config->issuer, "https://login.microsoftonline.com/organizations/v2.0") &&
      g_strcmp0 (flow->config->issuer, issuer))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Sign-in returned a different Microsoft organization");
      return;
    }
  complete_identity (task, flow->identity_subject, issuer, flow->identity_email, flow->identity_name);
  return;
invalid:
  fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
             "Microsoft Teams requires a verified work or school organization");
}
static void
on_identity (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (g_task_get_source_object (task));
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *object;
  const char *subject;
  if (flow->done)
    return;
  if (!response || !gcal_conference_http_response_check (response, NULL) || !(object = response_object (response, parser)) ||
      !(subject = json_string (object, flow->config->subject_member)) || !*subject)
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference host identity could not be verified");
      return;
    }
  const char *email = json_string (object, flow->config->email_member);
  const char *name = json_string (object, flow->config->name_member);
  if (flow->config->organization_uri)
    {
      if (!g_uuid_string_is_valid (subject))
        {
          fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Microsoft user identity is invalid");
          return;
        }
      flow->identity_subject = g_ascii_strdown (subject, -1);
      flow->identity_email = g_strdup (email);
      flow->identity_name = g_strdup (name);
      g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new (
          "GET", flow->config->organization_uri, flow->tokens->access_token, NULL, NULL, NULL);
      gcal_conference_http_send_async (priv->http, request, flow->network, on_organization, g_object_ref (task));
    }
  else
    complete_identity (task, subject, flow->config->issuer, email, name);
}

static gboolean
has_required_scopes (const char *granted, const char *required)
{
  /* OAuth permits omission of scope when it equals the requested scope. */
  if (!granted)
    return TRUE;
  g_auto (GStrv) available = g_strsplit (granted, " ", -1);
  g_auto (GStrv) needed = g_strsplit (required, " ", -1);
  for (guint i = 0; needed[i]; i++)
    {
      const char *scope = needed[i];
      if (!*scope || g_str_equal (scope, "offline_access"))
        continue;
      if (g_strv_contains ((const char *const *) available, scope))
        continue;
      /* Google's documented normalized OpenID identity scope names. */
      if (g_str_equal (scope, "email") && g_strv_contains ((const char *const *) available, "https://www.googleapis.com/auth/userinfo.email"))
        continue;
      if (g_str_equal (scope, "profile") && g_strv_contains ((const char *const *) available, "https://www.googleapis.com/auth/userinfo.profile"))
        continue;
      return FALSE;
    }
  return TRUE;
}

static void
on_token (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (g_task_get_source_object (task));
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_http_send_finish (GCAL_CONFERENCE_HTTP (source), result, &error);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autoptr (GcalConferenceHttpRequest) request = NULL;
  JsonObject *object;
  JsonNode *expiry;
  const char *access, *refresh, *type, *scopes;
  gint64 seconds;

  if (flow->done)
    return;
  if (!response)
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Conference token exchange was not confirmed; sign in again");
      return;
    }
  if (!gcal_conference_http_response_check (response, NULL))
    {
      /* Never copy OAuth error_description or error_uri into diagnostics. */
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference authorization requires sign-in again");
      return;
    }
  object = response_object (response, parser);
  access = object ? json_string (object, "access_token") : NULL;
  type = object ? json_string (object, "token_type") : NULL;
  refresh = object ? json_string (object, "refresh_token") : NULL;
  scopes = object ? json_string (object, "scope") : NULL;
  expiry = object ? json_object_get_member (object, "expires_in") : NULL;
  seconds = expiry && JSON_NODE_HOLDS_VALUE (expiry) && json_node_get_value_type (expiry) == G_TYPE_INT64 ? json_node_get_int (expiry) : 0;
  if (!access || !*access || !type || g_ascii_strcasecmp (type, "bearer") || seconds <= 0 || seconds > 366 * 86400 ||
      strchr (access, '\r') || strchr (access, '\n'))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference token response is invalid");
      return;
    }
  if (!has_required_scopes (scopes, flow->config->scopes))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Conference sign-in did not grant the required permissions");
      return;
    }
  /* Some services omit an unchanged refresh token; retain only this exact
   * connection's previous token. A returned rotation replaces it atomically. */
  GcalConferenceTokens *tokens = gcal_conference_tokens_new (access,
                                                             refresh && *refresh ? refresh : flow->tokens ? flow->tokens->refresh_token
                                                                                                          : NULL,
                                                             g_get_real_time () / G_USEC_PER_SEC + seconds, scopes ? scopes : flow->tokens ? flow->tokens->scopes
                                                                                                                                           : flow->config->scopes);
  g_clear_pointer (&flow->tokens, gcal_conference_tokens_free);
  flow->tokens = tokens;
  request = gcal_conference_http_request_new ("GET", flow->config->identity_uri, access, NULL, NULL, &error);
  if (!request)
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference token response is invalid");
      return;
    }
  gcal_conference_http_send_async (priv->http, request, flow->network, on_identity, g_object_ref (task));
}
typedef struct
{
  char *data;
  gsize size;
} ScrubbedBuffer;
static void
scrubbed_buffer_free (gpointer user_data)
{
  ScrubbedBuffer *buf = user_data;
  if (buf->data)
    {
      explicit_bzero (buf->data, buf->size);
      g_free (buf->data);
    }
  g_free (buf);
}
static void
exchange (GTask *task, const char *code)
{
  OAuthFlow *flow = g_task_get_task_data (task);
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (g_task_get_source_object (task));
  char *form = code ? soup_form_encode ("grant_type", "authorization_code", "client_id", flow->config->client_id,
                                        "code", code, "redirect_uri", flow->redirect, "code_verifier", flow->verifier, NULL)
                    : soup_form_encode ("grant_type", "refresh_token", "client_id", flow->config->client_id,
                                        "refresh_token", flow->tokens->refresh_token, NULL);
  gsize form_len = strlen (form);
  ScrubbedBuffer *buf = g_new (ScrubbedBuffer, 1);
  buf->data = form;
  buf->size = form_len;
  g_autoptr (GBytes) body = g_bytes_new_with_free_func (form, form_len, scrubbed_buffer_free, buf);
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new (
      "POST", flow->config->token_uri, NULL, "application/x-www-form-urlencoded", body, NULL);
  gcal_conference_http_send_async (priv->http, request, flow->network, on_token, g_object_ref (task));
}
static gboolean
same_state (const char *a, const char *b)
{
  if (!a || !b || strlen (a) != strlen (b))
    return FALSE;
  guint difference = 0;
  for (gsize i = 0; a[i]; i++)
    difference |= (guchar) a[i] ^ (guchar) b[i];
  return difference == 0;
}
static gboolean
deny_on_context (gpointer data)
{
  GTask *task = data;
  fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference sign-in was not authorized");
  return G_SOURCE_REMOVE;
}
static void
on_callback (SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
  g_autoptr (GTask) task = g_object_ref (data);
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GUri) redirect = g_uri_parse (flow->redirect, G_URI_FLAGS_NONE, NULL);
  GUri *received = soup_server_message_get_uri (message);
  const char *state = query ? g_hash_table_lookup (query, "state") : NULL;
  const char *code = query ? g_hash_table_lookup (query, "code") : NULL;
  const char *denied = query ? g_hash_table_lookup (query, "error") : NULL;

  soup_message_headers_replace (soup_server_message_get_response_headers (message), "Cache-Control", "no-store");
  soup_message_headers_replace (soup_server_message_get_response_headers (message), "Referrer-Policy", "no-referrer");
  if (g_strcmp0 (soup_server_message_get_method (message), "GET") != 0 ||
      g_strcmp0 (g_uri_get_host (received), "127.0.0.1") != 0 ||
      g_uri_get_port (received) != g_uri_get_port (redirect) ||
      g_strcmp0 (g_uri_get_path (received), g_uri_get_path (redirect)) != 0)
    {
      soup_server_message_set_status (message, 404, NULL);
      return;
    }
  if (flow->consumed || flow->done)
    {
      soup_server_message_set_status (message, 409, NULL);
      return;
    }
  if (!same_state (flow->state, state) || (!code && !denied) || (code && denied) || (code && (!*code || strlen (code) > 8192)))
    {
      soup_server_message_set_status (message, 400, NULL);
      return;
    }
  flow->consumed = TRUE;
  soup_server_message_set_status (message, 200, NULL);
  const char *text = "You can return to Calendar.";
  soup_server_message_set_response (message, "text/plain", SOUP_MEMORY_STATIC, text, strlen (text));
  if (denied)
    {
      GSource *source = g_idle_source_new ();
      g_source_set_callback (source, deny_on_context, g_object_ref (task), g_object_unref);
      g_source_attach (source, g_task_get_context (task));
      g_source_unref (source);
    }
  else
    exchange (task, code);
}
static void
on_browser_launched (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  OAuthFlow *flow = g_task_get_task_data (task);
  if (!g_task_propagate_boolean (G_TASK (result), &error) && !flow->done)
    fail_flow (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The sign-in browser could not be opened");
}
static void
on_native_browser (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  if (g_app_info_launch_default_for_uri_finish (result, &error))
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The sign-in browser could not be opened");
}
static void
native_launch_async (GcalConferenceOAuth *self, const char *uri, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, cancel, callback, data);
  g_app_info_launch_default_for_uri_async (uri, NULL, cancel, on_native_browser, task);
}
static GTask *
new_flow (GcalConferenceOAuth *self, const char *provider, gpointer tag, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  GTask *task = g_task_new (self, cancel, callback, data);
  OAuthConfig *config = g_hash_table_lookup (priv->configs, provider);
  OAuthFlow *flow = g_new0 (OAuthFlow, 1);
  g_task_set_source_tag (task, tag);
  g_task_set_check_cancellable (task, FALSE);
  flow->network = g_cancellable_new ();
  g_task_set_task_data (task, flow, (GDestroyNotify) flow_free);
  if (!config || !*config->client_id || !priv->http || !priv->credentials || !priv->store)
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This conference provider is not configured in this build");
      return task;
    }
  flow->config = config_copy (config);
  if (cancel && g_cancellable_is_cancelled (cancel))
    {
      fail_flow (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conference sign-in was cancelled");
      return task;
    }
  if (cancel)
    flow->cancel_id = g_cancellable_connect (cancel, G_CALLBACK (on_cancelled), g_object_ref (task), g_object_unref);
  GSource *timer = g_timeout_source_new (priv->timeout_ms);
  g_source_set_callback (timer, on_timeout, g_object_ref (task), g_object_unref);
  g_source_attach (timer, g_task_get_context (task));
  flow->timeout_source = timer;
  return task;
}
static GcalConferenceConnection *
find_connection (GcalConferenceOAuthPrivate *priv, const char *uuid)
{
  g_autoptr (GListModel) list = gcal_conference_store_list_all_connections (priv->store, NULL);
  for (guint i = 0; list && i < g_list_model_get_n_items (list); i++)
    {
      g_autoptr (GcalConferenceConnection) c = g_list_model_get_item (list, i);
      if (g_strcmp0 (gcal_conference_connection_get_uuid (c), uuid) == 0)
        return g_steal_pointer (&c);
    }
  return NULL;
}
void
gcal_conference_oauth_connect_async (GcalConferenceOAuth *self, const char *provider, const char *existing_uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = new_flow (self, provider, gcal_conference_oauth_connect_async, cancel, callback, data);
  OAuthFlow *flow = g_task_get_task_data (task);
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  g_autoptr (GError) error = NULL;
  g_autoptr (GUri) registered = NULL;
  g_autoptr (GSocketAddress) address = NULL;
  g_autofree char *challenge = NULL;
  g_autofree char *query = NULL;
  g_autofree char *authorization = NULL;
  g_autoptr (GChecksum) checksum = NULL;
  guchar digest[32];
  gsize size = sizeof digest;
  GSList *uris;

  if (flow->done)
    return;
  if (existing_uuid)
    {
      flow->existing = find_connection (priv, existing_uuid);
      if (!flow->existing || g_strcmp0 (provider, gcal_conference_connection_get_provider (flow->existing)))
        {
          fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "The existing conference connection is unavailable");
          return;
        }
      if (g_hash_table_contains (priv->refreshing, existing_uuid))
        {
          fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Conference credentials are already being updated");
          return;
        }
      g_hash_table_add (priv->refreshing, g_strdup (existing_uuid));
      flow->locked = TRUE;
    }
  flow->state = random_value (&error);
  flow->verifier = flow->state ? random_value (&error) : NULL;
  if (!flow->verifier)
    {
      finish_flow (task, g_steal_pointer (&error));
      return;
    }
  registered = g_uri_parse (flow->config->redirect_uri, G_URI_FLAGS_NONE, NULL);
  address = g_inet_socket_address_new_from_string ("127.0.0.1", MAX (g_uri_get_port (registered), 0));
  flow->server = soup_server_new (NULL, NULL);
  if (!soup_server_listen (flow->server, address, 0, &error))
    {
      fail_flow (task, G_IO_ERROR, G_IO_ERROR_ADDRESS_IN_USE, "The local sign-in callback could not be opened");
      return;
    }
  uris = soup_server_get_uris (flow->server);
  flow->redirect = g_strdup_printf ("http://127.0.0.1:%d%s", g_uri_get_port (uris->data), g_uri_get_path (registered));
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
  soup_server_add_handler (flow->server, NULL, on_callback, g_object_ref (task), g_object_unref);
  checksum = g_checksum_new (G_CHECKSUM_SHA256);
  g_checksum_update (checksum, (const guchar *) flow->verifier, strlen (flow->verifier));
  g_checksum_get_digest (checksum, digest, &size);
  challenge = base64url (digest, size);
  query = soup_form_encode ("response_type", "code", "client_id", flow->config->client_id,
                            "redirect_uri", flow->redirect, "scope", flow->config->scopes,
                            "state", flow->state, "code_challenge", challenge, "code_challenge_method", "S256",
                            "access_type", "offline", "prompt", "consent", NULL);
  authorization = g_strconcat (flow->config->authorization_uri, "?", query, NULL);
  GCAL_CONFERENCE_OAUTH_GET_CLASS (self)->launch_async (self, authorization, flow->network, on_browser_launched, g_object_ref (task));
}
GcalConferenceConnection *
gcal_conference_oauth_connect_finish (GcalConferenceOAuth *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_oauth_connect_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
static void
on_credentials_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  OAuthFlow *flow = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  GcalConferenceTokens *tokens = gcal_conference_credentials_load_finish (GCAL_CONFERENCE_CREDENTIALS (source), result, &error);
  if (flow->done)
    {
      gcal_conference_tokens_free (tokens);
      return;
    }
  flow->tokens = tokens;
  if (!tokens || !tokens->refresh_token || !*tokens->refresh_token)
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Conference credentials require sign-in again");
      return;
    }
  exchange (task, NULL);
}
void
gcal_conference_oauth_refresh_async (GcalConferenceOAuth *self, GcalConferenceConnection *connection, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = new_flow (self, gcal_conference_connection_get_provider (connection), gcal_conference_oauth_refresh_async, cancel, callback, data);
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  OAuthFlow *flow = g_task_get_task_data (task);
  if (flow->done)
    return;
  const char *uuid = gcal_conference_connection_get_uuid (connection);
  if (g_hash_table_contains (priv->refreshing, uuid))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Conference credentials are already being refreshed");
      return;
    }
  if (gcal_conference_store_is_disconnected (priv->store, uuid))
    {
      fail_flow (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Reconnect this conference identity before using it");
      return;
    }
  flow->existing = g_object_ref (connection);
  flow->refresh = TRUE;
  flow->locked = TRUE;
  g_hash_table_add (priv->refreshing, g_strdup (uuid));
  gcal_conference_credentials_load_async (priv->credentials, connection, flow->network, on_credentials_loaded, g_object_ref (task));
}
GcalConferenceTokens *
gcal_conference_oauth_refresh_finish (GcalConferenceOAuth *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_oauth_refresh_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
gboolean
gcal_conference_oauth_register (GcalConferenceOAuth *self, const GcalConferenceOAuthConfig *config, GError **error)
{
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  g_autoptr (GUri) redirect = config->redirect_uri ? g_uri_parse (config->redirect_uri, G_URI_FLAGS_NONE, NULL) : NULL;
  const char *endpoints[] = { config->authorization_uri, config->token_uri, config->identity_uri };
  if (!config->provider_id || !config->client_id || !config->issuer || !*config->issuer ||
      !config->subject_member || !*config->subject_member || !config->scopes || !*config->scopes || !redirect ||
      g_strcmp0 (g_uri_get_scheme (redirect), "http") || g_strcmp0 (g_uri_get_host (redirect), "127.0.0.1") ||
      !g_uri_get_path (redirect) || !*g_uri_get_path (redirect) || g_uri_get_query (redirect) ||
      g_uri_get_fragment (redirect) || g_uri_get_userinfo (redirect))
    goto invalid;
  for (guint i = 0; i < G_N_ELEMENTS (endpoints); i++)
    {
      g_autoptr (GcalConferenceHttpRequest) probe = gcal_conference_http_request_new ("GET", endpoints[i], NULL, NULL, NULL, NULL);
      g_autoptr (GUri) uri = endpoints[i] ? g_uri_parse (endpoints[i], G_URI_FLAGS_NONE, NULL) : NULL;
      if (!probe || g_uri_get_query (uri))
        goto invalid;
    }
  if (config->organization_uri)
    {
      g_autoptr (GcalConferenceHttpRequest) probe = gcal_conference_http_request_new ("GET", config->organization_uri, NULL, NULL, NULL, NULL);
      if (!probe || g_strcmp0 (config->provider_id, "teams"))
        goto invalid;
    }
  /* Field types/order are deliberately identical, but copy explicitly rather
   * than alias the public borrowed metadata struct as private owned storage. */
  OAuthConfig borrowed = { (char *) config->provider_id, (char *) config->client_id,
                           (char *) config->authorization_uri, (char *) config->token_uri, (char *) config->identity_uri,
                           (char *) config->issuer, (char *) config->subject_member, (char *) config->email_member,
                           (char *) config->name_member, (char *) config->redirect_uri, (char *) config->scopes, (char *) config->organization_uri };
  g_hash_table_replace (priv->configs, g_strdup (config->provider_id), config_copy (&borrowed));
  return TRUE;
invalid:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid native conference OAuth configuration");
  return FALSE;
}
gboolean
gcal_conference_oauth_is_configured (GcalConferenceOAuth *self, const char *provider)
{
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  OAuthConfig *config = g_hash_table_lookup (priv->configs, provider);
  return config && *config->client_id;
}
static void
gcal_conference_oauth_get_property (GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GcalConferenceOAuthPrivate *p = gcal_conference_oauth_get_instance_private (GCAL_CONFERENCE_OAUTH (object));
  switch (id)
    {
    case PROP_HTTP:
      g_value_set_object (value, p->http);
      break;
    case PROP_CREDENTIALS:
      g_value_set_object (value, p->credentials);
      break;
    case PROP_STORE:
      g_value_set_object (value, p->store);
      break;
    case PROP_TIMEOUT:
      g_value_set_uint (value, p->timeout_ms);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
    }
}
static void
gcal_conference_oauth_set_property (GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
  GcalConferenceOAuthPrivate *p = gcal_conference_oauth_get_instance_private (GCAL_CONFERENCE_OAUTH (object));
  switch (id)
    {
    case PROP_HTTP:
      g_set_object (&p->http, g_value_get_object (value));
      break;
    case PROP_CREDENTIALS:
      g_set_object (&p->credentials, g_value_get_object (value));
      break;
    case PROP_STORE:
      g_set_object (&p->store, g_value_get_object (value));
      break;
    case PROP_TIMEOUT:
      p->timeout_ms = g_value_get_uint (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
    }
}
static void
gcal_conference_oauth_finalize (GObject *object)
{
  GcalConferenceOAuthPrivate *p = gcal_conference_oauth_get_instance_private (GCAL_CONFERENCE_OAUTH (object));
  g_clear_object (&p->http);
  g_clear_object (&p->credentials);
  g_clear_object (&p->store);
  g_hash_table_unref (p->configs);
  g_hash_table_unref (p->refreshing);
  G_OBJECT_CLASS (gcal_conference_oauth_parent_class)->finalize (object);
}
static void
gcal_conference_oauth_class_init (GcalConferenceOAuthClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  object_class->get_property = gcal_conference_oauth_get_property;
  object_class->set_property = gcal_conference_oauth_set_property;
  object_class->finalize = gcal_conference_oauth_finalize;
  klass->launch_async = native_launch_async;
  properties[PROP_HTTP] = g_param_spec_object ("http", NULL, NULL, GCAL_TYPE_CONFERENCE_HTTP, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  properties[PROP_CREDENTIALS] = g_param_spec_object ("credentials", NULL, NULL, GCAL_TYPE_CONFERENCE_CREDENTIALS, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  properties[PROP_STORE] = g_param_spec_object ("store", NULL, NULL, GCAL_TYPE_CONFERENCE_STORE, G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  properties[PROP_TIMEOUT] = g_param_spec_uint ("timeout-ms", NULL, NULL, 100, 600000, 180000, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (object_class, N_PROPS, properties);
}
static void
gcal_conference_oauth_init (GcalConferenceOAuth *self)
{
  GcalConferenceOAuthPrivate *p = gcal_conference_oauth_get_instance_private (self);
  p->configs = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) config_free);
  p->refreshing = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  p->timeout_ms = 180000;
}
GcalConferenceOAuth *
gcal_conference_oauth_new (GcalConferenceHttp *http, GcalConferenceCredentials *credentials, GcalConferenceStore *store)
{
  return g_object_new (GCAL_TYPE_CONFERENCE_OAUTH, "http", http, "credentials", credentials, "store", store, NULL);
}

static void
on_disconnected_credentials (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (g_task_get_source_object (task));
  const char *uuid = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  gboolean removed = gcal_conference_credentials_remove_finish (GCAL_CONFERENCE_CREDENTIALS (source), result, &error);
  g_hash_table_remove (priv->refreshing, uuid);
  if (removed) g_task_return_boolean (task, TRUE);
  else g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Connection disabled, but secure credentials could not be removed. Retry disconnect.");
}
void
gcal_conference_oauth_disconnect_async (GcalConferenceOAuth *self, const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  GcalConferenceOAuthPrivate *priv = gcal_conference_oauth_get_instance_private (self);
  g_autoptr (GcalConferenceConnection) connection = find_connection (priv, uuid);
  g_autoptr (GError) error = NULL;
  g_task_set_source_tag (task, gcal_conference_oauth_disconnect_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task)) return;
  if (!connection || g_hash_table_contains (priv->refreshing, uuid))
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Connection unavailable or credentials are being updated. Retry after sign-in finishes."); return; }
  /* Share the reconnect/refresh lock: no delayed token rotation can resurrect
   * credentials after the purge. Persist disabling before touching keyring. */
  g_hash_table_add (priv->refreshing, g_strdup (uuid));
  if (!gcal_conference_store_disconnect (priv->store, uuid, &error))
    { g_hash_table_remove (priv->refreshing, uuid); g_task_return_error (task, g_steal_pointer (&error)); return; }
  g_task_set_task_data (task, g_strdup (uuid), g_free);
  gcal_conference_credentials_remove_async (priv->credentials, connection, NULL, on_disconnected_credentials, g_object_ref (task));
}
gboolean
gcal_conference_oauth_disconnect_finish (GcalConferenceOAuth *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_oauth_disconnect_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
