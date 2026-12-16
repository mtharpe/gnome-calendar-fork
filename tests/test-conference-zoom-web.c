/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-zoom-web.h"
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

#define UUID "10bc6867-1da5-4615-8e60-aedc29c94c98"
/* #59, #71: how the scheduling page carries its module, which the provider
 * finds as /zoom-fixture-api.<8-character hash>.js. */
typedef enum
{
  MODULE_ONCE,       /* one module script loads it */
  MODULE_MISSING,    /* no script loads one */
  MODULE_DUPLICATE,  /* two module scripts load it */
  MODULE_CLASSIC,    /* only a classic script names it */
  MODULE_RENAMED,    /* the same module under another hash, as after a deploy */
  MODULE_UNREVIEWED, /* a module whose request wrapper has changed */
} ModuleForm;
/* #71: the fixture module's request wrapper. The provider finds it by its
 * source, so its fingerprint is the one gcal_conference_zoom_web_new_for_origin
 * accepts (ZOOM_WEB_FIXTURE_WRAPPERS); the protocol test checks that they
 * agree. The module exports it under B and a decoy under K: a request to
 * /decoy fails the test. */
static const char fixture_wrapper[] =
  "function q(url,json=false,whole=false){return async body=>{const r=await fetch(url,{method:'POST',"
  "headers:{'Content-Type':json?'application/json':'application/x-www-form-urlencoded'},"
  "body:json?JSON.stringify(body):new URLSearchParams(body).toString()});const data=await r.json();"
  "if(!whole&&data.errorCode!==0)throw new Error('rejected');return whole?data:data.result;};}";
