/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-oauth.h"
#include <glib/gstdio.h>
#include <libsoup/soup.h>

static void
completed (GObject *s, GAsyncResult *r, gpointer p)
{
  *(GAsyncResult **) p = g_object_ref (r);
}
static GAsyncResult *
await_result (GAsyncResult **r)
{
  gint64 deadline = g_get_monotonic_time () + 15 * G_TIME_SPAN_SECOND;
  while (!*r && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_nonnull (*r);
  return g_steal_pointer (r);
}

typedef struct
{
  GcalConferenceOAuth parent_instance;
  char *uri;
} TestOAuth;
typedef GcalConferenceOAuthClass TestOAuthClass;
G_DEFINE_TYPE (TestOAuth, test_oauth, GCAL_TYPE_CONFERENCE_OAUTH)
static void
launch (GcalConferenceOAuth *self, const char *uri, GCancellable *c, GAsyncReadyCallback cb, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, c, cb, data);
  g_free (((TestOAuth *) self)->uri);
  ((TestOAuth *) self)->uri = g_strdup (uri);
  g_task_return_boolean (task, TRUE);
}
static void
test_oauth_finalize (GObject *o)
{
  g_free (((TestOAuth *) o)->uri);
  G_OBJECT_CLASS (test_oauth_parent_class)->finalize (o);
}
static void
test_oauth_class_init (TestOAuthClass *c)
{
  c->launch_async = launch;
  G_OBJECT_CLASS (c)->finalize = test_oauth_finalize;
}
static void
test_oauth_init (TestOAuth *s)
{
}

/* Credential serialization is covered by credentials tests. This backend
 * lets the OAuth test control whether the secure write is confirmed. */
