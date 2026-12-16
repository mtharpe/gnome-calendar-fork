/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-test-provider.h"
#include "gcal-conference-zoom.h"
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
static void
completed (GObject *source, GAsyncResult *r, gpointer data)
{
  g_assert_null (*(GAsyncResult **) data);
  *(GAsyncResult **) data = g_object_ref (r);
}
static GAsyncResult *
await_result (GAsyncResult **r)
{
  while (!*r)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (r);
}
#define ZOOM_RESPONSE "{\"id\":12345678901,\"host_id\":\"verified-host\",\"join_url\":\"https://company.zoom.us/j/12345678901?pwd=public-passcode\",\"start_url\":\"https://zoom.us/s/12345678901?zak=HOST-ONLY-SECRET\"}"
typedef struct
{
  GcalConferenceHttp *http;
  GcalConferenceCredentials *credentials;
  GcalConferenceProvider *provider;
  GcalConferenceConnection *connection;
  GcalConferenceRequest *request;
} Fixture;
static void
setup (Fixture *f, gconstpointer unused)
{
  f->http = gcal_test_conference_http_new ();
  f->credentials = gcal_test_conference_credentials_new ();
  f->provider = gcal_conference_zoom_new_full (f->http, f->credentials, NULL, "test-public-client", "http://127.0.0.1:0/callback", TRUE);
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "zoom", "verified-host", "https://zoom.us", "host@example.org", "Host", NULL);
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_tokens_new ("fake-access-token", "fake-refresh-token", g_get_real_time () / G_USEC_PER_SEC + 3600, GCAL_ZOOM_SCOPES);
  GAsyncResult *pending = NULL;
  gcal_conference_credentials_replace_async (f->credentials, f->connection, tokens, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (f->credentials, result, NULL));
  g_autoptr (GDateTime) start = g_date_time_new_from_iso8601 ("2026-11-05T10:30:00-05:00", NULL);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 30);
  f->request = gcal_conference_request_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "Project meeting", start, end, "America/New_York", FALSE);
}
static void
teardown (Fixture *f, gconstpointer unused)
{
  g_clear_object (&f->provider);
  g_clear_object (&f->connection);
  g_clear_object (&f->credentials);
  g_clear_object (&f->http);
  gcal_conference_request_free (f->request);
}
static void
create_update_delete (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceResource) resource = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_http_enqueue (f->http, 201, ZOOM_RESPONSE);
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  resource = gcal_conference_provider_create_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resource);
  g_assert_cmpstr (resource->remote_id, ==, "12345678901");
  g_assert_cmpstr (resource->join_uri, ==, "https://company.zoom.us/j/12345678901?pwd=public-passcode");
  g_assert_null (resource->dial_in);
  g_assert_null (strstr (resource->join_uri, "HOST-ONLY-SECRET"));
  const GcalConferenceHttpRequest *sent = gcal_test_conference_http_get_request (f->http, 0);
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "POST");
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://api.zoom.us/v2/users/me/meetings");
  g_assert_cmpstr (gcal_conference_http_request_get_bearer (sent), ==, "fake-access-token");
  GBytes *body = gcal_conference_http_request_get_body (sent);
  g_autoptr (JsonParser) parser = json_parser_new ();
  gsize size;
  const char *bytes = g_bytes_get_data (body, &size);
  g_assert_true (json_parser_load_from_data (parser, bytes, size, NULL));
  JsonObject *object = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpstr (json_object_get_string_member (object, "start_time"), ==, "2026-11-05T15:30:00Z");
  g_assert_cmpstr (json_object_get_string_member (object, "timezone"), ==, "UTC");
  g_assert_cmpint (json_object_get_int_member (object, "duration"), ==, 30);
  g_assert_cmpint (json_object_get_int_member (object, "type"), ==, 2);
  g_assert_false (json_object_has_member (object, "schedule_for"));
  g_assert_false (json_object_has_member (object, "tracking_fields"));
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 204, NULL);
  gcal_conference_provider_update_async (f->provider, f->connection, f->request, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_autoptr (GcalConferenceResource) updated = gcal_conference_provider_update_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (updated);
  sent = gcal_test_conference_http_get_request (f->http, 1);
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "PATCH");
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://api.zoom.us/v2/meetings/12345678901");
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 204, NULL);
  gcal_conference_provider_delete_async (f->provider, f->connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_provider_delete_finish (f->provider, result, &error));
  g_assert_no_error (error);
  sent = gcal_test_conference_http_get_request (f->http, 2);
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "DELETE");
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://api.zoom.us/v2/meetings/12345678901");
}
static void
ownership_and_unknown_creation (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "someone-else", "https://zoom.us", "123", "https://zoom.us/j/123", NULL);
  gcal_conference_provider_delete_async (f->provider, f->connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_false (gcal_conference_provider_delete_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 0);
  g_clear_object (&result);
  g_clear_error (&error);
  /* An unanswered request is not retried and the operation UUID is not assumed
   * to be an idempotency mechanism supported by Zoom. */
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 1);
  g_clear_object (&result);
  g_clear_error (&error);
  gcal_conference_provider_reconcile_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_reconcile_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 1);
}
static void
reconcile_never_adopts_lookalike (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  /* A meeting with the request's title and time exists, but carries no
   * app-generated marker. Reconcile does no search at all, so it cannot be adopted. */
  gcal_test_conference_http_enqueue (f->http, 200, "{\"meetings\":[{\"id\":987654321,\"topic\":\"Project meeting\",\"start_time\":\"2026-11-01T05:30:00Z\",\"join_url\":\"https://zoom.us/j/987654321\"}]}");
  gcal_conference_provider_reconcile_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_reconcile_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 0);
}
static void
disabled_registration (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceProvider) provider = gcal_conference_zoom_new (f->http, f->credentials);
  g_assert_cmpuint (gcal_conference_provider_get_capabilities (provider), ==, 0);
}
static void
reject_host_only_or_wrong_owner (Fixture *f, gconstpointer unused)
{
  const char *responses[] = {
    "{\"id\":123,\"host_id\":\"other-host\",\"join_url\":\"https://zoom.us/j/123\"}",
    "{\"id\":123,\"host_id\":\"verified-host\",\"join_url\":\"https://zoom.us/j/123?zak=HOST-ONLY-SECRET\"}",
    "{\"id\":123,\"host_id\":\"verified-host\",\"start_url\":\"https://zoom.us/s/123?zak=HOST-ONLY-SECRET\"}",
  };
  for (guint i = 0; i < G_N_ELEMENTS (responses); i++)
    {
      GAsyncResult *pending = NULL;
      g_autoptr (GAsyncResult) result = NULL;
      g_autoptr (GError) error = NULL;
      gcal_test_conference_http_enqueue (f->http, 201, responses[i]);
      gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
      result = await_result (&pending);
      g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_null (strstr (error->message, "HOST-ONLY-SECRET"));
    }
}
static void
recurring_series_uses_unscheduled_link (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceResource) resource = NULL;
  f->request->recurring = TRUE;
  gcal_test_conference_http_enqueue (f->http, 201, ZOOM_RESPONSE);
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  resource = gcal_conference_provider_create_finish (f->provider, result, NULL);
  g_assert_nonnull (resource);
  g_assert_true (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  const GcalConferenceHttpRequest *sent = gcal_test_conference_http_get_request (f->http, 0);
  GBytes *body = gcal_conference_http_request_get_body (sent);
  gsize size;
  const char *bytes = g_bytes_get_data (body, &size);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, bytes, size, NULL));
  JsonObject *object = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpint (json_object_get_int_member (object, "type"), ==, 3);
  g_assert_false (json_object_has_member (object, "start_time"));
  g_assert_false (json_object_has_member (object, "duration"));
}
static void
single_meeting_is_not_series_linked (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceResource) resource = NULL;
  g_autoptr (GError) error = NULL;

  gcal_test_conference_http_enqueue (f->http, 201, ZOOM_RESPONSE);
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  resource = gcal_conference_provider_create_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resource);
  g_assert_false (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
}
static void
expired_token_refreshes_same_identity (Fixture *f, gconstpointer unused)
{
  g_autofree char *directory = g_dir_make_tmp ("calendar-zoom-refresh-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_assert_true (gcal_conference_store_put_connection (store, f->connection, NULL));
  g_autoptr (GcalConferenceOAuth) oauth = gcal_conference_oauth_new (f->http, f->credentials, store);
  g_autoptr (GcalConferenceProvider) provider = gcal_conference_zoom_new_full (f->http, f->credentials, oauth, "test-public-client", "http://127.0.0.1:0/callback", TRUE);
  g_autoptr (GcalConferenceTokens) expired = gcal_conference_tokens_new ("expired", "old-refresh", 1, GCAL_ZOOM_SCOPES);
  GAsyncResult *pending = NULL;
  gcal_conference_credentials_replace_async (f->credentials, f->connection, expired, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (f->credentials, result, NULL));
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 200, "{\"access_token\":\"rotated-access\",\"refresh_token\":\"rotated-refresh\",\"token_type\":\"Bearer\",\"expires_in\":3600}");
  gcal_test_conference_http_enqueue (f->http, 200, "{\"id\":\"verified-host\",\"email\":\"host@example.org\",\"display_name\":\"Host\"}");
  gcal_test_conference_http_enqueue (f->http, 201, ZOOM_RESPONSE);
  gcal_conference_provider_create_async (provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceResource) resource = gcal_conference_provider_create_finish (provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resource);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 3);
  const GcalConferenceHttpRequest *sent = gcal_test_conference_http_get_request (f->http, 0);
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://zoom.us/oauth/token");
  g_assert_null (gcal_conference_http_request_get_bearer (sent));
  sent = gcal_test_conference_http_get_request (f->http, 2);
  g_assert_cmpstr (gcal_conference_http_request_get_bearer (sent), ==, "rotated-access");
  g_clear_object (&provider);
  g_clear_object (&oauth);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (directory);
}

