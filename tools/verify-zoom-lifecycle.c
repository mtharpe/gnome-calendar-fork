/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Developer-only smoke test: one no-attendee room, never a Calendar event.
 * The exclusive journal prevents a retry from creating another room. */
#include "gcal-conference-operation.h"
#include "gcal-conference-zoom-web.h"
#include "gcal-conference-event.h"
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#define PROFILE_UUID "c898013e-1d5e-4bc8-bb32-bac760d15ec9"
static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
static GAsyncResult *
await_result (GAsyncResult **pending)
{
  while (!*pending)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (pending);
}
static gboolean
save (const char *path, JsonObject *journal, const char *stage, GError **error)
{
  json_object_set_string_member (journal, "stage", stage);
  g_autoptr (JsonNode) node = json_node_new (JSON_NODE_OBJECT);
  json_node_set_object (node, journal);
  g_autofree char *json = json_to_string (node, TRUE);
  return g_file_set_contents_full (path, json, -1,
                                   G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, error);
}
static const char *
string (JsonObject *object, const char *key)
{
  JsonNode *node = json_object_get_member (object, key);
  return node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING ? json_node_get_string (node) : NULL;
}
static GcalConferenceResource *
recorded_resource (JsonObject *record, GError **error)
{
  const char *text = string (record, "resource");
  g_autoptr (GVariant) variant = text ? g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), text, NULL, NULL, error) : NULL;
  return variant ? gcal_conference_resource_deserialize (variant, error) : NULL;
}
static int
self_test (void)
{
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("zoom", PROFILE_UUID, "fixture-owner", "https://zoom.us/accounts/fixture-org", "12345678901", "https://zoom.us/j/12345678901?pwd=participant", NULL);
  resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE;
  g_autoptr (GVariant) serialized = gcal_conference_resource_serialize (resource);
  g_autofree char *text = g_variant_print (serialized, TRUE);
  g_autoptr (JsonObject) record = json_object_new ();
  json_object_set_string_member (record, "resource", text);
  g_autoptr (GcalConferenceResource) restored = recorded_resource (record, NULL);
  return restored && !g_strcmp0 (restored->remote_id, resource->remote_id) &&
    !g_strcmp0 (restored->owner_subject, resource->owner_subject) && restored->capabilities == resource->capabilities ? 0 : 1;
}
static int
prepare (const char *path, gboolean recurring)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GFileOutputStream) reserved = g_file_create (file, G_FILE_CREATE_PRIVATE, NULL, &error);
  if (!reserved || !g_output_stream_close (G_OUTPUT_STREAM (reserved), NULL, &error))
    {
      g_printerr ("Journal already exists or cannot be reserved; no network action taken.\n");
      return 1;
    }
  g_autoptr (JsonObject) journal = json_object_new ();
  g_autoptr (GDateTime) now = g_date_time_new_now_utc ();
  g_autoptr (GDateTime) tomorrow = g_date_time_add_days (now, 1);
  g_autoptr (GDateTime) start = g_date_time_new_utc (g_date_time_get_year (tomorrow), g_date_time_get_month (tomorrow), g_date_time_get_day_of_month (tomorrow), 12, 0, 0);
  g_autofree char *iso = g_date_time_format_iso8601 (start);
  g_autofree char *operation = g_uuid_string_random ();
  json_object_set_string_member (journal, "profileUuid", PROFILE_UUID);
  json_object_set_string_member (journal, "operationUuid", operation);
  json_object_set_string_member (journal, "title", "GNOME Calendar temporary integration test — no attendees");
  json_object_set_string_member (journal, "start", iso);
  if (recurring)
    {
      json_object_set_string_member (journal, "fixture", "zoom-classic-recurring-v1");
      json_object_set_string_member (journal, "title", "GNOME Calendar recurring Zoom compatibility test");
      json_object_set_string_member (journal, "start", "2026-11-16T12:00:00Z");
      json_object_set_int_member (journal, "durationMinutes", 15);
      json_object_set_boolean_member (journal, "recurring", TRUE);
      json_object_set_boolean_member (journal, "calendarEvent", FALSE);
      json_object_set_array_member (journal, "attendees", json_array_new ());
      json_object_set_string_member (journal, "providerScope", "One non-PMI CLASSIC reusable series link; Calendar alone owns two weekly occurrences Nov 16/23 2026 12:00–12:15 UTC. This diagnostic creates no Calendar event or invitations.");
      json_object_set_string_member (journal, "steps", "Read-only identify pins host/org/email for review. Then separately approved create + inspect, title update + inspect, delete exact recorded Zoom series ID. Existing local WebKit SSO and production provider only; no admin API registration.");
      json_object_set_string_member (journal, "authorization", "Unarmed review plan; no live permission granted. Prior lifecycle permission is consumed. Each --recurring-step requires explicit user approval for this fixture and current host.");
      json_object_set_string_member (journal, "unknownOutcome", "Never replay create or update after dispatch. If an exact ID was recorded, explicit delete may inspect and clean up only that resource. Unknown creation without an ID requires manual reconciliation.");
    }
  if (!save (path, journal, recurring ? "prepared-recurring" : "prepared", &error))
    return 1;
  g_print ("Prepared one 15-minute %sZoom test at %s, with no attendees. No network action taken.\n", recurring ? "CLASSIC recurring " : "", recurring ? "2026-11-16T12:00:00Z" : iso);
  return 0;
}
static gboolean
flag (JsonObject *journal, const char *key, gboolean expected)
{
  JsonNode *node = json_object_get_member (journal, key);
  return node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_BOOLEAN &&
    json_node_get_boolean (node) == expected;
}
static gboolean
recurring_fixture (JsonObject *journal)
{
  const char *operation = string (journal, "operationUuid");
  JsonNode *people = json_object_get_member (journal, "attendees");
  JsonNode *duration = json_object_get_member (journal, "durationMinutes");
  return !g_strcmp0 (string (journal, "fixture"), "zoom-classic-recurring-v1") &&
    !g_strcmp0 (string (journal, "profileUuid"), PROFILE_UUID) && operation && g_uuid_string_is_valid (operation) &&
    !g_strcmp0 (string (journal, "title"), "GNOME Calendar recurring Zoom compatibility test") &&
    !g_strcmp0 (string (journal, "start"), "2026-11-16T12:00:00Z") &&
    flag (journal, "recurring", TRUE) && flag (journal, "calendarEvent", FALSE) &&
    duration && JSON_NODE_HOLDS_VALUE (duration) && json_node_get_value_type (duration) == G_TYPE_INT64 &&
    json_node_get_int (duration) == 15 && people && JSON_NODE_HOLDS_ARRAY (people) &&
    json_array_get_length (json_node_get_array (people)) == 0;
}
static gboolean
recurring_resource (GcalConferenceResource *resource)
{
  if (!resource || g_strcmp0 (resource->provider_id, "zoom") ||
      g_strcmp0 (resource->connection_uuid, PROFILE_UUID) || !resource->remote_id ||
      !(resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) ||
      !(resource->capabilities & GCAL_CONFERENCE_CAPABILITY_DELETE) ||
      (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) ||
      !gcal_conference_event_validate_join_uri ("zoom", resource->join_uri)) return FALSE;
  gsize length = strlen (resource->remote_id);
  if (length < 9 || length > 11) return FALSE;
  for (const char *p = resource->remote_id; *p; p++) if (!g_ascii_isdigit (*p)) return FALSE;
  g_autoptr (GUri) uri = g_uri_parse (resource->join_uri, G_URI_FLAGS_NONE, NULL);
  g_autofree char *expected = g_strconcat ("/j/", resource->remote_id, NULL);
  return uri && !g_strcmp0 (g_uri_get_path (uri), expected);
}
static gboolean
same_recurring_resource (GcalConferenceResource *a, GcalConferenceResource *b)
{
  return recurring_resource (a) && recurring_resource (b) &&
    !g_strcmp0 (a->remote_id, b->remote_id) && !g_strcmp0 (a->join_uri, b->join_uri) &&
    !g_strcmp0 (a->owner_subject, b->owner_subject) && !g_strcmp0 (a->owner_issuer, b->owner_issuer);
}
static GcalConferenceConnection *
recurring_expected_identity (JsonObject *journal, GError **error)
{
  const char *subject = string (journal, "hostSubject"), *issuer = string (journal, "hostIssuer");
  const char *email = string (journal, "hostEmail");
  if (!subject || !*subject || !issuer || !*issuer || !email || !*email) return NULL;
  return gcal_conference_connection_new (PROFILE_UUID, "zoom", subject, issuer, email, "", error);
}
static gboolean
recurring_identity_matches (JsonObject *journal, GcalConferenceConnection *connection)
{
  return connection && !g_strcmp0 (gcal_conference_connection_get_uuid (connection), PROFILE_UUID) &&
    !g_strcmp0 (gcal_conference_connection_get_provider (connection), "zoom") &&
    string (journal, "hostSubject") && string (journal, "hostIssuer") && string (journal, "hostEmail") &&
    !g_strcmp0 (gcal_conference_connection_get_subject (connection), string (journal, "hostSubject")) &&
    !g_strcmp0 (gcal_conference_connection_get_issuer (connection), string (journal, "hostIssuer")) &&
    !g_strcmp0 (gcal_conference_connection_get_email (connection), string (journal, "hostEmail"));
}
static gboolean
recurring_step_allowed (JsonObject *journal, const char *step)
{
  const char *stage = string (journal, "stage");
  if (!recurring_fixture (journal) || !stage) return FALSE;
  if (!strcmp (step, "identify"))
    return (!strcmp (stage, "prepared-recurring") || !strcmp (stage, "recurring-identifying")) &&
      !json_object_has_member (journal, "hostSubject") && !json_object_has_member (journal, "hostIssuer") &&
      !json_object_has_member (journal, "hostEmail");
  if (!strcmp (step, "create"))
    return (!strcmp (stage, "identified-recurring") || !strcmp (stage, "recurring-connecting")) &&
      string (journal, "hostSubject") && string (journal, "hostIssuer") && string (journal, "hostEmail");
  if (!strcmp (step, "update")) return !strcmp (stage, "recurring-created-inspected") || !strcmp (stage, "recurring-update-connecting");
  if (!strcmp (step, "delete"))
    return !strcmp (stage, "recurring-created") || !strcmp (stage, "recurring-created-inspected") ||
      !strcmp (stage, "recurring-update-connecting") ||
      !strcmp (stage, "recurring-update-dispatched") || !strcmp (stage, "recurring-updated") ||
      !strcmp (stage, "recurring-updated-inspected") || !strcmp (stage, "recurring-delete-dispatched") ||
      !strcmp (stage, "recurring-cleanup-connecting");
  return FALSE;
}
static int
recurring_step (const char *step, const char *profile, const char *path)
{
  g_autofree char *lock_path = g_strconcat (path, ".lock", NULL);
  int fd = g_open (lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  GStatBuf st;
  if (fd < 0 || fstat (fd, &st) || !S_ISREG (st.st_mode) || st.st_uid != getuid () ||
      (st.st_mode & 0077) || flock (fd, LOCK_EX | LOCK_NB)) return 2;
  g_autoptr (GError) error = NULL;
  g_autoptr (JsonParser) parser = json_parser_new ();
  if (g_lstat (path, &st) || !S_ISREG (st.st_mode) || st.st_uid != getuid () || (st.st_mode & 0077) ||
      st.st_size > 65536 || !json_parser_load_from_file (parser, path, &error) ||
      !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser))) { close (fd); return 2; }
  JsonObject *journal = json_node_get_object (json_parser_get_root (parser));
  if (!recurring_step_allowed (journal, step))
    { close (fd); g_printerr ("Journal does not authorize this recurring action; no network action taken.\n"); return 2; }
  gboolean identifying = !strcmp (step, "identify"), creating = !strcmp (step, "create"), updating = !strcmp (step, "update");
  g_autoptr (GcalConferenceConnection) expected = identifying ? NULL : recurring_expected_identity (journal, &error);
  if (!identifying && !expected) { close (fd); return 2; }
  g_autoptr (GcalConferenceResource) resource = (creating || identifying) ? NULL : recorded_resource (journal, &error);
  if (!creating && !identifying && (!recurring_resource (resource) ||
      g_strcmp0 (resource->remote_id, string (journal, "recordedRemoteId")) ||
      g_strcmp0 (resource->join_uri, string (journal, "recordedJoinUri")) ||
      g_strcmp0 (resource->owner_subject, string (journal, "hostSubject")) ||
      g_strcmp0 (resource->owner_issuer, string (journal, "hostIssuer")))) { close (fd); return 2; }
  if (!save (path, journal, identifying ? "recurring-identifying" : creating ? "recurring-connecting" : updating ? "recurring-update-connecting" : "recurring-cleanup-connecting", &error))
    { close (fd); return 1; }
  gtk_init ();
  g_autoptr (GFile) root = g_file_new_for_path (profile);
  g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, &error);
  if (!sessions) { close (fd); return 1; }
  g_autoptr (GcalConferenceProvider) provider = gcal_conference_zoom_web_new_full (sessions, TRUE);
  GAsyncResult *pending = NULL;
  gcal_conference_provider_connect_async (provider, PROFILE_UUID, expected, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_provider_connect_finish (provider, result, &error);
  g_autoptr (GcalConferenceResource) inspected_for_delete = NULL;
  if (!connection || !(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK)) goto failed;
  if (identifying)
    {
      /* This is the only place the proposed host identity is recorded. It is
       * reviewable before approval; mutation paths never overwrite that pin. */
      json_object_set_string_member (journal, "hostSubject", gcal_conference_connection_get_subject (connection));
      json_object_set_string_member (journal, "hostIssuer", gcal_conference_connection_get_issuer (connection));
      json_object_set_string_member (journal, "hostEmail", gcal_conference_connection_get_email (connection));
      if (!save (path, journal, "identified-recurring", &error)) goto failed;
      close (fd);
      g_print ("host_identity_identified=true\nplan_unarmed=true\nnetwork_mutations=false\n");
      return 0;
    }
  if (!recurring_identity_matches (journal, connection))
    {
      g_set_error_literal (&error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH,
        "The current Zoom host does not match the reviewed identity");
      goto failed;
    }
  if (!creating && !gcal_conference_provider_owns_resource (provider, connection, resource)) goto failed;
  if (creating || updating)
    {
      g_autoptr (GDateTime) start = g_date_time_new_from_iso8601 ("2026-11-16T12:00:00Z", NULL);
      g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 15);
      g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (string (journal, "operationUuid"), updating
        ? "GNOME Calendar recurring Zoom compatibility test updated" : string (journal, "title"), start, end, "UTC", TRUE);
      g_autoptr (GcalConferenceResource) saved = NULL, inspected_after_save = NULL;
      g_autoptr (GVariant) serialized = NULL;
      g_autofree char *text = NULL;
      if (!creating)
        {
          g_clear_object (&result);
          gcal_conference_provider_inspect_async (provider, connection, resource, NULL, completed, &pending);
          result = await_result (&pending);
          g_autoptr (GcalConferenceResource) inspected = gcal_conference_provider_inspect_finish (provider, result, &error);
          if (!same_recurring_resource (resource, inspected)) goto failed;
        }
      /* Reviewed host fields are immutable across all live mutation phases. */
      if (!save (path, journal, creating ? "recurring-create-dispatched" : "recurring-update-dispatched", &error)) goto failed;
      g_clear_object (&result);
      if (creating) gcal_conference_provider_create_async (provider, connection, request, NULL, completed, &pending);
      else gcal_conference_provider_update_async (provider, connection, request, resource, NULL, completed, &pending);
      result = await_result (&pending);
      saved = creating
        ? gcal_conference_provider_create_finish (provider, result, &error)
        : gcal_conference_provider_update_finish (provider, result, &error);
      if (!recurring_resource (saved) || !gcal_conference_provider_owns_resource (provider, connection, saved) ||
          (!creating && !same_recurring_resource (resource, saved))) goto failed;
      serialized = gcal_conference_resource_serialize (saved);
      text = g_variant_print (serialized, TRUE);
      json_object_set_string_member (journal, "resource", text);
      json_object_set_string_member (journal, "recordedRemoteId", saved->remote_id);
      json_object_set_string_member (journal, "recordedJoinUri", saved->join_uri);
      if (!save (path, journal, creating ? "recurring-created" : "recurring-updated", &error)) goto failed;
      g_clear_object (&result);
      gcal_conference_provider_inspect_async (provider, connection, saved, NULL, completed, &pending);
      result = await_result (&pending);
      inspected_after_save = gcal_conference_provider_inspect_finish (provider, result, &error);
      if (!same_recurring_resource (saved, inspected_after_save) ||
          !save (path, journal, creating ? "recurring-created-inspected" : "recurring-updated-inspected", &error)) goto failed;
      close (fd);
      g_print ("recurring_scope_verified=true\nexact_resource_inspected=true\npaused_for_review=true\ncalendar_events_created=0\nattendees=0\n");
      return 0;
    }
  /* Delete also inspects first: the production adapter confirms original host,
   * non-PMI and CLASSIC scope. Never delete an arbitrary or single-event ID. */
  g_clear_object (&result);
  gcal_conference_provider_inspect_async (provider, connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  inspected_for_delete = gcal_conference_provider_inspect_finish (provider, result, &error);
  if (!same_recurring_resource (resource, inspected_for_delete) || !save (path, journal, "recurring-delete-dispatched", &error)) goto failed;
  g_clear_object (&result);
  gcal_conference_provider_delete_async (provider, connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  if (!gcal_conference_provider_delete_finish (provider, result, &error) || !save (path, journal, "recurring-deleted", &error)) goto failed;
  close (fd);
  g_print ("exact_recurring_delete_confirmed=true\ncalendar_events_created=0\nattendees=0\n");
  return 0;
failed:
  close (fd);
  g_printerr ("Recurring lifecycle stopped (%s:%d). No automatic retry; retain private journal.\n",
    error ? g_quark_to_string (error->domain) : "unconfirmed", error ? error->code : 0);
  return 1;
}
static int
self_test_recurring (void)
{
  g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new ("zoom", PROFILE_UUID,
    "fixture-owner", "https://zoom.us/accounts/fixture-org", "12345678901", "https://zoom.us/j/12345678901?pwd=participant", NULL);
  resource->capabilities = GCAL_CONFERENCE_CAPABILITY_SERIES_LINK | GCAL_CONFERENCE_CAPABILITY_DELETE;
  g_autoptr (GVariant) variant = gcal_conference_resource_serialize (resource);
  g_autofree char *text = g_variant_print (variant, TRUE);
  g_autoptr (JsonObject) record = json_object_new ();
  json_object_set_string_member (record, "resource", text);
  g_autoptr (GcalConferenceResource) restored = recorded_resource (record, NULL);
  if (!same_recurring_resource (resource, restored)) return 1;
  restored->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  if (recurring_resource (restored)) return 1;
  restored->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK | GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT;
  if (recurring_resource (restored)) return 1;
  restored->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT;
  g_free (restored->remote_id); restored->remote_id = g_strdup ("10987654321");
  if (recurring_resource (restored)) return 1;
  g_autoptr (GDateTime) start = g_date_time_new_from_iso8601 ("2026-11-16T12:00:00Z", NULL);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 15);
  g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b",
    "GNOME Calendar recurring Zoom compatibility test", start, end, "UTC", TRUE);
  if (!request || !request->recurring) return 1;
  g_print ("recurring_scope_verified=true\nresource_roundtrip_verified=true\nnetwork_mutations=false\n");
  return 0;
}
static int
self_test_recurring_identity (void)
{
  g_autoptr (JsonObject) journal = json_object_new ();
  json_object_set_string_member (journal, "hostSubject", "reviewed-host");
  json_object_set_string_member (journal, "hostIssuer", "https://zoom.us/accounts/reviewed-org");
  json_object_set_string_member (journal, "hostEmail", "reviewed@example.com");
  g_autoptr (JsonNode) before = json_node_new (JSON_NODE_OBJECT);
  json_node_set_object (before, journal);
  g_autofree char *original = json_to_string (before, FALSE);
  g_autoptr (GcalConferenceConnection) expected = recurring_expected_identity (journal, NULL);
  if (!expected || !recurring_identity_matches (journal, expected)) return 1;
  const char *subjects[] = { "different-host", "reviewed-host", "reviewed-host" };
  const char *issuers[] = { "https://zoom.us/accounts/reviewed-org", "https://zoom.us/accounts/different-org", "https://zoom.us/accounts/reviewed-org" };
  const char *emails[] = { "reviewed@example.com", "reviewed@example.com", "different@example.com" };
  guint blocked = 0;
  for (guint i = 0; i < G_N_ELEMENTS (subjects); i++)
    {
      g_autoptr (GcalConferenceConnection) actual = gcal_conference_connection_new (PROFILE_UUID, "zoom",
        subjects[i], issuers[i], emails[i], "", NULL);
      if (!actual || recurring_identity_matches (journal, actual)) return 1;
      blocked++;
    }
  g_autofree char *after = json_to_string (before, FALSE);
  if (strcmp (original, after)) return 1;
  g_print ("identity_mismatches_blocked=%u\napproved_identity_unchanged=true\nnetwork_mutations=false\n", blocked);
  return 0;
}
int
main (int argc, char **argv)
{
  if (!g_file_test ("/run/.containerenv", G_FILE_TEST_EXISTS) && !g_file_test ("/.dockerenv", G_FILE_TEST_EXISTS))
    return 2;
  umask (077);
  if (argc == 2 && g_str_equal (argv[1], "--self-test-recurring-identity")) return self_test_recurring_identity ();
  if (argc == 2 && g_str_equal (argv[1], "--self-test-recurring")) return self_test_recurring ();
  if (argc == 3 && g_str_equal (argv[1], "--prepare-recurring")) return prepare (argv[2], TRUE);
  if (argc == 5 && g_str_equal (argv[1], "--recurring-step")) return recurring_step (argv[2], argv[3], argv[4]);
  if (argc == 2 && g_str_equal (argv[1], "--self-test")) return self_test ();
  if (argc < 3) return 2;
  if (argc == 3 && g_str_equal (argv[1], "--prepare"))
    return prepare (argv[2], FALSE);
  if (argc != 4 || (!g_str_equal (argv[1], "--run") && !g_str_equal (argv[1], "--cleanup")))
    return 2;
  gboolean cleanup = g_str_equal (argv[1], "--cleanup");
  const char *path = argv[3];
  /* A stable lock file survives atomic journal replacement. O_NOFOLLOW and
   * private ownership checks keep an accidental alias from becoming a lock. */
  g_autofree char *lock_path = g_strconcat (path, ".lock", NULL);
  int lock_fd = g_open (lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  GStatBuf lock_stat;
  if (lock_fd < 0 || fstat (lock_fd, &lock_stat) || !S_ISREG (lock_stat.st_mode) ||
      (lock_stat.st_mode & 0077) || lock_stat.st_uid != getuid () || flock (lock_fd, LOCK_EX | LOCK_NB))
    return 2;
  g_autoptr (GError) error = NULL;
  g_autoptr (JsonParser) parser = json_parser_new ();
  GStatBuf stat;
  if (g_lstat (path, &stat) || !S_ISREG (stat.st_mode) || (stat.st_mode & 0077) || stat.st_uid != getuid () || stat.st_size > 65536 ||
      !json_parser_load_from_file (parser, path, &error) || !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser)))
    return 2;
  JsonObject *journal = json_node_get_object (json_parser_get_root (parser));
  const char *stage = string (journal, "stage");
  if (string (journal, "fixture") || g_strcmp0 (string (journal, "profileUuid"), PROFILE_UUID) ||
      (!cleanup && g_strcmp0 (stage, "prepared")) || (cleanup && (!json_object_has_member (journal, "resource") || !g_strcmp0 (stage, "deleted"))))
    {
      g_printerr ("Journal does not authorize this action; no network action taken.\n");
      return 2;
    }
  g_autoptr (GDateTime) start = string (journal, "start") ? g_date_time_new_from_iso8601 (string (journal, "start"), NULL) : NULL;
  if (!start || !string (journal, "operationUuid") || !g_uuid_string_is_valid (string (journal, "operationUuid")) || !string (journal, "title"))
    return 2;
  /* Claim the prepared run before opening the browser. A failed/unknown run
   * cannot be replayed as another create. Keep this record for exact cleanup. */
  if (!save (path, journal, cleanup ? "cleanup-connecting" : "connecting", &error))
    return 1;
  gtk_init ();
  g_autoptr (GFile) root = g_file_new_for_path (argv[2]);
  g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, &error);
  if (!sessions)
    return 1;
  g_autoptr (GcalConferenceProvider) provider = gcal_conference_zoom_web_new_full (sessions, TRUE);
  GAsyncResult *pending = NULL;
  gcal_conference_provider_connect_async (provider, PROFILE_UUID, NULL, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_provider_connect_finish (provider, result, &error);
  g_autoptr (GcalConferenceResource) resource = NULL;
  if (!connection)
    goto failed;
  if (cleanup)
    {
      resource = recorded_resource (journal, &error);
      if (!resource || !gcal_conference_provider_owns_resource (provider, connection, resource))
        goto failed;
    }
  else
    {
      g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 15);
      g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (string (journal, "operationUuid"), string (journal, "title"), start, end, "UTC", FALSE);
      if (!save (path, journal, "create-dispatched", &error))
        goto failed;
      g_clear_object (&result);
      gcal_conference_provider_create_async (provider, connection, request, NULL, completed, &pending);
      result = await_result (&pending);
      resource = gcal_conference_provider_create_finish (provider, result, &error);
      if (!resource)
        goto failed;
      g_autoptr (GVariant) serialized = gcal_conference_resource_serialize (resource);
      g_autofree char *text = g_variant_print (serialized, TRUE);
      json_object_set_string_member (journal, "resource", text);
      if (!save (path, journal, "created", &error))
        goto failed;
      g_clear_object (&result);
      gcal_conference_provider_inspect_async (provider, connection, resource, NULL, completed, &pending);
      result = await_result (&pending);
      g_autoptr (GcalConferenceResource) inspected = gcal_conference_provider_inspect_finish (provider, result, &error);
      if (!inspected || !save (path, journal, "update-dispatched", &error))
        goto failed;
      g_free (request->title);
      request->title = g_strdup ("GNOME Calendar temporary integration test — updated, no attendees");
      g_clear_object (&result);
      gcal_conference_provider_update_async (provider, connection, request, resource, NULL, completed, &pending);
      result = await_result (&pending);
      g_autoptr (GcalConferenceResource) updated = gcal_conference_provider_update_finish (provider, result, &error);
      if (!updated || !save (path, journal, "updated", &error))
        goto failed;
    }
  if (!save (path, journal, "delete-dispatched", &error))
    goto failed;
  g_clear_object (&result);
  gcal_conference_provider_delete_async (provider, connection, resource, NULL, completed, &pending);
  result = await_result (&pending);
  if (!gcal_conference_provider_delete_finish (provider, result, &error) || !save (path, journal, "deleted", &error))
    goto failed;
  g_print ("Zoom confirmed deletion of the exact test meeting. Private recovery journal retained.\n");
  return 0;
failed:
  /* No provider values, URLs or response bodies in logs. The private journal
   * holds the exact ID when known. Never retry a create after an unknown. */
  g_printerr ("Lifecycle stopped (%s:%d). No automatic retry; retain the private journal for recovery.\n",
              error ? g_quark_to_string (error->domain) : "unconfirmed", error ? error->code : 0);
  return 1;
}
