/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-http.h"
#include "gcal-conference-provider.h"
#include "gcal-conference-test-provider.h"
#include <libsoup/soup.h>

static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}

static GAsyncResult *
await_result (GAsyncResult **result)
{
  while (!*result)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (result);
}

static guint target_hits;
static guint limited_hits;
static void
conditional_handler (SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
  g_assert_cmpstr (soup_message_headers_get_one (soup_server_message_get_request_headers (message), "If-Match"), ==, "\"revision-one\"");
  soup_server_message_set_status (message, 412, NULL);
}
static void
conditional_write (void)
{
  g_autoptr (SoupServer) server = soup_server_new (NULL, NULL);
  soup_server_add_handler (server, NULL, conditional_handler, NULL, NULL);
  g_assert_true (soup_server_listen_local (server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
  GSList *uris = soup_server_get_uris (server);
  g_autofree char *uri = g_uri_to_string (uris->data);
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new_conditional ("PATCH", uri, NULL, NULL, NULL, "\"revision-one\"", &error);
  g_assert_no_error (error);
  GAsyncResult *pending = NULL;
  gcal_conference_http_send_async (http, request, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_http_send_finish (http, result, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (gcal_conference_http_response_get_status (response), ==, 412);
  g_autoptr (GcalConferenceHttpRequest) invalid = gcal_conference_http_request_new_conditional ("PATCH", uri, NULL, NULL, NULL, "etag\r\nAuthorization: leak", &error);
  g_assert_null (invalid);
  g_assert_nonnull (error);
}
static void
server_handler (SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
  if (g_str_equal (path, "/redirect"))
    soup_server_message_set_redirect (message, SOUP_STATUS_FOUND, data);
  else if (g_str_equal (path, "/limited"))
    {
      limited_hits++;
      soup_server_message_set_status (message, 429, NULL);
      soup_message_headers_append (soup_server_message_get_response_headers (message), "Retry-After", "9999999");
      soup_server_message_set_response (message, "application/json", SOUP_MEMORY_STATIC,
                                        "{\"error\":\"secret-token@example.org\"}", strlen ("{\"error\":\"secret-token@example.org\"}"));
    }
  else
    {
      target_hits++;
      soup_server_message_set_status (message, SOUP_STATUS_OK, NULL);
      soup_server_message_set_response (message, "application/json", SOUP_MEMORY_STATIC, "{}", 2);
    }
}

static char *
server_uri (SoupServer *server, const char *path)
{
  GSList *uris = soup_server_get_uris (server);
  g_autofree char *base = g_uri_to_string (uris->data);
  char *uri = g_strconcat (base, path, NULL);
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
  return uri;
}

static void
redirects_and_error_redaction (void)
{
  g_autoptr (SoupServer) target = soup_server_new (NULL, NULL);
  g_autoptr (SoupServer) origin = soup_server_new (NULL, NULL);
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  g_autoptr (GError) error = NULL;
  g_autofree char *target_uri = NULL;
  g_autofree char *origin_uri = NULL;
  g_autoptr (GcalConferenceHttpRequest) request = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  GAsyncResult *pending = NULL;

  g_assert_true (soup_server_listen_local (target, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
  target_uri = server_uri (target, "target");
  soup_server_add_handler (target, NULL, server_handler, NULL, NULL);
  g_assert_true (soup_server_listen_local (origin, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &error));
  soup_server_add_handler (origin, NULL, server_handler, target_uri, NULL);
  origin_uri = server_uri (origin, "redirect");
  request = gcal_conference_http_request_new ("GET", origin_uri, "secret-token", NULL, NULL, &error);
  g_assert_no_error (error);
  gcal_conference_http_send_async (http, request, NULL, completed, &pending);
  result = await_result (&pending);
  response = gcal_conference_http_send_finish (http, result, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (gcal_conference_http_response_get_status (response), ==, 302);
  g_assert_cmpuint (target_hits, ==, 0);
  g_assert_false (gcal_conference_http_response_check (response, &error));
  g_assert_null (strstr (error->message, "secret-token"));
  g_clear_error (&error);
  g_clear_pointer (&request, gcal_conference_http_request_unref);
  g_clear_pointer (&response, gcal_conference_http_response_free);
  g_clear_object (&result);
  g_free (origin_uri);
  origin_uri = server_uri (origin, "limited");
  request = gcal_conference_http_request_new ("POST", origin_uri, "secret-token", "application/json", NULL, &error);
  gcal_conference_http_send_async (http, request, NULL, completed, &pending);
  result = await_result (&pending);
  response = gcal_conference_http_send_finish (http, result, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (gcal_conference_http_response_get_retry_after (response), ==, 300);
  g_assert_cmpuint (limited_hits, ==, 1);
  g_assert_false (gcal_conference_http_response_check (response, &error));
  g_assert_null (strstr (error->message, "secret-token"));
  g_assert_cmpuint (target_hits, ==, 0);
}

static void
invalid_requests (void)
{
  const char *uris[] = { "http://example.com/", "https://user:password@example.com/", "file:///tmp/tokens" };
  for (guint i = 0; i < G_N_ELEMENTS (uris); i++)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new ("GET", uris[i], "token", NULL, NULL, &error);
      g_assert_null (request);
      g_assert_nonnull (error);
      g_assert_null (strstr (error->message, "password"));
    }
}

static void
capabilities_and_owner_boundary (void)
{
  g_autoptr (GcalConferenceProvider) disabled = gcal_test_conference_provider_new (0);
  g_autoptr (GcalConferenceProvider) enabled = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE);
  g_autoptr (GcalConferenceConnection) host = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "zoom", "host", "issuer", "host@example.org", "Host", NULL);
  g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "Meeting", NULL, NULL, "UTC", FALSE);
  g_autoptr (GcalConferenceResource) resource = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;
  g_assert_cmpuint (gcal_conference_provider_get_capabilities (disabled), ==, 0);
  gcal_conference_provider_create_async (disabled, host, request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_create_finish (disabled, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (disabled), ==, 0);
  g_clear_error (&error);
  g_clear_object (&result);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_cancellable_cancel (cancel);
  gcal_conference_provider_create_async (enabled, host, request, cancel, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_create_finish (enabled, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (enabled), ==, 0);
  g_clear_error (&error);
  g_clear_object (&result);
  gcal_conference_provider_create_async (enabled, host, request, NULL, completed, &pending);
  result = await_result (&pending);
  resource = gcal_conference_provider_create_finish (enabled, result, &error);
  g_assert_no_error (error);
  g_assert_true (gcal_conference_provider_owns_resource (enabled, host, resource));
  g_clear_object (&result);
  g_free (resource->owner_subject);
  resource->owner_subject = g_strdup ("other-host");
  gcal_conference_provider_delete_async (enabled, host, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_false (gcal_conference_provider_delete_finish (enabled, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (enabled), ==, 1);
  g_clear_error (&error);
  g_clear_object (&result);
  gcal_conference_provider_reconcile_async (enabled, host, request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_reconcile_finish (enabled, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (enabled), ==, 1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conference-http/redirect-and-redaction", redirects_and_error_redaction);
  g_test_add_func ("/conference-http/invalid-request", invalid_requests);
  g_test_add_func ("/conference-http/conditional-write", conditional_write);
  g_test_add_func ("/conference-provider/capabilities-owner", capabilities_and_owner_boundary);
  return g_test_run ();
}