typedef struct
{
  GcalConferenceCredentials parent_instance;
  char *secret;
  gboolean locked;
  guint writes;
} MemoryCredentials;
typedef GcalConferenceCredentialsClass MemoryCredentialsClass;
G_DEFINE_TYPE (MemoryCredentials, memory_credentials, GCAL_TYPE_CONFERENCE_CREDENTIALS)
static void
read_secret (GcalConferenceCredentials *s, GHashTable *a, GCancellable *c, GAsyncReadyCallback cb, gpointer d)
{
  g_autoptr (GTask) t = g_task_new (s, c, cb, d);
  g_task_return_pointer (t, g_strdup (((MemoryCredentials *) s)->secret), g_free);
}
static void
write_secret (GcalConferenceCredentials *s, GHashTable *a, const char *secret, GCancellable *c, GAsyncReadyCallback cb, gpointer d)
{
  MemoryCredentials *self = (MemoryCredentials *) s;
  g_autoptr (GTask) t = g_task_new (s, c, cb, d);
  self->writes++;
  if (self->locked)
    g_task_return_new_error (t, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Keyring locked");
  else
    {
      g_free (self->secret);
      self->secret = g_strdup (secret);
      g_task_return_boolean (t, TRUE);
    }
}
static void
memory_finalize (GObject *s)
{
  g_free (((MemoryCredentials *) s)->secret);
  G_OBJECT_CLASS (memory_credentials_parent_class)->finalize (s);
}
static void
memory_credentials_class_init (MemoryCredentialsClass *c)
{
  c->read_async = read_secret;
  c->write_async = write_secret;
  G_OBJECT_CLASS (c)->finalize = memory_finalize;
}
static void
memory_credentials_init (MemoryCredentials *s)
{
}

typedef struct
{
  SoupServer *server;
  GcalConferenceOAuth *oauth;
  GcalConferenceStore *store;
  MemoryCredentials *credentials;
  SoupSession *browser;
  char *directory;
  char *database;
  char *base;
  char *challenge;
  char *subject;
  char *tenant;
  guint exchanges;
  gboolean malformed;
  gboolean revoked;
  gboolean denied_scope;
} Fixture;

static char *
b64url (const guchar *bytes, gsize size)
{
  char *s = g_base64_encode (bytes, size);
  g_strdelimit (s, "+", '-');
  g_strdelimit (s, "/", '_');
  char *padding = strchr (s, '=');
  if (padding)
    *padding = 0;
  return s;
}
static void
service (SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
  Fixture *f = data;
  const char *response;
  g_autofree char *identity = NULL;

  if (g_str_equal (path, "/token"))
    {
      SoupMessageBody *body = soup_server_message_get_request_body (message);
      g_autoptr (GHashTable) form = soup_form_decode (body->data);
      const char *grant = g_hash_table_lookup (form, "grant_type");
      f->exchanges++;
      g_assert_null (soup_message_headers_get_one (soup_server_message_get_request_headers (message), "Authorization"));
      g_assert_null (g_hash_table_lookup (form, "client_secret"));
      if (g_strcmp0 (grant, "authorization_code") == 0)
        {
          const char *verifier = g_hash_table_lookup (form, "code_verifier");
          guchar digest[32];
          gsize length = sizeof digest;
          g_autoptr (GChecksum) checksum = g_checksum_new (G_CHECKSUM_SHA256);
          g_autofree char *challenge = NULL;
          g_assert_cmpuint (strlen (verifier), >=, 43);
          g_checksum_update (checksum, (const guchar *) verifier, strlen (verifier));
          g_checksum_get_digest (checksum, digest, &length);
          challenge = b64url (digest, length);
          g_assert_cmpstr (challenge, ==, f->challenge);
        }
      else
        {
          g_assert_cmpstr (grant, ==, "refresh_token");
          g_assert_cmpstr (g_hash_table_lookup (form, "refresh_token"), ==, "refresh-one");
        }
      response = f->denied_scope ? "{\"access_token\":\"access-one\",\"refresh_token\":\"refresh-one\",\"token_type\":\"Bearer\",\"expires_in\":3600,\"scope\":\"profile\"}" : f->revoked                            ? "{\"error\":\"invalid_grant\",\"error_description\":\"private@example.org\"}"
                                                                                                                                                                           : f->malformed                            ? "{\"access_token\":12}"
                                                                                                                                                                           : g_strcmp0 (grant, "refresh_token") == 0 ? "{\"access_token\":\"access-two\",\"refresh_token\":\"refresh-two\",\"token_type\":\"Bearer\",\"expires_in\":3600,\"scope\":\"meetings\"}"
                                                                                                                                                                                                                     : "{\"access_token\":\"access-one\",\"refresh_token\":\"refresh-one\",\"token_type\":\"Bearer\",\"expires_in\":3600,\"scope\":\"meetings\"}";
      soup_server_message_set_status (message, f->revoked ? 400 : 200, NULL);
    }
  else if (g_str_equal (path, "/organization"))
    {
      g_assert_nonnull (soup_message_headers_get_one (soup_server_message_get_request_headers (message), "Authorization"));
      identity = g_strdup_printf ("{\"value\":[{\"id\":\"%s\"}]}", f->tenant);
      response = identity;
      soup_server_message_set_status (message, 200, NULL);
    }
  else
    {
      g_assert_nonnull (soup_message_headers_get_one (soup_server_message_get_request_headers (message), "Authorization"));
      identity = g_strdup_printf ("{\"id\":\"%s\",\"email\":\"different@example.net\",\"name\":\"Meeting host\"}", f->subject);
      response = identity;
      soup_server_message_set_status (message, 200, NULL);
    }
  soup_server_message_set_response (message, "application/json", SOUP_MEMORY_COPY, response, strlen (response));
}
static void
setup (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) file = NULL;
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  g_autofree char *token = NULL;
  g_autofree char *identity = NULL;
  GSList *uris;

  f->directory = g_dir_make_tmp ("calendar-oauth-XXXXXX", &error);
  f->database = g_build_filename (f->directory, "connections.db", NULL);
  file = g_file_new_for_path (f->database);
  f->store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  f->credentials = g_object_new (memory_credentials_get_type (), NULL);
  f->oauth = g_object_new (test_oauth_get_type (), "http", http, "credentials", f->credentials, "store", f->store, NULL);
  f->server = soup_server_new (NULL, NULL);
  g_assert_true (soup_server_listen_local (f->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
  uris = soup_server_get_uris (f->server);
  f->base = g_uri_to_string (uris->data);
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
  token = g_strconcat (f->base, "token", NULL);
  identity = g_strconcat (f->base, "identity", NULL);
  GcalConferenceOAuthConfig config = { "zoom", "public-client", f->base, token, identity,
                                       "https://zoom.us", "id", "email", "name", "http://127.0.0.1:0/callback", "meetings" };
  g_assert_true (gcal_conference_oauth_register (f->oauth, &config, &error));
  g_assert_no_error (error);
  f->browser = soup_session_new ();
  f->subject = g_strdup ("host-one");
  soup_server_add_handler (f->server, NULL, service, f, NULL);
}
static void
teardown (Fixture *f, gconstpointer unused)
{
  g_clear_object (&f->oauth);
  g_clear_object (&f->store);
  g_clear_object (&f->credentials);
  g_clear_object (&f->browser);
  g_clear_object (&f->server);
  g_unlink (f->database);
  g_rmdir (f->directory);
  g_free (f->database);
  g_free (f->directory);
  g_free (f->base);
  g_free (f->subject);
  g_free (f->tenant);
  g_free (f->challenge);
}
static char *
callback_uri (Fixture *f, gboolean wrong_state, gboolean wrong_path)
{
  TestOAuth *browser = (TestOAuth *) f->oauth;
  gint64 deadline = g_get_monotonic_time () + 15 * G_TIME_SPAN_SECOND;
  while (!browser->uri && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_nonnull (browser->uri);
  g_autoptr (GUri) uri = g_uri_parse (browser->uri, G_URI_FLAGS_NONE, NULL);
  g_autoptr (GHashTable) form = soup_form_decode (g_uri_get_query (uri));
  const char *redirect = g_hash_table_lookup (form, "redirect_uri");
  const char *state = g_hash_table_lookup (form, "state");
  g_assert_cmpstr (g_hash_table_lookup (form, "code_challenge_method"), ==, "S256");
  g_assert_cmpuint (strlen (state), >=, 43);
  g_free (f->challenge);
  f->challenge = g_strdup (g_hash_table_lookup (form, "code_challenge"));
  return g_strdup_printf ("%s%s?state=%s&code=one-use-code", redirect, wrong_path ? "/wrong" : "", wrong_state ? "wrong" : state);
}
static void
browser_finished (GObject *source, GAsyncResult *result, gpointer data)
{
  GBytes *bytes = soup_session_send_and_read_finish (SOUP_SESSION (source), result, NULL);
  if (bytes)
    g_bytes_unref (bytes);
  *(gboolean *) data = TRUE;
}
static guint
visit (Fixture *f, const char *uri)
{
  g_autoptr (SoupMessage) message = soup_message_new ("GET", uri);
  gboolean done = FALSE;
  soup_session_send_and_read_async (f->browser, message, G_PRIORITY_DEFAULT, NULL, browser_finished, &done);
  gint64 deadline = g_get_monotonic_time () + 15 * G_TIME_SPAN_SECOND;
  while (!done && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_true (done);
  return soup_message_get_status (message);
}
static GcalConferenceConnection *
connect_host (Fixture *f, const char *uuid, GError **error)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autofree char *uri = NULL;
  g_clear_pointer (&((TestOAuth *) f->oauth)->uri, g_free);
  g_test_message ("Starting connect");
  gcal_conference_oauth_connect_async (f->oauth, "zoom", uuid, NULL, completed, &pending);
  g_test_message ("Waiting for launch");
  uri = callback_uri (f, FALSE, FALSE);
  g_test_message ("Visiting callback");
  visit (f, uri);
  g_test_message ("Awaiting identity result");
  result = await_result (&pending);
  g_test_message ("Finishing connect");
  return gcal_conference_oauth_connect_finish (f->oauth, result, error);
}
static void
pkce_state_and_refresh (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = NULL;
  g_autoptr (GcalConferenceTokens) tokens = NULL;
  g_autofree char *wrong_state = NULL;
  g_autofree char *wrong_path = NULL;
  g_autofree char *valid = NULL;

  gcal_conference_oauth_connect_async (f->oauth, "zoom", NULL, NULL, completed, &pending);
  wrong_state = callback_uri (f, TRUE, FALSE);
  wrong_path = callback_uri (f, FALSE, TRUE);
  valid = callback_uri (f, FALSE, FALSE);
  g_assert_cmpuint (visit (f, wrong_state), ==, 400);
  g_assert_cmpuint (visit (f, wrong_path), ==, 404);
  g_assert_cmpuint (f->exchanges, ==, 0);
  g_assert_null (pending);
  visit (f, valid);
  result = await_result (&pending);
  connection = gcal_conference_oauth_connect_finish (f->oauth, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (connection);
  g_assert_cmpstr (gcal_conference_connection_get_subject (connection), ==, "host-one");
  g_assert_cmpuint (f->credentials->writes, ==, 1);
  visit (f, valid); /* listener closed, code cannot be exchanged twice */
  g_assert_cmpuint (f->exchanges, ==, 1);
  g_clear_object (&result);
  gcal_conference_oauth_refresh_async (f->oauth, connection, NULL, completed, &pending);
  result = await_result (&pending);
  tokens = gcal_conference_oauth_refresh_finish (f->oauth, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (tokens->refresh_token, ==, "refresh-two");
  g_assert_cmpuint (f->credentials->writes, ==, 2);
}
static void
identity_mismatch (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_host (f, NULL, &error);
  g_autoptr (GcalConferenceConnection) mismatch = NULL;
  g_assert_no_error (error);
  g_free (f->subject);
  f->subject = g_strdup ("other-host");
  mismatch = connect_host (f, gcal_conference_connection_get_uuid (connection), &error);
  g_assert_null (mismatch);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_assert_cmpuint (f->credentials->writes, ==, 1);
}
static void
storage_failure (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = NULL;
  g_autoptr (GListModel) connections = NULL;
  f->credentials->locked = TRUE;
  connection = connect_host (f, NULL, &error);
  g_assert_null (connection);
  g_assert_nonnull (error);
  connections = gcal_conference_store_list_all_connections (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (connections), ==, 0);
}
static void
malformed_token (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = NULL;
  f->malformed = TRUE;
  connection = connect_host (f, NULL, &error);
  g_assert_null (connection);
  g_assert_nonnull (error);
  g_assert_cmpuint (f->credentials->writes, ==, 0);
}
static void
cancel_timeout_disabled (Fixture *f, gconstpointer unused)
{
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_oauth_connect_async (f->oauth, "meet", NULL, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_oauth_connect_finish (f->oauth, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_clear_error (&error);
  g_clear_object (&result);
  gcal_conference_oauth_connect_async (f->oauth, "zoom", NULL, cancel, completed, &pending);
  g_cancellable_cancel (cancel);
  result = await_result (&pending);
  g_assert_null (gcal_conference_oauth_connect_finish (f->oauth, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  g_clear_object (&result);
  g_object_set (f->oauth, "timeout-ms", 100u, NULL);
  gcal_conference_oauth_connect_async (f->oauth, "zoom", NULL, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_oauth_connect_finish (f->oauth, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
  g_assert_cmpuint (f->exchanges, ==, 0);
}
static void
revoked_refresh_and_failed_rotation (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_host (f, NULL, &error);
  g_autoptr (GcalConferenceTokens) tokens = NULL;
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_assert_no_error (error);
  f->revoked = TRUE;
  gcal_conference_oauth_refresh_async (f->oauth, connection, NULL, completed, &pending);
  result = await_result (&pending);
  tokens = gcal_conference_oauth_refresh_finish (f->oauth, result, &error);
  g_assert_null (tokens);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_assert_null (strstr (error->message, "private@example.org"));
  g_assert_cmpuint (f->credentials->writes, ==, 1);
  g_clear_error (&error);
  g_clear_object (&result);
  f->revoked = FALSE;
  f->credentials->locked = TRUE;
  gcal_conference_oauth_refresh_async (f->oauth, connection, NULL, completed, &pending);
  result = await_result (&pending);
  tokens = gcal_conference_oauth_refresh_finish (f->oauth, result, &error);
  g_assert_null (tokens);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
}
static void
denied_scope_is_unavailable (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = NULL;
  f->denied_scope = TRUE;
  connection = connect_host (f, NULL, &error);
  g_assert_null (connection);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_cmpuint (f->credentials->writes, ==, 0);
}

static void
concurrent_reconnect_is_serialized (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_host (f, NULL, &error);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_autoptr (GAsyncResult) result = NULL;
  GAsyncResult *first = NULL, *second = NULL;
  g_assert_no_error (error);
  gcal_conference_oauth_connect_async (f->oauth, "zoom", gcal_conference_connection_get_uuid (connection), cancel, completed, &first);
  gcal_conference_oauth_refresh_async (f->oauth, connection, NULL, completed, &second);
  result = await_result (&second);
  g_assert_null (gcal_conference_oauth_refresh_finish (f->oauth, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  g_clear_object (&result);
  gcal_conference_oauth_disconnect_async (f->oauth, gcal_conference_connection_get_uuid (connection), NULL, completed, &second);
  result = await_result (&second);
  g_assert_false (gcal_conference_oauth_disconnect_finish (f->oauth, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_false (gcal_conference_store_is_disconnected (f->store, gcal_conference_connection_get_uuid (connection)));
  g_clear_error (&error); g_clear_object (&result);
  g_cancellable_cancel (cancel);
  result = await_result (&first);
  g_assert_null (gcal_conference_oauth_connect_finish (f->oauth, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static void
teams_reconnect_rejects_changed_tenant_and_personal (Fixture *f, gconstpointer unused)
{
  g_autofree char *token = g_strconcat (f->base, "token", NULL);
  g_autofree char *identity = g_strconcat (f->base, "identity", NULL);
  g_autofree char *organization = g_strconcat (f->base, "organization", NULL);
  GcalConferenceOAuthConfig config = { "teams", "native-client", f->base, token, identity,
                                       "https://login.microsoftonline.com/organizations/v2.0", "id", "email", "name",
                                       "http://127.0.0.1:0/callback", "meetings", organization };
  g_assert_true (gcal_conference_oauth_register (f->oauth, &config, NULL));
  g_free (f->subject);
  f->subject = g_strdup ("dc17674c-81d9-4adb-bfb2-8f6a442e4622");
  const char *tenants[] = { "72f988bf-86f1-41af-91ab-2d7cd011db47", "909c6581-5130-43e9-88f3-fcb3582cde38", "9188040d-6c67-4c5b-b112-36a304b66dad" };
  g_autoptr (GcalConferenceConnection) connection = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (tenants); i++)
    {
      GAsyncResult *pending = NULL;
      g_autoptr (GAsyncResult) result = NULL;
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalConferenceConnection) connected = NULL;
      g_clear_pointer (&((TestOAuth *) f->oauth)->uri, g_free);
      g_free (f->tenant);
      f->tenant = g_strdup (tenants[i]);
      gcal_conference_oauth_connect_async (f->oauth, "teams", i == 1 ? gcal_conference_connection_get_uuid (connection) : NULL, NULL, completed, &pending);
      g_autofree char *uri = callback_uri (f, FALSE, FALSE);
      visit (f, uri);
      result = await_result (&pending);
      connected = gcal_conference_oauth_connect_finish (f->oauth, result, &error);
      if (i == 0)
        {
          g_assert_no_error (error);
          g_assert_cmpstr (gcal_conference_connection_get_issuer (connected), ==, "https://login.microsoftonline.com/72f988bf-86f1-41af-91ab-2d7cd011db47/v2.0");
          connection = g_object_ref (connected);
        }
      else
        {
          g_assert_null (connected);
          g_assert_error (error, GCAL_CONFERENCE_ERROR, (i == 1 ? GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH : GCAL_CONFERENCE_ERROR_INELIGIBLE));
        }
      g_assert_cmpuint (f->credentials->writes, ==, 1);
    }
}

static void
denied_callback_flushes_response (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;
  g_clear_pointer (&((TestOAuth *) f->oauth)->uri, g_free);
  gcal_conference_oauth_connect_async (f->oauth, "zoom", NULL, NULL, completed, &pending);
  g_autofree char *valid = callback_uri (f, FALSE, FALSE);
  g_autofree char *denied = g_strdup (valid);
  char *code_param = strstr (denied, "&code=one-use-code");
  g_assert_nonnull (code_param);
  *code_param = '\0';
  g_autofree char *denied_uri = g_strconcat (denied, "&error=access_denied", NULL);
  g_assert_cmpuint (visit (f, denied_uri), ==, 200);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_null (gcal_conference_oauth_connect_finish (f->oauth, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_assert_cmpuint (f->exchanges, ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/oauth/pkce-state-refresh", Fixture, NULL, setup, pkce_state_and_refresh, teardown);
  g_test_add ("/oauth/identity-mismatch", Fixture, NULL, setup, identity_mismatch, teardown);
  g_test_add ("/oauth/storage-failure", Fixture, NULL, setup, storage_failure, teardown);
  g_test_add ("/oauth/malformed-token", Fixture, NULL, setup, malformed_token, teardown);
  g_test_add ("/oauth/cancel-timeout-disabled", Fixture, NULL, setup, cancel_timeout_disabled, teardown);
  g_test_add ("/oauth/revoked-and-failed-rotation", Fixture, NULL, setup, revoked_refresh_and_failed_rotation, teardown);
  g_test_add ("/oauth/concurrent-reconnect", Fixture, NULL, setup, concurrent_reconnect_is_serialized, teardown);
  g_test_add ("/oauth/denied-scope", Fixture, NULL, setup, denied_scope_is_unavailable, teardown);
  g_test_add ("/oauth/denied-callback", Fixture, NULL, setup, denied_callback_flushes_response, teardown);
  g_test_add ("/oauth/teams-reconnect-tenant", Fixture, NULL, setup, teams_reconnect_rejects_changed_tenant_and_personal, teardown);
  return g_test_run ();
}
