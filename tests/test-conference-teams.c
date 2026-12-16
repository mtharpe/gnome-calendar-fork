/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-teams.h"
#include "gcal-conference-test-provider.h"
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#define TENANT "72f988bf-86f1-41af-91ab-2d7cd011db47"
#define OTHER_TENANT "909c6581-5130-43e9-88f3-fcb3582cde38"
#define USER_ID "dc17674c-81d9-4adb-bfb2-8f6a442e4622"
#define OP_ID "a9e385ba-118a-477a-a2ac-3af877c93bfb"
#define ISSUER "https://login.microsoftonline.com/" TENANT "/v2.0"
#define MEETING "{\"id\":\"opaque/meeting+id=\",\"externalId\":\"" OP_ID "\",\"joinWebUrl\":\"https://teams.microsoft.com/l/meetup-join/meeting/0\",\"participants\":{\"organizer\":{\"identity\":{\"user\":{\"id\":\"" USER_ID "\",\"tenantId\":\"" TENANT "\"}}}}}"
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
  f->provider = gcal_conference_teams_new_full (f->http, f->credentials, NULL, "native-public-client", "http://127.0.0.1:0/callback", "", TRUE);
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "teams", USER_ID, ISSUER, "host@tenant.example", "Teams host", NULL);
  g_autoptr (GcalConferenceTokens) tokens = gcal_conference_tokens_new ("graph-access", "graph-refresh", g_get_real_time () / G_USEC_PER_SEC + 3600, GCAL_TEAMS_SCOPES);
  GAsyncResult *pending = NULL;
  gcal_conference_credentials_replace_async (f->credentials, f->connection, tokens, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_credentials_replace_finish (f->credentials, result, NULL));
  g_autoptr (GDateTime) start = g_date_time_new_from_iso8601 ("2026-11-01T01:30:00-04:00", NULL);
  g_autoptr (GDateTime) end = g_date_time_add_hours (start, 1);
  f->request = gcal_conference_request_new (OP_ID, "Teams meeting", start, end, "America/New_York", FALSE);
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
standalone_create_reconcile_update_delete (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceResource) resource = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_http_enqueue (f->http, 201, MEETING);
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  resource = gcal_conference_provider_create_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resource);
  g_assert_cmpstr (resource->remote_id, ==, "opaque/meeting+id=");
  g_assert_cmpstr (resource->owner_issuer, ==, ISSUER);
  const GcalConferenceHttpRequest *sent = gcal_test_conference_http_get_request (f->http, 0);
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://graph.microsoft.com/v1.0/me/onlineMeetings/createOrGet");
  g_autoptr (JsonParser) parser = json_parser_new ();
  GBytes *body = gcal_conference_http_request_get_body (sent);
  gsize size;
  const char *bytes = g_bytes_get_data (body, &size);
  g_assert_true (json_parser_load_from_data (parser, bytes, size, NULL));
  JsonObject *object = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpstr (json_object_get_string_member (object, "externalId"), ==, OP_ID);
  g_assert_cmpstr (json_object_get_string_member (object, "startDateTime"), ==, "2026-11-01T05:30:00Z");
  g_assert_cmpstr (json_object_get_string_member (object, "endDateTime"), ==, "2026-11-01T06:30:00Z");
  g_assert_false (json_object_has_member (object, "participants"));
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 200, MEETING);
  gcal_conference_provider_reconcile_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_autoptr (GcalConferenceResource) reconciled = gcal_conference_provider_reconcile_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (reconciled->remote_id, ==, resource->remote_id);
  sent = gcal_test_conference_http_get_request (f->http, 1);
  body = gcal_conference_http_request_get_body (sent);
  g_assert_true (g_bytes_equal (body, gcal_conference_http_request_get_body (gcal_test_conference_http_get_request (f->http, 0))));
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 200, MEETING);
  gcal_conference_provider_update_async (f->provider, f->connection, f->request, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_autoptr (GcalConferenceResource) updated = gcal_conference_provider_update_finish (f->provider, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (updated);
  sent = gcal_test_conference_http_get_request (f->http, 2);
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://graph.microsoft.com/v1.0/me/onlineMeetings/opaque%2Fmeeting%2Bid%3D");
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "PATCH");
  g_clear_object (&result);
  gcal_test_conference_http_enqueue (f->http, 204, NULL);
  gcal_conference_provider_delete_async (f->provider, f->connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_provider_delete_finish (f->provider, result, &error));
  g_assert_no_error (error);
  sent = gcal_test_conference_http_get_request (f->http, 3);
  g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://graph.microsoft.com/v1.0/me/onlineMeetings/opaque%2Fmeeting%2Bid%3D");
  g_assert_cmpstr (gcal_conference_http_request_get_method (sent), ==, "DELETE");
}
#define LOOKALIKE(external)                                                                                                                                                               \
  "{\"id\":\"other-meeting\"," external "\"subject\":\"Teams meeting\",\"startDateTime\":\"2026-11-01T05:30:00Z\",\"endDateTime\":\"2026-11-01T06:30:00Z\","                          \
  "\"joinWebUrl\":\"https://teams.microsoft.com/l/meetup-join/other/0\",\"participants\":{\"organizer\":{\"identity\":{\"user\":{\"id\":\"" USER_ID "\",\"tenantId\":\"" TENANT "\"}}}}}"