static void
validate_id_join_and_type (Fixture *f, gconstpointer unused)
{
  const char *bad_ids[] = { ".", "..", "../users/me", "abc123456", "12345" };
  for (guint i = 0; i < G_N_ELEMENTS (bad_ids); i++)
    {
      g_autoptr (GcalConferenceResource) res = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "verified-host", "https://zoom.us", bad_ids[i], "https://zoom.us/j/12345678901", NULL);
      GAsyncResult *pending = NULL;
      g_autoptr (GError) error = NULL;
      gcal_conference_provider_inspect_async (f->provider, f->connection, res, NULL, completed, &pending);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_assert_null (gcal_conference_provider_inspect_finish (f->provider, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
    }
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 0);

  const char *bad_responses[] = {
    "{\"id\":12345678901,\"type\":2,\"host_id\":\"verified-host\",\"join_url\":\"https://zoom.us/j/99999999999\"}",
    "{\"id\":12345678901,\"type\":2,\"host_id\":\"verified-host\",\"join_url\":\"https://zoom.us/j/12345678901#frag\"}",
    "{\"id\":12345678901,\"type\":3,\"host_id\":\"verified-host\",\"join_url\":\"https://zoom.us/j/12345678901\"}",
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad_responses); i++)
    {
      GAsyncResult *pending = NULL;
      g_autoptr (GError) error = NULL;
      gcal_test_conference_http_enqueue (f->http, 201, bad_responses[i]);
      gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
    }

  g_autoptr (GcalConferenceResource) res = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "verified-host", "https://zoom.us", "12345678901", "https://zoom.us/j/12345678901", NULL);
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_http_enqueue (f->http, 200, "{\"id\":12345678901,\"type\":3,\"host_id\":\"verified-host\",\"join_url\":\"https://zoom.us/j/12345678901\"}");
  gcal_conference_provider_inspect_async (f->provider, f->connection, res, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceResource) inspected = gcal_conference_provider_inspect_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (inspected);
  g_assert_true ((inspected->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != 0);
  g_clear_object (&result);

  f->request->recurring = TRUE;
  gcal_test_conference_http_enqueue (f->http, 204, NULL);
  gcal_conference_provider_update_async (f->provider, f->connection, f->request, res, NULL, completed, &pending);
  result = await_result (&pending);
  g_autoptr (GcalConferenceResource) updated = gcal_conference_provider_update_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (updated);
  g_assert_true ((updated->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/zoom/create-update-delete", Fixture, NULL, setup, create_update_delete, teardown);
  g_test_add ("/zoom/owner-and-unknown", Fixture, NULL, setup, ownership_and_unknown_creation, teardown);
  g_test_add ("/zoom/disabled-registration", Fixture, NULL, setup, disabled_registration, teardown);
  g_test_add ("/zoom/reject-host-data", Fixture, NULL, setup, reject_host_only_or_wrong_owner, teardown);
  g_test_add ("/zoom/series-link", Fixture, NULL, setup, recurring_series_uses_unscheduled_link, teardown);
  g_test_add ("/zoom/single-meeting-not-series-linked", Fixture, NULL, setup, single_meeting_is_not_series_linked, teardown);
  g_test_add ("/zoom/expired-refresh", Fixture, NULL, setup, expired_token_refreshes_same_identity, teardown);
  g_test_add ("/zoom/reconcile-lookalike", Fixture, NULL, setup, reconcile_never_adopts_lookalike, teardown);
  g_test_add ("/zoom/validate-id-join-and-type", Fixture, NULL, setup, validate_id_join_and_type, teardown);
  return g_test_run ();
}
