/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-meet.h"
#include "gcal-conference-test-provider.h"
#include <json-glib/json-glib.h>
static void
completed (GObject *s, GAsyncResult *r, gpointer d)
{
  g_assert_null (*(GAsyncResult **) d);
  *(GAsyncResult **) d = g_object_ref (r);
}
static GAsyncResult *
await_result (GAsyncResult **r)
{
  while (!*r)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (r);
}
#define SPACE "{\"name\":\"spaces/opaque-space-id\",\"meetingUri\":\"https://meet.google.com/abc-defg-hij\",\"meetingCode\":\"abc-defg-hij\"}"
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
  f->provider = gcal_conference_meet_new_full (f->http, f->credentials, NULL, "desktop-client", "http://127.0.0.1:0/callback", TRUE);
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "meet", "google-subject", "https://accounts.google.com", "different@example.net", "Meet host", NULL);
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_tokens_new ("google-access", "google-refresh", g_get_real_time () / G_USEC_PER_SEC + 3600, GCAL_MEET_SCOPES);
  GAsyncResult *pending = NULL;
  gcal_conference_credentials_replace_async (f->credentials, f->connection, tokens, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (f->credentials, result, NULL));
  g_autoptr (GDateTime) start = g_date_time_new_from_iso8601 ("2026-11-05T15:00:00Z", NULL);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 30);
  f->request = gcal_conference_request_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "Calendar remains the invitation sender", start, end, "UTC", TRUE);
}
static void
teardown (Fixture *f, gconstpointer unused)
{
  g_clear_object (&f->http);
  g_clear_object (&f->credentials);
  g_clear_object (&f->provider);
  g_clear_object (&f->connection);
  gcal_conference_request_free (f->request);
}
static void
create_and_inspect_without_calendar_payload (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceResource) resource = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_http_enqueue (f->http, 200, SPACE);
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  resource = gcal_conference_provider_create_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resource);
  g_assert_cmpstr (resource->remote_id, ==, "spaces/opaque-space-id");
  g_assert_cmpstr (resource->join_uri, ==, "https://meet.google.com/abc-defg-hij");
  g_assert_false (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_DELETE);
  g_assert_false (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE);
  const GcalConferenceHttpRequest *sent = gcal_test_conference_http_get_request (f->http, 0);
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://meet.googleapis.com/v2/spaces");
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "POST");
  g_assert_cmpstr (gcal_conference_http_request_get_bearer (sent), ==, "google-access");
  GBytes *body = gcal_conference_http_request_get_body (sent);
  g_assert_cmpmem (g_bytes_get_data (body, NULL), g_bytes_get_size (body), "{}", 2);
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 200, SPACE);
  gcal_conference_provider_inspect_async (f->provider, f->connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_autoptr (GcalConferenceResource) inspected = gcal_conference_provider_inspect_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (inspected);
  sent = gcal_test_conference_http_get_request (f->http, 1);
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://meet.googleapis.com/v2/spaces/opaque-space-id");
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "GET");
  g_assert_null (gcal_conference_http_request_get_body (sent));
  g_clear_object (&result);
  gcal_conference_provider_update_async (f->provider, f->connection, f->request, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_update_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_clear_object (&result);
  g_clear_error (&error);
  gcal_conference_provider_delete_async (f->provider, f->connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_false (gcal_conference_provider_delete_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 2);
  /* No endActiveConference, Calendar API request or duplicate invitation. */
}
static void
scope_denial_and_malformed_resource (Fixture *f, gconstpointer unused)
{
  const char *responses[] = { "{\"error\":{\"message\":\"private token data\"}}", "{}", "{\"name\":\"spaces/id\",\"meetingUri\":\"https://evil.example/join\"}" };
  const guint statuses[] = { 403, 200, 200 };
  for (guint i = 0; i < G_N_ELEMENTS (responses); i++)
    {
      GAsyncResult *pending = NULL;
      g_autoptr (GAsyncResult) result = NULL;
      g_autoptr (GError) error = NULL;
      gcal_test_conference_http_enqueue (f->http, statuses[i], responses[i]);
      gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
      result = await_result (&pending);
      g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, (i == 0 ? GCAL_CONFERENCE_ERROR_INELIGIBLE : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME));
      g_assert_null (strstr (error->message, "private token data"));
    }
}
static void
unknown_create_and_disabled_build (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_clear_error (&error);
  g_clear_object (&result);
  gcal_conference_provider_reconcile_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_reconcile_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 1);
  g_autoptr (GcalConferenceProvider) disabled = gcal_conference_meet_new (f->http, f->credentials);
  g_assert_cmpuint (gcal_conference_provider_get_capabilities (disabled), ==, 0);
}
static void
reconcile_never_adopts_lookalike (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  /* A meeting with the request's title and time exists, but carries no
   * app-generated marker. Reconcile does no search at all, so it cannot be adopted. */
  gcal_test_conference_http_enqueue (f->http, 200, "{\"meetings\":[{\"id\":987654321,\"topic\":\"Calendar remains the invitation sender\",\"start_time\":\"2026-11-01T05:30:00Z\",\"join_url\":\"https://zoom.us/j/987654321\"}]}");
  gcal_conference_provider_reconcile_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_reconcile_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 0);
}
int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/meet/create-inspect", Fixture, NULL, setup, create_and_inspect_without_calendar_payload, teardown);
  g_test_add ("/meet/denied-or-malformed", Fixture, NULL, setup, scope_denial_and_malformed_resource, teardown);
  g_test_add ("/meet/unknown-disabled", Fixture, NULL, setup, unknown_create_and_disabled_build, teardown);
  g_test_add ("/meet/reconcile-lookalike", Fixture, NULL, setup, reconcile_never_adopts_lookalike, teardown);
  return g_test_run ();
}