static void
reconcile_rejects_lookalike_meeting (Fixture *f, gconstpointer unused)
{
  /* Same subject and time as the request, but not carrying this operation's
   * marker: a different or absent externalId must never be adopted. */
  const char *lookalikes[] = {
    LOOKALIKE ("\"externalId\":\"887a2fba-60a5-4f88-91ce-c1a113f2732b\","),
    LOOKALIKE (""),
  };
  for (guint i = 0; i < G_N_ELEMENTS (lookalikes); i++)
    {
      GAsyncResult *pending = NULL;
      g_autoptr (GAsyncResult) result = NULL;
      g_autoptr (GError) error = NULL;
      gcal_test_conference_http_enqueue (f->http, 200, lookalikes[i]);
      gcal_conference_provider_reconcile_async (f->provider, f->connection, f->request, NULL, completed, &pending);
      result = await_result (&pending);
      g_assert_null (gcal_conference_provider_reconcile_finish (f->provider, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
    }
  /* Reconcile is a repeated createOrGet keyed on the marker, never a search. */
  for (guint i = 0; i < G_N_ELEMENTS (lookalikes); i++)
    g_assert_cmpstr (gcal_conference_http_request_get_method (gcal_test_conference_http_get_request (f->http, i)), ==, "POST");
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, G_N_ELEMENTS (lookalikes));
}
static void
reject_personal_sovereign_and_cross_tenant_owner (Fixture *f, gconstpointer unused)
{
  const char *issuers[] = { "https://login.microsoftonline.com/9188040d-6c67-4c5b-b112-36a304b66dad/v2.0", "https://login.microsoftonline.us/" TENANT "/v2.0" };
  for (guint i = 0; i < G_N_ELEMENTS (issuers); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "teams", USER_ID, issuers[i], "same@example.net", "Host", NULL);
      GAsyncResult *pending = NULL;
      g_autoptr (GAsyncResult) result = NULL;
      g_autoptr (GError) error = NULL;
      gcal_conference_provider_create_async (f->provider, connection, f->request, NULL, completed, &pending);
      result = await_result (&pending);
      g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, (i == 0 ? GCAL_CONFERENCE_ERROR_INELIGIBLE : GCAL_CONFERENCE_ERROR_UNSUPPORTED));
    }
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 0);
  g_autoptr (GcalConferenceResource) foreign = gcal_conference_resource_new ("teams", gcal_conference_connection_get_uuid (f->connection), USER_ID,
                                                                             "https://login.microsoftonline.com/" OTHER_TENANT "/v2.0", "foreign-id", "https://teams.microsoft.com/l/meetup-join/foreign/0", NULL);
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_provider_delete_async (f->provider, f->connection, foreign, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_false (gcal_conference_provider_delete_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_assert_cmpuint (gcal_test_conference_http_get_n_requests (f->http), ==, 0);
}
static void
permissions_and_licenses_fail_visibly (Fixture *f, gconstpointer unused)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_http_enqueue (f->http, 403, "{\"error\":{\"message\":\"sensitive tenant/license details\"}}");
  gcal_conference_provider_create_async (f->provider, f->connection, f->request, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_null (strstr (error->message, "sensitive tenant"));
}
static void
verified_tenant_refresh_and_mismatch (Fixture *f, gconstpointer unused)
{
  g_autofree char *directory = g_dir_make_tmp ("calendar-teams-tenant-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_assert_true (gcal_conference_store_put_connection (store, f->connection, NULL));
  g_autoptr (GcalConferenceOAuth) oauth = gcal_conference_oauth_new (f->http, f->credentials, store);
  g_assert_true (gcal_conference_teams_register_oauth (oauth, "native-public-client", "http://127.0.0.1:0/callback", "", TRUE, NULL));
  for (guint i = 0; i < 2; i++)
    {
      gcal_test_conference_http_enqueue (f->http, 200, "{\"access_token\":\"new-graph-access\",\"refresh_token\":\"rotated-graph-refresh\",\"token_type\":\"Bearer\",\"expires_in\":3600}");
      gcal_test_conference_http_enqueue (f->http, 200, "{\"id\":\"" USER_ID "\",\"userPrincipalName\":\"host@tenant.example\",\"displayName\":\"Host\"}");
      gcal_test_conference_http_enqueue (f->http, 200, i == 0 ? "{\"value\":[{\"id\":\"" TENANT "\"}]}" : "{\"value\":[{\"id\":\"" OTHER_TENANT "\"}]}");
      GAsyncResult *pending = NULL;
      g_autoptr (GAsyncResult) result = NULL;
      g_autoptr (GError) error = NULL;
      gcal_conference_oauth_refresh_async (oauth, f->connection, NULL, completed, &pending);
      result = await_result (&pending);
      g_autoptr (GcalConferenceTokens) tokens = gcal_conference_oauth_refresh_finish (oauth, result, &error);
      if (i == 0)
        {
          g_assert_no_error (error);
          g_assert_nonnull (tokens);
        }
      else
        {
          g_assert_null (tokens);
          g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
        }
      const GcalConferenceHttpRequest *sent = gcal_test_conference_http_get_request (f->http, i * 3 + 2);
      g_assert_cmpstr (gcal_conference_http_request_get_uri (sent), ==, "https://graph.microsoft.com/v1.0/organization");
    }
  g_clear_object (&oauth);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (directory);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/teams/standalone-and-idempotency", Fixture, NULL, setup, standalone_create_reconcile_update_delete, teardown);
  g_test_add ("/teams/reconcile-lookalike", Fixture, NULL, setup, reconcile_rejects_lookalike_meeting, teardown);
  g_test_add ("/teams/identity-boundary", Fixture, NULL, setup, reject_personal_sovereign_and_cross_tenant_owner, teardown);
  g_test_add ("/teams/policy-denied", Fixture, NULL, setup, permissions_and_licenses_fail_visibly, teardown);
  g_test_add ("/teams/verified-tenant-refresh", Fixture, NULL, setup, verified_tenant_refresh_and_mismatch, teardown);
  return g_test_run ();
}