static const char fixture_exports[] = "const decoy=()=>(fetch('/decoy',{method:'POST'}),async()=>({}));export{q as B,decoy as K};";
typedef struct
{
  SoupServer *server;
  GcalConferenceProvider *provider;
  GcalConferenceWebSessions *sessions;
  char *origin;
  char *profile_dir;
  const char *organization;
  gboolean admin;
  gboolean signed_out;
  guint writes;
  guint expected_writes;
  gboolean sync_enabled;
  gboolean invalid_save;
  gboolean cancel_on_save;
  gboolean invalid_native_reply;
  GCancellable *cancel;
  GAsyncResult *retained;
  guint fold_case;
  gboolean room_exists;
  gboolean recurring;
  gboolean wrong_room_owner;
  gboolean invalid_delete;
  gboolean changed_update_id;
  guint deletes;
  guint updates;
  gboolean wrong_read_back_topic;
  gboolean alternative_host;
  ModuleForm module_form;
  char *saved[5];
} Fixture;
static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
static GAsyncResult *
await_result (GAsyncResult **pending)
{
  gint64 deadline = g_get_monotonic_time () + 30 * G_TIME_SPAN_SECOND;
  while (!*pending && g_get_monotonic_time () < deadline)
    {
      if (!g_main_context_iteration (NULL, FALSE))
        g_usleep (1000);
    }
  g_assert_nonnull (*pending);
  return g_steal_pointer (pending);
}
static void
remove_dir_recursive (const char *path)
{
  if (!path)
    return;
  GDir *dir = g_dir_open (path, 0, NULL);
  if (dir)
    {
      const char *name;
      while ((name = g_dir_read_name (dir)))
        {
          g_autofree char *child = g_build_filename (path, name, NULL);
          if (g_file_test (child, G_FILE_TEST_IS_DIR) && !g_file_test (child, G_FILE_TEST_IS_SYMLINK))
            remove_dir_recursive (child);
          else
            g_unlink (child);
        }
      g_dir_close (dir);
    }
  g_rmdir (path);
}
static void
serve (SoupServer *server, SoupServerMessage *message, const char *path, GHashTable *query, gpointer data)
{
  Fixture *f = data;
  if (g_strcmp0 (soup_server_message_get_method (message), "GET"))
    f->writes++;
  if (!g_str_equal (path, "/profile"))
    {
      const char *type = "application/json";
      g_autofree char *content = NULL;
      if (g_str_equal (path, "/meeting/schedule"))
        {
          type = "text/html";
          content = g_strdup ("<!doctype html><input id='topic'><script>window.setData={model:'meeting'};"
                              "window.dataModel={userId:'host-A',source:'',formDate:'MM/dd/yyyy',hourUnit:12,pmi:9999999999};</script>"
                              "<script type='module' src='/zoom-fixture-api.Fixture0.js'></script>");
          if (f->module_form != MODULE_ONCE)
            {
              /* #59: without exactly one module script loading a module at
               * its place, the page script names what the page holds instead
               * and refuses before any request. The second copy's query is
               * Zoom's cache-busting shape: still the same module. #71: a
               * module under another hash is found and used; one whose
               * wrapper changed is refused, also before any request. */
              static const char *const tags[] = {
                [MODULE_MISSING] = "",
                [MODULE_DUPLICATE] = "<script type='module' src='/zoom-fixture-api.Fixture0.js'></script>"
                                     "<script type='module' src='/zoom-fixture-api.Fixture0.js?copy=2'></script>",
                [MODULE_CLASSIC] = "<script src='/zoom-fixture-api.Fixture0.js'></script>",
                [MODULE_RENAMED] = "<script type='module' src='/zoom-fixture-api.Renamed1.js'></script>",
                [MODULE_UNREVIEWED] = "<script type='module' src='/zoom-fixture-api.Changed2.js'></script>",
              };
              char *module = strstr (content, "<script type='module'");
              g_assert_nonnull (module);
              *module = '\0';
              char *rewritten = g_strconcat (content, tags[f->module_form], NULL);
              g_free (content);
              content = rewritten;
            }
          if (f->invalid_native_reply)
            {
              char *corrupted = g_strconcat (content, "<script>const serialize=JSON.stringify;JSON.stringify=(v,...rest)=>v&&v.remoteId?'{}':serialize(v,...rest);</script>", NULL);
              g_free (content);
              content = corrupted;
            }
        }
      else if (g_str_equal (path, "/zoom-fixture-api.Fixture0.js") || g_str_equal (path, "/zoom-fixture-api.Renamed1.js") ||
               g_str_equal (path, "/zoom-fixture-api.Changed2.js"))
        {
          type = "application/javascript";
          g_autoptr (GString) module = g_string_new (fixture_wrapper);
          /* The changed wrapper sends JSON by default: not the reviewed one. */
          if (g_str_equal (path, "/zoom-fixture-api.Changed2.js"))
            g_assert_cmpuint (g_string_replace (module, "json=false", "json=true", 1), ==, 1);
          g_string_append (module, fixture_exports);
          content = g_string_free (g_steal_pointer (&module), FALSE);
        }
      else if (g_str_equal (path, "/rest/meeting/schedule"))
        {
          content = g_strdup ("{\"errorCode\":0,\"result\":{\"meeting\":{"
                              "\"scheduleFor\":{\"value\":\"host-A\",\"show\":true},\"topic\":{\"value\":null,\"show\":true},"
                              "\"startDate\":{\"value\":\"01/01/2030\",\"show\":true},\"startTime\":{\"value\":\"10:00\",\"show\":true},"
                              "\"startTime2\":{\"value\":\"AM\",\"show\":true},\"duration\":{\"value\":30,\"show\":true},"
                              "\"timezone\":{\"value\":\"UTC\",\"show\":true},\"meetingId\":{\"value\":true,\"show\":true},"
                              "\"recurring\":{\"value\":null,\"show\":true},\"invitee\":{\"value\":null,\"show\":true},"
                              "\"recurringType\":{\"value\":\"DAILY\",\"show\":true},"
                              "\"alternativeHost\":{\"value\":\"\",\"show\":true}}}}");
          if (query && g_hash_table_contains (query, "meetingNumber"))
            {
              g_assert_cmpstr (g_hash_table_lookup (query, "meetingNumber"), ==, "12345678901");
              if (!f->room_exists)
                {
                  g_free (content);
                  content = g_strdup ("{\"errorCode\":300}");
                }
              else
                {
                  g_autoptr (JsonParser) parser = json_parser_new ();
                  g_assert_true (json_parser_load_from_data (parser, content, -1, NULL));
                  JsonObject *meeting = json_object_get_object_member (json_object_get_object_member (json_node_get_object (json_parser_get_root (parser)), "result"), "meeting");
                  json_object_set_boolean_member (json_object_get_object_member (meeting, "meetingId"), "value", FALSE);
                  json_object_set_boolean_member (json_object_get_object_member (meeting, "recurring"), "value", f->recurring);
                  json_object_set_string_member (json_object_get_object_member (meeting, "recurringType"), "value", f->recurring ? "CLASSIC" : "DAILY");
                  json_object_set_string_member (json_object_get_object_member (meeting, "scheduleFor"), "value", f->wrong_room_owner ? "host-B" : "host-A");
                  if (f->saved[0])
                    {
                      static const char *const names[] = { "topic", "startDate", "startTime", "startTime2", "timezone" };
                      for (guint i = 0; i < G_N_ELEMENTS (names); i++)
                        json_object_set_string_member (json_object_get_object_member (meeting, names[i]), "value",
                                                       i == 0 && f->wrong_read_back_topic ? "Some other meeting" : f->saved[i]);
                    }
                  g_free (content);
                  content = json_to_string (json_parser_get_root (parser), FALSE);
                }
            }
          else if (f->alternative_host)
            {
              /* #59: an account default the page script refuses before any save. */
              g_autoptr (JsonParser) parser = json_parser_new ();
              g_assert_true (json_parser_load_from_data (parser, content, -1, NULL));
              JsonObject *meeting = json_object_get_object_member (json_object_get_object_member (json_node_get_object (json_parser_get_root (parser)), "result"), "meeting");
              json_object_set_string_member (json_object_get_object_member (meeting, "alternativeHost"), "value", "cohost@example.test");
              g_free (content);
              content = json_to_string (json_parser_get_root (parser), FALSE);
            }
        }
      else if (g_str_equal (path, "/profile/setting_json"))
        {
          g_assert_cmpstr (g_hash_table_lookup (query, "tab"), ==, "zoomMailCalendar");
          content = g_strdup_printf ("{\"featureOptions\":\"[{\\\"options\\\":[{\\\"featureId\\\":\\\"CalendarEventSyncBackToMeeting\\\",\\\"value\\\":%s}]}]\"}", f->sync_enabled ? "true" : "false");
        }
      else if (g_str_equal (path, "/rest/meeting/save"))
        {
          g_assert_cmpstr (soup_server_message_get_method (message), ==, "POST");
          SoupMessageBody *body = soup_server_message_get_request_body (message);
          g_autoptr (JsonParser) parser = json_parser_new ();
          g_assert_true (json_parser_load_from_data (parser, body->data, body->length, NULL));
          JsonObject *object = json_node_get_object (json_parser_get_root (parser));
          gboolean updating = query && g_hash_table_contains (query, "meetingNumber");
          if (updating)
            {
              g_assert_cmpstr (g_hash_table_lookup (query, "meetingNumber"), ==, "12345678901");
              f->updates++;
            }
          g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (object, "topic"), "value"), ==, updating ? "Updated fixture meeting" : "Fixture meeting");
          g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (object, "startDate"), "value"), ==, f->fold_case ? "11/01/2026" : "12/05/2030");
          g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (object, "startTime"), "value"), ==, updating ? "2:05" : f->fold_case == 1 ? "5:30"
                                                                                                                                             : f->fold_case == 2   ? "6:30"
                                                                                                                                                                   : "1:05");
          g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (object, "startTime2"), "value"), ==, f->fold_case ? "AM" : "PM");
          g_assert_cmpint (json_object_get_int_member (json_object_get_object_member (object, "duration"), "value"), ==, 45);
          g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (object, "timezone"), "value"), ==, f->fold_case ? "UTC" : "America/New_York");
          {
            static const char *const names[] = { "topic", "startDate", "startTime", "startTime2", "timezone" };
            for (guint i = 0; i < G_N_ELEMENTS (names); i++)
              {
                g_free (f->saved[i]);
                f->saved[i] = g_strdup (json_object_get_string_member (json_object_get_object_member (object, names[i]), "value"));
              }
          }
          g_assert_false (json_object_get_boolean_member (json_object_get_object_member (object, "meetingId"), "value"));
          g_assert_cmpint (json_object_get_boolean_member (json_object_get_object_member (object, "recurring"), "value"), ==, f->recurring);
          if (f->recurring)
            g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (object, "recurringType"), "value"), ==, "CLASSIC");
          content = g_strdup (f->invalid_save ? "{\"errorCode\":0,\"result\":{\"mn\":12345678901,\"joinLink\":\"https://zoom.us/s/12345678901?zak=fixture\"}}"
                                              : "{\"errorCode\":0,\"result\":{\"mn\":12345678901,\"joinLink\":\"https://zoom.us/j/12345678901?pwd=participant\",\"hostId\":\"host-A\"}}");
          f->room_exists = TRUE;
          if (updating)
            {
              g_free (content);
              content = g_strdup (f->changed_update_id
                                      ? "{\"errorCode\":0,\"result\":{\"mn\":12345678902,\"joinLink\":\"https://zoom.us/j/12345678902?pwd=updated\",\"hostId\":\"host-A\"}}"
                                      : "{\"errorCode\":0,\"result\":{\"mn\":12345678901,\"joinLink\":\"https://zoom.us/j/12345678901?pwd=updated\",\"hostId\":\"host-A\"}}");
            }
          if (f->cancel_on_save)
            g_cancellable_cancel (f->cancel);
        }
      else if (g_str_equal (path, "/meeting/delete"))
        {
          f->deletes++;
          g_assert_cmpstr (soup_server_message_get_method (message), ==, "POST");
          SoupMessageBody *body = soup_server_message_get_request_body (message);
          g_autofree char *form = g_strndup (body->data, body->length);
          g_autoptr (GHashTable) values = soup_form_decode (form);
          g_assert_cmpstr (g_hash_table_lookup (values, "id"), ==, "12345678901");
          g_assert_cmpstr (g_hash_table_lookup (values, "sendMail"), ==, "false");
          g_assert_cmpstr (g_hash_table_lookup (values, "mailBody"), ==, "");
          f->room_exists = FALSE;
          content = g_strdup (f->invalid_delete ? "{\"status\":false,\"errorCode\":500}" : "{\"status\":true,\"errorCode\":0}");
        }
      else
        g_assert_not_reached ();
      soup_server_message_set_status (message, 200, NULL);
      soup_server_message_set_response (message, type, SOUP_MEMORY_COPY, content, strlen (content));
      return;
    }
  g_assert_cmpstr (path, ==, "/profile");
  g_autofree char *body = g_strdup_printf (
      "<!doctype html><script>window.__data__={basic:{userId:'host-A',currUserId:'host-A',accountId:'%s',isAdminView:%s},"
      "profile:{displayName:'Fixture host'},signIN:{signInEmail:{snsEmail:'host@example.test'}}};</script>",
      f->organization, f->admin ? "true" : "false");
  if (f->signed_out)
    {
      g_free (body);
      body = g_strdup ("<!doctype html><title>Sign in</title>");
    }
  soup_message_headers_append (soup_server_message_get_response_headers (message), "Set-Cookie", "fixture=session; Path=/; HttpOnly; SameSite=Lax");
  soup_server_message_set_status (message, 200, NULL);
  soup_server_message_set_response (message, "text/html", SOUP_MEMORY_COPY, body, strlen (body));
}
static void
setup (Fixture *f, gconstpointer data)
{
  f->profile_dir = g_dir_make_tmp ("zoom-web-XXXXXX", NULL);
  g_assert_nonnull (f->profile_dir);
  g_autofree char *root_path = g_build_filename (f->profile_dir, "web", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (root_path);
  f->sessions = gcal_conference_web_sessions_new (root, NULL);
  f->server = soup_server_new (NULL, NULL);
  soup_server_add_handler (f->server, NULL, serve, f, NULL);
  g_assert_true (soup_server_listen_local (f->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, NULL));
  GSList *uris = soup_server_get_uris (f->server);
  f->origin = g_uri_to_string (uris->data);
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
  f->organization = "organization-A";
  f->cancel = g_cancellable_new ();
  f->provider = gcal_conference_zoom_web_new_for_origin (f->sessions, f->origin, NULL);
  g_assert_nonnull (f->provider);
}
static void
teardown (Fixture *f, gconstpointer data)
{
  g_assert_cmpuint (f->writes, ==, f->expected_writes);
  for (guint i = 0; i < G_N_ELEMENTS (f->saved); i++)
    g_free (f->saved[i]);
  g_clear_object (&f->retained);
  g_clear_object (&f->cancel);
  g_clear_object (&f->provider);
  g_clear_object (&f->sessions);
  soup_server_disconnect (f->server);
  g_clear_object (&f->server);
  g_free (f->origin);
  remove_dir_recursive (f->profile_dir);
  g_clear_pointer (&f->profile_dir, g_free);
}
static GcalConferenceConnection *
connect_account (Fixture *f, GcalConferenceConnection *existing, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_provider_connect_async (f->provider, UUID, existing, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  return gcal_conference_provider_connect_finish (f->provider, result, error);
}
static void
assert_cookies_cleared (Fixture *f)
{
  g_autoptr (WebKitNetworkSession) session = gcal_conference_web_sessions_acquire (f->sessions, UUID, NULL);
  g_assert_nonnull (session);
  WebKitCookieManager *manager = webkit_network_session_get_cookie_manager (session);
  GAsyncResult *pending = NULL;
  webkit_cookie_manager_get_cookies (manager, f->origin, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  GList *cookies = webkit_cookie_manager_get_cookies_finish (manager, result, &error);
  g_assert_no_error (error);
  g_assert_null (cookies);
  gcal_conference_web_sessions_release (f->sessions, UUID);
}
static void
lifecycle_room (Fixture *f, gconstpointer data)
{
  g_clear_object (&f->provider);
  f->provider = gcal_conference_zoom_web_new_for_origin_full (f->sessions, f->origin, TRUE, NULL);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, NULL, &error);
  g_assert_no_error (error);
  int variant = GPOINTER_TO_INT (data);
  f->room_exists = TRUE;
  f->recurring = variant == 7 || variant == 8;
  f->wrong_room_owner = variant == 1;
  f->invalid_delete = variant == 2;
  f->changed_update_id = variant == 3;
  f->sync_enabled = variant == 4;
  f->signed_out = variant == 6;
  f->expected_writes = variant == 0 || variant == 7 ? 2 : variant == 2 || variant == 3 ? 1
                                                                       : 0;
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("zoom", UUID, "host-A", "https://zoom.us/accounts/organization-A",
                                                                              variant == 5 ? "../12345678901" : "12345678901", "https://zoom.us/j/12345678901?pwd=participant", NULL);
  if (variant == 7)
    resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  GAsyncResult *pending = NULL;
  gcal_conference_provider_inspect_async (f->provider, connection, resource, NULL, completed, &pending);
  g_autoptr (GAsyncResult) inspected_result = await_result (&pending);
  g_autoptr (GcalConferenceResource) inspected = gcal_conference_provider_inspect_finish (f->provider, inspected_result, &error);
  if (variant == 1 || variant == 5 || variant == 6 || variant == 8)
    {
      g_assert_null (inspected);
      int expected_code = variant == 6 ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED : variant == 8 ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH;
      g_assert_error (error, GCAL_CONFERENCE_ERROR, expected_code);
      g_clear_error (&error);
      if (variant == 6)
        return;
    }
  else
    {
      g_assert_no_error (error);
      g_assert_nonnull (inspected);
    }
  g_autoptr (GcalConferenceResource) updated = NULL;
  if (variant == 0 || variant == 3 || variant == 7)
    {
      g_autoptr (GDateTime) start = g_date_time_new_utc (2030, 12, 5, 19, 5, 0);
      g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 45);
      g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (UUID, "Updated fixture meeting", start, end, "America/New_York", f->recurring);
      pending = NULL;
      gcal_conference_provider_update_async (f->provider, connection, request, resource, NULL, completed, &pending);
      g_autoptr (GAsyncResult) update_result = await_result (&pending);
      updated = gcal_conference_provider_update_finish (f->provider, update_result, &error);
      if (variant == 3)
        {
          g_assert_null (updated);
          g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
          return;
        }
      g_assert_no_error (error);
      g_assert_cmpstr (updated->join_uri, ==, "https://zoom.us/j/12345678901?pwd=updated");
      g_assert_cmpuint (f->updates, ==, 1);
    }
  pending = NULL;
  gcal_conference_provider_delete_async (f->provider, connection, updated ? updated : resource, NULL, completed, &pending);
  g_autoptr (GAsyncResult) deleted_result = await_result (&pending);
  gboolean deleted = gcal_conference_provider_delete_finish (f->provider, deleted_result, &error);
  if (variant == 0 || variant == 7)
    {
      g_assert_true (deleted);
      g_assert_no_error (error);
      g_assert_cmpuint (f->deletes, ==, 1);
      g_assert_false (f->room_exists);
    }
  else
    {
      g_assert_false (deleted);
      GcalConferenceError code = variant == 2 ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : variant == 8 ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : variant == 4 ? GCAL_CONFERENCE_ERROR_INELIGIBLE
                                                                                                     : GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH;
      g_assert_error (error, GCAL_CONFERENCE_ERROR, code);
      g_assert_cmpuint (f->deletes, ==, variant == 2 ? 1 : 0);
    }
}
static void
create_room (Fixture *f, gconstpointer data)
{
  g_clear_object (&f->provider);
  f->provider = gcal_conference_zoom_web_new_for_origin_full (f->sessions, f->origin, TRUE, NULL);
  g_assert_nonnull (f->provider);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, NULL, &error);
  g_assert_no_error (error);
  int variant = GPOINTER_TO_INT (data);
  f->sync_enabled = variant == 1;
  f->recurring = variant == 10;
  if (variant == 2)
    f->organization = "organization-B";
  f->invalid_save = variant == 3;
  f->wrong_room_owner = variant == 11;
  f->wrong_read_back_topic = variant == 12;
  f->cancel_on_save = variant == 4;
  f->signed_out = variant == 5;
  f->invalid_native_reply = variant == 6;
  f->alternative_host = variant == 14;
  f->module_form = variant == 15 ? MODULE_MISSING : variant == 16 ? MODULE_DUPLICATE
                 : variant == 17 ? MODULE_CLASSIC : variant == 18 ? MODULE_RENAMED
                 : variant == 19 ? MODULE_UNREVIEWED
                                 : MODULE_ONCE;
  f->fold_case = variant == 8 ? 1 : variant == 9 ? 2
                                                 : 0;
  f->expected_writes = variant == 0 || variant == 3 || variant == 4 || variant == 6 || variant == 10 ||
                       (variant >= 11 && variant <= 13) || variant == 18 || f->fold_case ? 1 : 0;
  g_autoptr (GDateTime) start = f->fold_case ? g_date_time_new_utc (2026, 11, 1, f->fold_case == 1 ? 5 : 6, 30, 0)
                                             : g_date_time_new_utc (2030, 12, 5, 18, 5, 0);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 45);
  g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (UUID, "Fixture meeting", start, end, "America/New_York", f->recurring);
  if (variant == 7)
    {
      g_free (request->timezone);
      request->timezone = g_strdup ("Mars/Phobos");
    }
  GAsyncResult *pending = NULL;
  gcal_conference_provider_create_async (f->provider, connection, request, f->cancel, completed, &pending);
  f->retained = await_result (&pending);
  g_autoptr (GcalConferenceResource) resource = gcal_conference_provider_create_finish (f->provider, f->retained, &error);
  if (variant == 0 || variant == 10 || variant == 13 || variant == 18 || f->fold_case)
    {
      g_assert_no_error (error);
      g_assert_nonnull (resource);
      g_assert_cmpstr (resource->remote_id, ==, "12345678901");
      g_assert_cmpstr (resource->owner_subject, ==, "host-A");
      g_assert_cmpstr (resource->connection_uuid, ==, UUID);
      g_assert_cmpint ((resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != 0, ==, f->recurring);
      pending = NULL;
      gcal_conference_provider_disconnect_async (f->provider, connection, NULL, completed, &pending);
      g_autoptr (GAsyncResult) disconnected = await_result (&pending);
      g_assert_true (gcal_conference_provider_disconnect_finish (f->provider, disconnected, &error));
      g_assert_no_error (error);
    }
  else
    {
      g_assert_null (resource);
      GcalConferenceError code = variant == 1 ? GCAL_CONFERENCE_ERROR_INELIGIBLE : variant == 2 ? GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH
                                                                               : variant == 5   ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED
                                                                               : variant == 7 || variant == 14 || f->module_form != MODULE_ONCE ? GCAL_CONFERENCE_ERROR_UNSUPPORTED
                                                                                                : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      g_assert_error (error, GCAL_CONFERENCE_ERROR, code);
      /* #59: the check behind a confirmed refusal survives the real page
       * (sync policy, draft defaults, the outer module check) and the native
       * request check; every other outcome names none. */
      GcalConferenceRefusal refusal = variant == 1    ? GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC
                                      : variant == 7  ? GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_TIMEZONE
                                      : variant == 14 ? GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS
                                      : variant == 15 ? GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING
                                      : variant == 16 ? GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE
                                      : variant == 17 ? GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC
                                      : variant == 19 ? GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_CLIENT
                                                      : GCAL_CONFERENCE_REFUSAL_NONE;
      g_assert_cmpint (gcal_conference_result_get_refusal (f->retained, error), ==, refusal);
    }
}
static void
identity (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, NULL, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (gcal_conference_connection_get_uuid (connection), ==, UUID);
  g_assert_cmpstr (gcal_conference_connection_get_subject (connection), ==, "host-A");
  g_assert_cmpstr (gcal_conference_connection_get_issuer (connection), ==, "https://zoom.us/accounts/organization-A");
  g_assert_cmpstr (gcal_conference_connection_get_email (connection), ==, "host@example.test");
  g_assert_true (gcal_conference_provider_has_local_auth (f->provider));
  /* Connecting an account must not imply that unverified hosting is enabled. */
  g_assert_cmpuint (gcal_conference_provider_get_capabilities (f->provider), ==, 0);
  g_autoptr (GcalConferenceConnection) again = connect_account (f, connection, &error);
  g_assert_no_error (error);
  g_assert_nonnull (again);
  f->organization = "organization-B";
  g_assert_null (connect_account (f, connection, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
}
static void
admin_view (Fixture *f, gconstpointer data)
{
  f->admin = TRUE;
  g_autoptr (GError) error = NULL;
  g_assert_null (connect_account (f, NULL, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  /* Failure released the profile lease; it is usable for a fresh attempt. */
  assert_cookies_cleared (f);
}
static void
disconnect_account (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, NULL, &error);
  g_assert_no_error (error);
  GAsyncResult *pending = NULL;
  gcal_conference_provider_disconnect_async (f->provider, connection, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_provider_disconnect_finish (f->provider, result, &error));
  g_assert_no_error (error);
  assert_cookies_cleared (f);
}
static void
unverified_hosting_and_cancelled_disconnect (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, NULL, &error);
  g_assert_no_error (error);
  g_autoptr (GDateTime) start = g_date_time_new_utc (2030, 12, 5, 18, 5, 0);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 45);
  g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (UUID, "Fixture meeting", start, end, "America/New_York", FALSE);
  GAsyncResult *pending = NULL;
  gcal_conference_provider_create_async (f->provider, connection, request, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_null (gcal_conference_provider_create_finish (f->provider, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_clear_error (&error);
  g_clear_object (&result);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_cancellable_cancel (cancel);
  gcal_conference_provider_disconnect_async (f->provider, connection, cancel, completed, &pending);
  result = await_result (&pending);
  g_assert_false (gcal_conference_provider_disconnect_finish (f->provider, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}
static gboolean
cancel_sign_in (gpointer data)
{
  GListModel *windows = gtk_window_get_toplevels ();
  for (guint i = 0; i < g_list_model_get_n_items (windows); i++)
    {
      g_autoptr (GtkWindow) window = g_list_model_get_item (windows, i);
      if (gtk_widget_get_visible (GTK_WIDGET (window)))
        {
          g_cancellable_cancel (data);
          return G_SOURCE_REMOVE;
        }
    }
  return G_SOURCE_CONTINUE;
}
static guint
count_cookies (Fixture *f, const char *uuid)
{
  g_autoptr (WebKitNetworkSession) session = gcal_conference_web_sessions_acquire (f->sessions, uuid, NULL);
  g_assert_nonnull (session);
  WebKitCookieManager *manager = webkit_network_session_get_cookie_manager (session);
  GAsyncResult *pending = NULL;
  webkit_cookie_manager_get_cookies (manager, f->origin, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  GList *cookies = webkit_cookie_manager_get_cookies_finish (manager, result, &error);
  g_assert_no_error (error);
  guint n = g_list_length (cookies);
  g_list_free_full (cookies, (GDestroyNotify) soup_cookie_free);
  gcal_conference_web_sessions_release (f->sessions, uuid);
  return n;
}
static void
wrong_account_clears_cookies (Fixture *f, gconstpointer data)
{
  static const char *other = "20bc6867-1da5-4615-8e60-aedc29c94c98";
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceConnection) connection = connect_account (f, NULL, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (count_cookies (f, UUID), >, 0);
  /* A second connection with its own cookie must survive. */
  {
    g_autoptr (WebKitNetworkSession) session = gcal_conference_web_sessions_acquire (f->sessions, other, NULL);
    g_assert_nonnull (session);
    g_autoptr (GUri) uri = g_uri_parse (f->origin, G_URI_FLAGS_NONE, NULL);
    SoupCookie *cookie = soup_cookie_new ("other", "keep", g_uri_get_host (uri), "/", 3600);
    GAsyncResult *pending = NULL;
    webkit_cookie_manager_add_cookie (webkit_network_session_get_cookie_manager (session), cookie, NULL, completed, &pending);
    g_autoptr (GAsyncResult) added = await_result (&pending);
    g_assert_true (webkit_cookie_manager_add_cookie_finish (webkit_network_session_get_cookie_manager (session), added, NULL));
    soup_cookie_free (cookie);
    gcal_conference_web_sessions_release (f->sessions, other);
  }
  g_assert_cmpuint (count_cookies (f, other), ==, 1);
  f->organization = "organization-B";
  g_assert_null (connect_account (f, connection, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  assert_cookies_cleared (f);
  g_assert_cmpuint (count_cookies (f, other), ==, 1);
}
static void
cancelled_new_sign_in (Fixture *f, gconstpointer data)
{
  f->signed_out = TRUE;
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  GAsyncResult *pending = NULL;
  guint timer = g_timeout_add (25, cancel_sign_in, cancel);
  gcal_conference_provider_connect_async (f->provider, UUID, NULL, cancel, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  if (g_main_context_find_source_by_id (NULL, timer))
    g_source_remove (timer);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_provider_connect_finish (f->provider, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  assert_cookies_cleared (f);
}
int
main (int argc, char **argv)
{
  gtk_test_init (&argc, &argv, NULL);
  /* Same condition as the web-flow test: the suite declared no Flatpak
   * portal, so the sandboxed WebKit steps cannot run. */
  if (g_strcmp0 (g_getenv ("CALENDAR_TEST_NO_FLATPAK_PORTAL"), "1") == 0)
    return 77;
  g_test_add ("/zoom-web/identity-reconnect-organization", Fixture, NULL, setup, identity, teardown);
  g_test_add ("/zoom-web/reconnect/wrong-account-clears-cookies", Fixture, NULL, setup, wrong_account_clears_cookies, teardown);
  g_test_add ("/zoom-web/admin-rejected", Fixture, NULL, setup, admin_view, teardown);
  g_test_add ("/zoom-web/disconnect", Fixture, NULL, setup, disconnect_account, teardown);
  g_test_add ("/zoom-web/unverified-hosting-and-cancelled-disconnect", Fixture, NULL, setup, unverified_hosting_and_cancelled_disconnect, teardown);
  g_test_add ("/zoom-web/cancel-new-sign-in", Fixture, NULL, setup, cancelled_new_sign_in, teardown);
  g_test_add ("/zoom-web/create-once", Fixture, GINT_TO_POINTER (0), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-recurring-series", Fixture, GINT_TO_POINTER (10), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-sync-enabled", Fixture, GINT_TO_POINTER (1), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-changed-organization", Fixture, GINT_TO_POINTER (2), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-invalid-response", Fixture, GINT_TO_POINTER (3), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-cancel-after-submit", Fixture, GINT_TO_POINTER (4), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-expired-session", Fixture, GINT_TO_POINTER (5), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-invalid-native-response", Fixture, GINT_TO_POINTER (6), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-invalid-timezone", Fixture, GINT_TO_POINTER (7), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-dst-first-occurrence", Fixture, GINT_TO_POINTER (8), setup, create_room, teardown);
  g_test_add ("/zoom-web/create-dst-second-occurrence", Fixture, GINT_TO_POINTER (9), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/read-back-host-mismatch", Fixture, GINT_TO_POINTER (11), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/read-back-topic-mismatch", Fixture, GINT_TO_POINTER (12), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/read-back-matches", Fixture, GINT_TO_POINTER (13), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/refused-alternative-hosts", Fixture, GINT_TO_POINTER (14), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/refused-scheduler-module/missing", Fixture, GINT_TO_POINTER (15), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/refused-scheduler-module/duplicate", Fixture, GINT_TO_POINTER (16), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/refused-scheduler-module/classic", Fixture, GINT_TO_POINTER (17), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/renamed-scheduler-module", Fixture, GINT_TO_POINTER (18), setup, create_room, teardown);
  g_test_add ("/zoom-web/create/refused-scheduler-module/unreviewed", Fixture, GINT_TO_POINTER (19), setup, create_room, teardown);
  g_test_add ("/zoom-web/lifecycle", Fixture, GINT_TO_POINTER (0), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-shared-series", Fixture, GINT_TO_POINTER (7), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-scope-changed", Fixture, GINT_TO_POINTER (8), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-wrong-remote-owner", Fixture, GINT_TO_POINTER (1), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-delete-lost-outcome", Fixture, GINT_TO_POINTER (2), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-update-changed-id", Fixture, GINT_TO_POINTER (3), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-sync-enabled", Fixture, GINT_TO_POINTER (4), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-invalid-id", Fixture, GINT_TO_POINTER (5), setup, lifecycle_room, teardown);
  g_test_add ("/zoom-web/lifecycle-expired-session", Fixture, GINT_TO_POINTER (6), setup, lifecycle_room, teardown);
  return g_test_run ();
}
