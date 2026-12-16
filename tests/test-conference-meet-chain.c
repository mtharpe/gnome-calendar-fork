/* SPDX-License-Identifier: GPL-3.0-or-later */
/* #65: the Meet calendar-event path as one chain, from the editor dialog
 * through the conference manager and the real Meet calendar-service adapter
 * to a stub Google Calendar endpoint. A daily series of eight meetings with
 * one guest and a Meet room is created, split at its third meeting with All
 * Future Events, and both halves are deleted from their first meetings, the
 * past half first (series A) or the future half first (series B).
 *
 * Every change reaches Google through its Calendar API with sendUpdates=all
 * (#68): the inserts, the past half's shortened rule (a PATCH) and each
 * half's delete, so Google tells the guests. Google is a stub here: whether
 * it mails them is left to a live run. Google's copy reaches the calendar
 * when EDS refreshes, with its UID and the room's X-GOOGLE-CONFERENCE, as
 * Google's CalDAV feed has it. */
#include "gcal-application.h"
#include "gcal-attendees-section.h"
#include "gcal-calendar-write-private.h"
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-event.h"
#include "gcal-conference-http.h"
#include "gcal-conference-manager.h"
#include "gcal-conference-operation.h"
#include "gcal-conference-section.h"
#include "gcal-conference-store.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-conference-workstation.h"
#include "gcal-context.h"
#include "gcal-event-editor-dialog.h"
#include "gcal-event-editor-section.h"
#include "gcal-event-removal.h"
#include "gcal-series-test-backend.h"
#include "gcal-timeline.h"
#include "gcal-utils.h"
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <sqlite3.h>

#define CONNECTION_UUID "887a2fba-60a5-4f88-91ce-c1a113f2732b"
#define OWNER "first@example.org"
#define GUEST "guest@example.org"
#define CALENDAR_API "https://www.googleapis.com/calendar/v3"
#define OWNER_CHECK "GET /users/me/calendarList/first%40example.org"
#define INSERT "POST /calendars/first%40example.org/events?conferenceDataVersion=1&sendUpdates=all"
#define EVENT "/calendars/first%40example.org/events/"
/* The series: daily, eight meetings from Monday 4 January 2027, 15:00 UTC. */
#define PAST_MEETINGS "20270104T150000Z 20270105T150000Z"
#define FUTURE_MEETINGS "20270106T150000Z 20270107T150000Z 20270108T150000Z 20270109T150000Z 20270110T150000Z 20270111T150000Z"

typedef struct
{
  char *method, *path, *if_match;
  JsonNode *body;
} GoogleCall;

static void
google_call_free (gpointer data)
{
  GoogleCall *call = data;
  g_free (call->method);
  g_free (call->path);
  g_free (call->if_match);
  g_clear_pointer (&call->body, json_node_unref);
  g_free (call);
}

/* The stub Google Calendar API: the caller's identity, the calendar's owner
 * check, and inserting, reading, patching and deleting events. Anything else
 * is refused and counted. */
typedef struct
{
  GcalConferenceHttp parent;
  GPtrArray *calls;
  /* Google's events by ID; a deleted one stays, as NULL. */
  GHashTable *events;
  /* Its cancelled occurrences, "<series ID>_<occurrence>". */
  GHashTable *cancelled;
  /* Its modified occurrences, by the same ID: held whatever the rule (#69). */
  GHashTable *exceptions;
  /* Its changed occurrences, by the same ID: the fields each PATCH set (#76). */
  GHashTable *amended;
  guint identity_reads, unexpected, inserts, patches, deletes, cancels, etags, instance_reads, window_reads, amends;
  /* Apply the next PATCH or DELETE, then lose Google's reply to it. */
  gboolean lose_reply;
  /* The same, for the next request of this method alone (#76). */
  const char *lose_reply_to;
  /* A PATCH of a rule drops the modified occurrences it no longer holds. */
  gboolean drop_exceptions;
  /* Google's occurrence IDs end with this, unlike the derived ones (#69). */
  const char *occurrence_suffix;
  /* Answer the next insert with this status, creating nothing (#67). */
  guint insert_status;
  /* An edit made elsewhere, right after the next insert (#79): the series
   * edit_id, the calendar's edit_uid, moves to edit_location, on Google and
   * in the calendar, as synced. */
  const char *edit_id, *edit_uid, *edit_location;
} GoogleStub;
typedef GcalConferenceHttpClass GoogleStubClass;
G_DEFINE_TYPE (GoogleStub, google_stub, GCAL_TYPE_CONFERENCE_HTTP)

/* Every write the calendar was asked for, in order: "KIND SCOPE UID|RID". */
typedef struct
{
  SeriesBackend parent;
  GPtrArray *writes;
} ChainBackend;
typedef SeriesBackendClass ChainBackendClass;
G_DEFINE_TYPE (ChainBackend, chain_backend, series_backend_get_type ())

typedef struct
{
  char *directory, *path;
  GDBusConnection *bus;
  guint root_id, token_id;
  GoogleStub *google;
  GcalConferenceWorkstation *auth;
  GcalConferenceStore *store;
  GcalConferenceConnection *connection;
  GcalConferenceProvider *meet;
  ChainBackend *backend;
  GcalManager *calendar_manager;
  GcalConferenceManager *manager;
  GListStore *calendars, *sources;
  GcalCalendar *calendar, *other;
  GcalTimeline *timeline;
  GcalApplication *application;
  GtkWindow *window;
  /* Events Google holds that the calendar has not synced yet. */
  GPtrArray *unsynced;
  /* UIDs Google deleted that the calendar still holds. */
  GPtrArray *unsynced_removals;
  /* Records ("UID|RID") Google dropped that the calendar still holds. */
  GPtrArray *unsynced_dropped;
  gboolean closed, removal_finished;
  GcalEventRemoval *removal;
  guint banner_reveals, toasts, saves, refreshes;
  /* The banner's last title. */
  char *banner;
} Fixture;
static Fixture *current;
/* The event the Meet adapter was last handed to insert, and its last refusal. */
static ECalComponent *handed_over;
/* And the occurrence it was last handed to change (#76). */
static ECalComponent *handed_amendment;
static char *adapter_refusal;

/*
 * The calendar: its writes are logged, then applied by SeriesBackend.
 */

static void
log_write (ChainBackend *self, GcalCalendarWriteKind kind, ECalComponent *snapshot, GcalRecurrenceModType mod)
{
  const char *what = kind == GCAL_CALENDAR_WRITE_CREATE ? "CREATE" : kind == GCAL_CALENDAR_WRITE_UPDATE ? "UPDATE"
                   : kind == GCAL_CALENDAR_WRITE_REMOVE ? "REMOVE" : "MOVE";
  const char *scope = mod == GCAL_RECURRENCE_MOD_ALL ? "ALL" : mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE ? "FUTURE"
                    : mod == GCAL_RECURRENCE_MOD_THIS_ONLY ? "THIS" : "NONE";
  g_autofree char *key = series_backend_key_for (snapshot);
  g_ptr_array_add (self->writes, g_strdup_printf ("%s %s %s", what, scope, key));
}
#define CHAIN_WRITE(vfunc)                                                                                         \
  static void chain_##vfunc (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,  \
                             ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod,               \
                             GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)                     \
  {                                                                                                                  \
    log_write ((ChainBackend *) backend, kind, snapshot, mod);                                                     \
    ((GcalCalendarWriteBackendClass *) chain_backend_parent_class)->vfunc (backend, kind, calendar, destination,     \
                                                                            snapshot, mod, cancel, callback, data);  \
  }
CHAIN_WRITE (run_async)
CHAIN_WRITE (run_guarded_async)
CHAIN_WRITE (run_online_async)
static void
chain_backend_finalize (GObject *object)
{
  g_ptr_array_unref (((ChainBackend *) object)->writes);
  G_OBJECT_CLASS (chain_backend_parent_class)->finalize (object);
}
static void
chain_backend_class_init (ChainBackendClass *klass)
{
  klass->run_async = chain_run_async;
  klass->run_guarded_async = chain_run_guarded_async;
  klass->run_online_async = chain_run_online_async;
  G_OBJECT_CLASS (klass)->finalize = chain_backend_finalize;
}
static void
chain_backend_init (ChainBackend *self)
{
  self->writes = g_ptr_array_new_with_free_func (g_free);
}
static GHashTable *
events (Fixture *f)
{
  return f->backend->parent.events;
}

/*
 * Google.
 */

/* The calendar's copy once EDS syncs it: what was inserted, under Google's
 * UID, organized by the calendar's owner, with Google's conference property. */
static ECalComponent *
synced_copy (ECalComponent *inserted, const char *uid, const char *link)
{
  ECalComponent *copy = e_cal_component_clone (inserted);
  ICalComponent *ical = e_cal_component_get_icalcomponent (copy);
  e_cal_component_set_uid (copy, uid);
  ICalProperty *organizer = i_cal_component_get_first_property (ical, I_CAL_ORGANIZER_PROPERTY);
  if (organizer)
    {
      i_cal_component_remove_property (ical, organizer);
      g_object_unref (organizer);
    }
  i_cal_component_take_property (ical, i_cal_property_new_organizer ("mailto:" OWNER));
  e_cal_util_component_set_x_property (ical, "X-GOOGLE-CONFERENCE", link);
  return copy;
}
/* That edit made elsewhere (#79). */
static void
google_edit_elsewhere (GoogleStub *self)
{
  JsonNode *stored = g_hash_table_lookup (self->events, self->edit_id);
  g_assert_nonnull (stored);
  JsonObject *event = json_node_get_object (stored);
  json_object_set_string_member (event, "location", self->edit_location);
  g_autofree char *etag = g_strdup_printf ("\"31811617847120%02u\"", ++self->etags);
  json_object_set_string_member (event, "etag", etag);
  g_autofree char *key = g_strdup_printf ("%s|", self->edit_uid);
  ECalComponent *master = g_hash_table_lookup (current->backend->parent.events, key);
  g_assert_nonnull (master);
  i_cal_component_set_location (e_cal_component_get_icalcomponent (master), self->edit_location);
  self->edit_id = NULL;
}
static char *
google_insert (GoogleStub *self, JsonNode *body)
{
  guint n = ++self->inserts;
  g_autofree char *uid = g_strdup_printf ("meet-chain-%u@google.com", n);
  g_autofree char *link = g_strdup_printf ("https://meet.google.com/abc-defg-hi%c", 'a' + n);
  g_autoptr (JsonNode) reply = json_node_copy (body);
  JsonObject *event = json_node_get_object (reply);
  json_object_set_string_member (event, "iCalUID", uid);
  g_autofree char *etag = g_strdup_printf ("\"31811617847120%02u\"", ++self->etags);
  json_object_set_string_member (event, "etag", etag);
  JsonObject *organizer = json_object_new ();
  json_object_set_string_member (organizer, "email", OWNER);
  json_object_set_boolean_member (organizer, "self", TRUE);
  json_object_set_object_member (event, "organizer", organizer);
  json_object_set_string_member (event, "hangoutLink", link);
  g_assert_true (json_object_has_member (event, "conferenceData"));
  JsonObject *conference = json_object_get_object_member (event, "conferenceData");
  g_assert_true (json_object_has_member (conference, "createRequest"));
  JsonObject *status = json_object_new ();
  json_object_set_string_member (status, "statusCode", "success");
  json_object_set_object_member (json_object_get_object_member (conference, "createRequest"), "status", status);
  g_assert_nonnull (handed_over);
  g_ptr_array_add (current->unsynced, synced_copy (handed_over, uid, link));
  g_clear_object (&handed_over);
  g_hash_table_insert (self->events, g_strdup (json_object_get_string_member (event, "id")), json_node_copy (reply));
  if (self->edit_id)
    google_edit_elsewhere (self);
  return json_to_string (reply, FALSE);
}
/* The calendar's stored series @uid, as Google's CalDAV feed shows it once
 * its rule is @rule: Google raises its SEQUENCE. */
static ECalComponent *
synced_rule (const char *uid, const char *rule)
{
  g_autofree char *key = g_strdup_printf ("%s|", uid);
  ECalComponent *stored = g_hash_table_lookup (current->backend->parent.events, key);
  g_assert_nonnull (stored);
  ECalComponent *copy = e_cal_component_clone (stored);
  ICalComponent *ical = e_cal_component_get_icalcomponent (copy);
  ICalProperty *old = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
  g_assert_nonnull (old);
  i_cal_component_remove_property (ical, old);
  g_object_unref (old);
  ICalProperty *property = i_cal_property_new_from_string (rule);
  g_assert_nonnull (property);
  i_cal_component_take_property (ical, property);
  e_cal_component_set_sequence (copy, e_cal_component_get_sequence (copy) + 1);
  return copy;
}
/* The calendar's stored series @uid, as Google's CalDAV feed shows it once
 * its location is @location (#79). */
static ECalComponent *
synced_location (const char *uid, const char *location)
{
  g_autofree char *key = g_strdup_printf ("%s|", uid);
  ECalComponent *stored = g_hash_table_lookup (current->backend->parent.events, key);
  g_assert_nonnull (stored);
  ECalComponent *copy = e_cal_component_clone (stored);
  i_cal_component_set_location (e_cal_component_get_icalcomponent (copy), location);
  e_cal_component_set_sequence (copy, e_cal_component_get_sequence (copy) + 1);
  return copy;
}
/* The calendar's stored series @uid, as Google's CalDAV feed shows it once
 * its meeting at @occurrence is cancelled. */
static ECalComponent *
synced_exception (const char *uid, const char *occurrence)
{
  g_autofree char *key = g_strdup_printf ("%s|", uid);
  ECalComponent *stored = g_hash_table_lookup (current->backend->parent.events, key);
  g_assert_nonnull (stored);
  ECalComponent *copy = e_cal_component_clone (stored);
  ICalTime *at = i_cal_time_new_from_string (occurrence);
  i_cal_component_take_property (e_cal_component_get_icalcomponent (copy), i_cal_property_new_exdate (at));
  g_object_unref (at);
  return copy;
}
/* The meetings the rule of Google's series @event holds, in UTC. */
static char *
google_rule_meetings (JsonObject *event)
{
  JsonObject *start = json_object_get_object_member (event, "start");
  g_autoptr (GTimeZone) zone = g_time_zone_new_identifier (json_object_get_string_member_with_default (start, "timeZone", "UTC"));
  g_autoptr (GDateTime) at = g_date_time_new_from_iso8601 (json_object_get_string_member (start, "dateTime"), zone);
  g_assert_nonnull (at);
  g_autoptr (GDateTime) utc = g_date_time_to_utc (at);
  g_autofree char *first = g_date_time_format (utc, "%Y%m%dT%H%M%SZ");
  g_autoptr (GString) ics = g_string_new (NULL);
  g_string_append_printf (ics, "BEGIN:VEVENT\r\nUID:rule@google.com\r\nDTSTART:%s\r\n", first);
  JsonArray *rules = json_object_has_member (event, "recurrence") ? json_object_get_array_member (event, "recurrence") : NULL;
  for (guint i = 0; rules && i < json_array_get_length (rules); i++)
    g_string_append_printf (ics, "%s\r\n", json_array_get_string_element (rules, i));
  g_string_append (ics, "END:VEVENT\r\n");
  ICalComponent *component = i_cal_component_new_from_string (ics->str);
  g_assert_nonnull (component);
  char *meetings = series_backend_meetings (component);
  g_object_unref (component);
  return meetings;
}
/* Whether Google's series @event holds the occurrence @id at @occurrence:
 * by its rule, or as a modified occurrence. */
static gboolean
google_holds (GoogleStub *self, JsonObject *event, const char *id, const char *occurrence)
{
  if (g_hash_table_contains (self->exceptions, id))
    return TRUE;
  g_autofree char *meetings = google_rule_meetings (event);
  g_auto (GStrv) all = g_strsplit (meetings, " ", -1);
  return g_strv_contains ((const char *const *) all, occurrence);
}
/* Google's occurrence of @series at @occurrence, as Google names it. */
static char *
google_occurrence_id (GoogleStub *self, const char *series, const char *occurrence)
{
  return g_strdup_printf ("%s_%s%s", series, occurrence, self->occurrence_suffix ? self->occurrence_suffix : "");
}
/* The occurrence @id of the series @stored at @occurrence, as Google lists
 * it: the series' own fields, without its rule, and those changed for it
 * alone (#76). */
static JsonNode *
google_instance (GoogleStub *self, JsonNode *stored, const char *id, const char *series, const char *occurrence)
{
  JsonObject *event = json_node_get_object (stored);
  /* A copy of the series (json_node_copy would share its object). */
  g_autofree char *text = json_to_string (stored, FALSE);
  JsonNode *instance = json_from_string (text, NULL);
  g_assert_nonnull (instance);
  JsonObject *object = json_node_get_object (instance);
  json_object_remove_member (object, "recurrence");
  json_object_set_string_member (object, "id", id);
  json_object_set_string_member (object, "recurringEventId", series);
  JsonObject *original = json_object_new ();
  g_autoptr (GDateTime) start = g_date_time_new_from_iso8601 (occurrence, NULL);
  g_assert_nonnull (start);
  g_autofree char *stamp = g_date_time_format_iso8601 (start);
  json_object_set_string_member (original, "dateTime", stamp);
  json_object_set_object_member (object, "originalStartTime", original);
  JsonNode *changes = g_hash_table_lookup (self->amended, id);
  g_autoptr (GList) changed = changes ? json_object_get_members (json_node_get_object (changes)) : NULL;
  for (GList *member = changed; member; member = member->next)
    json_object_set_member (object, member->data, json_node_copy (json_object_get_member (json_node_get_object (changes), member->data)));
  /* Its own entity tag: the series' one, quoted, with the occurrence. */
  const char *series_etag = json_object_get_string_member (event, "etag");
  g_autofree char *etag = g_strdup_printf ("\"%.*s-%s%s\"", (int) strlen (series_etag) - 2, series_etag + 1, occurrence, changes ? "-changed" : "");
  json_object_set_string_member (object, "etag", etag);
  if (g_hash_table_contains (self->cancelled, id))
    json_object_set_string_member (object, "status", "cancelled");
  return instance;
}
/* The UTC time @text, unescaped, as "YYYYMMDDTHHMMSSZ". */
static char *
google_utc (const char *text, gsize length)
{
  g_autofree char *escaped = g_strndup (text, length);
  g_autofree char *start = g_uri_unescape_string (escaped, NULL);
  g_autoptr (GDateTime) at = start ? g_date_time_new_from_iso8601 (start, NULL) : NULL;
  g_assert_nonnull (at);
  g_autoptr (GDateTime) utc = g_date_time_to_utc (at);
  return g_date_time_format (utc, "%Y%m%dT%H%M%SZ");
}
/* GET of the series @series' occurrences from @min to before @max, deleted
 * ones too: "instances?timeMin=…&timeMax=…&showDeleted=true" (#76). */
static guint
google_window (GoogleStub *self, const char *series, JsonNode *stored, const char *min, const char *max, char **reply)
{
  self->window_reads++;
  g_autofree char *meetings = google_rule_meetings (json_node_get_object (stored));
  g_autoptr (GPtrArray) starts = g_ptr_array_new_with_free_func (g_free);
  g_auto (GStrv) rule = g_strsplit (meetings, " ", -1);
  for (guint i = 0; rule[i]; i++)
    if (*rule[i]) g_ptr_array_add (starts, g_strdup (rule[i]));
  /* Cancelled and modified ones, whatever the rule says now. */
  GHashTable *held[] = { self->cancelled, self->exceptions };
  g_autofree char *prefix = g_strconcat (series, "_", NULL);
  for (guint h = 0; h < G_N_ELEMENTS (held); h++)
    {
      GHashTableIter iter;
      gpointer key;
      g_hash_table_iter_init (&iter, held[h]);
      while (g_hash_table_iter_next (&iter, &key, NULL))
        if (g_str_has_prefix (key, prefix) && strlen (key) >= strlen (prefix) + 16)
          {
            g_autofree char *at = g_strndup ((const char *) key + strlen (prefix), 16);
            if (!g_ptr_array_find_with_equal_func (starts, at, g_str_equal, NULL))
              g_ptr_array_add (starts, g_steal_pointer (&at));
          }
    }
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "items");
  json_builder_begin_array (builder);
  for (guint i = 0; i < starts->len; i++)
    {
      const char *at = g_ptr_array_index (starts, i);
      if (strcmp (at, min) < 0 || strcmp (at, max) >= 0)
        continue;
      g_autofree char *id = google_occurrence_id (self, series, at);
      json_builder_add_value (builder, google_instance (self, stored, id, series, at));
    }
  json_builder_end_array (builder);
  json_builder_end_object (builder);
  g_autoptr (JsonNode) root = json_builder_get_root (builder);
  *reply = json_to_string (root, FALSE);
  return 200;
}
/* GET of the series @series' occurrences first starting at a time, deleted
 * ones too: "instances?originalStart=…&showDeleted=true" (#69), or within a
 * window (#76). */
static guint
google_instances (GoogleStub *self, GoogleCall *call, const char *series, const char *query, char **reply)
{
  gpointer stored = NULL;
  const char *prefix = "?originalStart=", *suffix = "&showDeleted=true";
  const char *window = "?timeMin=", *until = "&timeMax=";
  if (g_str_equal (call->method, "GET") && g_str_has_prefix (query, window) && g_str_has_suffix (query, suffix) && strstr (query, until))
    {
      if (!g_hash_table_lookup_extended (self->events, series, NULL, &stored))
        return 404;
      if (!stored)
        return 410;
      const char *min = query + strlen (window), *max = strstr (query, until) + strlen (until);
      g_autofree char *from = google_utc (min, strstr (query, until) - min);
      g_autofree char *to = google_utc (max, strlen (max) - strlen (suffix));
      return google_window (self, series, stored, from, to, reply);
    }
  if (!g_str_equal (call->method, "GET") || !g_str_has_prefix (query, prefix) || !g_str_has_suffix (query, suffix))
    return 0;
  self->instance_reads++;
  if (!g_hash_table_lookup_extended (self->events, series, NULL, &stored))
    return 404;
  if (!stored)
    return 410;
  g_autofree char *escaped = g_strndup (query + strlen (prefix), strlen (query) - strlen (prefix) - strlen (suffix));
  g_autofree char *start = g_uri_unescape_string (escaped, NULL);
  g_autoptr (GDateTime) at = start ? g_date_time_new_from_iso8601 (start, NULL) : NULL;
  g_assert_nonnull (at);
  g_autoptr (GDateTime) utc = g_date_time_to_utc (at);
  g_autofree char *occurrence = g_date_time_format (utc, "%Y%m%dT%H%M%SZ");
  g_autofree char *id = google_occurrence_id (self, series, occurrence);
  g_autoptr (JsonBuilder) builder = json_builder_new ();
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "items");
  json_builder_begin_array (builder);
  if (g_hash_table_contains (self->cancelled, id) || google_holds (self, json_node_get_object (stored), id, occurrence))
    json_builder_add_value (builder, google_instance (self, stored, id, series, occurrence));
  json_builder_end_array (builder);
  json_builder_end_object (builder);
  g_autoptr (JsonNode) root = json_builder_get_root (builder);
  *reply = json_to_string (root, FALSE);
  return 200;
}
/* After a PATCH of its rule, Google drops the modified occurrences of
 * @series it no longer holds, and the calendar's copies of them with the
 * next sync. */
static void
google_drop_exceptions (GoogleStub *self, JsonObject *event, const char *series)
{
  g_autofree char *meetings = google_rule_meetings (event);
  g_auto (GStrv) all = g_strsplit (meetings, " ", -1);
  g_autofree char *prefix = g_strconcat (series, "_", NULL);
  GHashTableIter iter;
  gpointer id;
  g_hash_table_iter_init (&iter, self->exceptions);
  while (g_hash_table_iter_next (&iter, &id, NULL))
    {
      if (!g_str_has_prefix (id, prefix))
        continue;
      g_autofree char *occurrence = g_strndup ((const char *) id + strlen (prefix), 16);
      if (g_strv_contains ((const char *const *) all, occurrence))
        continue;
      g_ptr_array_add (current->unsynced_dropped, g_strdup_printf ("%s|%s", json_object_get_string_member (event, "iCalUID"), occurrence));
      g_hash_table_iter_remove (&iter);
    }
}
/* GET or DELETE of the occurrence @occurrence of the series @series, as
 * Google names it: "<series ID>_<occurrence>". */
static guint
google_occurrence (GoogleStub *self, GoogleCall *call, const char *id, const char *series, const char *occurrence, const char *query, char **reply)
{
  gpointer stored = NULL;
  if (!g_hash_table_lookup_extended (self->events, series, NULL, &stored))
    return 404;
  if (!stored)
    return 410;
  JsonObject *event = json_node_get_object (stored);
  /* An occurrence the series does not hold, and never cancelled, is none. */
  if (!g_hash_table_contains (self->cancelled, id) && !google_holds (self, event, id, occurrence))
    return 404;
  g_autoptr (JsonNode) instance = google_instance (self, stored, id, series, occurrence);
  const char *etag = json_object_get_string_member (json_node_get_object (instance), "etag");
  if (g_str_equal (call->method, "GET") && !*query)
    {
      *reply = json_to_string (instance, FALSE);
      return 200;
    }
  if (g_hash_table_contains (self->cancelled, id))
    return 410;
  if (g_strcmp0 (call->if_match, etag))
    return 412;
  if (g_str_equal (call->method, "PATCH") && g_str_equal (query, "?sendUpdates=all") && call->body && JSON_NODE_HOLDS_OBJECT (call->body))
    {
      /* #76: the occurrence changed alone, which tells its guests: Google
       * holds it as modified, and the calendar syncs it as its own record,
       * what the adapter was handed, with Google's organizer and room. */
      self->amends++;
      JsonNode *changes = g_hash_table_lookup (self->amended, id);
      if (!changes)
        {
          changes = json_node_init_object (json_node_alloc (), json_object_new ());
          g_hash_table_insert (self->amended, g_strdup (id), changes);
        }
      JsonObject *body = json_node_get_object (call->body);
      g_autoptr (GList) members = json_object_get_members (body);
      for (GList *member = members; member; member = member->next)
        json_object_set_member (json_node_get_object (changes), member->data, json_node_copy (json_object_get_member (body, member->data)));
      g_hash_table_add (self->exceptions, g_strdup (id));
      g_assert_nonnull (handed_amendment);
      g_ptr_array_add (current->unsynced, synced_copy (handed_amendment, json_object_get_string_member (event, "iCalUID"),
                                                       json_object_get_string_member (event, "hangoutLink")));
      g_clear_object (&handed_amendment);
      g_autoptr (JsonNode) after = google_instance (self, stored, id, series, occurrence);
      *reply = json_to_string (after, FALSE);
      return 200;
    }
  if (g_str_equal (call->method, "DELETE") && g_str_equal (query, "?sendUpdates=all") && !call->body)
    {
      self->cancels++;
      g_hash_table_add (self->cancelled, g_strdup (id));
      g_hash_table_remove (self->exceptions, id);
      g_ptr_array_add (current->unsynced, synced_exception (json_object_get_string_member (event, "iCalUID"), occurrence));
      /* A modified occurrence's own record goes with the next sync. */
      g_ptr_array_add (current->unsynced_dropped, g_strdup_printf ("%s|%s", json_object_get_string_member (event, "iCalUID"), occurrence));
      *reply = g_strdup ("");
      return 204;
    }
  return 0;
}
/* GET, PATCH or DELETE of the event @id, which must be Google's. A change
 * needs the event's current etag, as If-Match. */
static guint
google_event (GoogleStub *self, GoogleCall *call, const char *id, const char *query, char **reply)
{
  gpointer stored = NULL;
  if (g_str_has_suffix (id, "/instances"))
    {
      g_autofree char *series = g_strndup (id, strlen (id) - strlen ("/instances"));
      return google_instances (self, call, series, query, reply);
    }
  const char *separator = strchr (id, '_');
  if (separator)
    {
      g_autofree char *series = g_strndup (id, separator - id);
      g_autofree char *occurrence = g_strdup (separator + 1);
      /* Under any other name than Google's own, there is none. */
      const char *suffix = self->occurrence_suffix ? self->occurrence_suffix : "";
      if (strlen (occurrence) != 16 + strlen (suffix) || !g_str_has_suffix (occurrence, suffix))
        return 404;
      occurrence[16] = 0;
      return google_occurrence (self, call, id, series, occurrence, query, reply);
    }
  if (!g_hash_table_lookup_extended (self->events, id, NULL, &stored))
    return 404;
  if (!stored)
    return 410;
  JsonObject *event = json_node_get_object (stored);
  if (g_str_equal (call->method, "GET") && !*query)
    {
      *reply = json_to_string (stored, FALSE);
      return 200;
    }
  if (g_strcmp0 (call->if_match, json_object_get_string_member (event, "etag")))
    return 412;
  if (g_str_equal (call->method, "PATCH") && g_str_equal (query, "?conferenceDataVersion=1&sendUpdates=all") &&
      call->body && JSON_NODE_HOLDS_OBJECT (call->body))
    {
      JsonObject *patch = json_node_get_object (call->body);
      g_autoptr (GList) members = json_object_get_members (patch);
      for (GList *member = members; member; member = member->next)
        json_object_set_member (event, member->data, json_node_copy (json_object_get_member (patch, member->data)));
      g_autofree char *etag = g_strdup_printf ("\"31811617847120%02u\"", ++self->etags);
      json_object_set_string_member (event, "etag", etag);
      self->patches++;
      if (json_object_has_member (patch, "recurrence"))
        g_ptr_array_add (current->unsynced, synced_rule (json_object_get_string_member (event, "iCalUID"),
                                                         json_array_get_string_element (json_object_get_array_member (patch, "recurrence"), 0)));
      else if (json_object_has_member (patch, "location"))
        g_ptr_array_add (current->unsynced, synced_location (json_object_get_string_member (event, "iCalUID"),
                                                             json_object_get_string_member (patch, "location")));
      if (json_object_has_member (patch, "recurrence") && self->drop_exceptions)
        google_drop_exceptions (self, event, id);
      *reply = json_to_string (stored, FALSE);
      return 200;
    }
  if (g_str_equal (call->method, "DELETE") && g_str_equal (query, "?sendUpdates=all") && !call->body)
    {
      self->deletes++;
      g_ptr_array_add (current->unsynced_removals, g_strdup (json_object_get_string_member (event, "iCalUID")));
      g_hash_table_replace (self->events, g_strdup (id), NULL);
      *reply = g_strdup ("");
      return 204;
    }
  return 0;
}
static void
google_send (GcalConferenceHttp *http, GcalConferenceHttpRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GoogleStub *self = (GoogleStub *) http;
  g_autoptr (GTask) task = g_task_new (http, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_http_send_async);
  const char *method = gcal_conference_http_request_get_method (request);
  const char *uri = gcal_conference_http_request_get_uri (request);
  GBytes *body = gcal_conference_http_request_get_body (request);
  char *reply = NULL;
  guint status = 200;
  if (g_str_equal (method, "GET") && g_str_equal (uri, "https://www.googleapis.com/oauth2/v2/userinfo"))
    {
      self->identity_reads++;
      reply = g_strdup ("{\"id\":\"111111\",\"email\":\"" OWNER "\"}");
    }
  else if (g_str_has_prefix (uri, CALENDAR_API "/"))
    {
      GoogleCall *call = g_new0 (GoogleCall, 1);
      call->method = g_strdup (method);
      call->path = g_strdup (uri + strlen (CALENDAR_API));
      if (body && g_bytes_get_size (body))
        {
          g_autoptr (JsonParser) parser = json_parser_new ();
          gsize length;
          const char *text = g_bytes_get_data (body, &length);
          g_assert_true (json_parser_load_from_data (parser, text, length, NULL));
          call->body = json_node_copy (json_parser_get_root (parser));
        }
      call->if_match = g_strdup (gcal_conference_http_request_get_if_match (request));
      g_ptr_array_add (self->calls, call);
      g_autofree char *line = g_strdup_printf ("%s %s", method, call->path);
      if (g_str_equal (line, OWNER_CHECK))
        reply = g_strdup ("{\"id\":\"" OWNER "\",\"accessRole\":\"owner\"}");
      else if (g_str_equal (line, INSERT) && self->insert_status)
        {
          status = self->insert_status;
          self->insert_status = 0;
          reply = g_strdup_printf ("{\"error\":{\"code\":%u}}", status);
        }
      else if (g_str_equal (line, INSERT) && call->body && JSON_NODE_HOLDS_OBJECT (call->body))
        reply = google_insert (self, call->body);
      else if (g_str_has_prefix (call->path, EVENT))
        {
          const char *id = call->path + strlen (EVENT);
          const char *query = strchr (id, '?');
          g_autofree char *name = g_strndup (id, query ? (gsize) (query - id) : strlen (id));
          status = google_event (self, call, name, query ? query : "", &reply);
          if (!status)
            {
              g_clear_pointer (&reply, g_free);
              status = 200;
            }
          else if (status != 200 && status != 204)
            reply = g_strdup_printf ("{\"error\":{\"code\":%u}}", status);
          else if ((self->lose_reply && !g_str_equal (method, "GET")) || !g_strcmp0 (self->lose_reply_to, method))
            {
              self->lose_reply = FALSE;
              self->lose_reply_to = NULL;
              g_free (reply);
              status = 503;
              reply = g_strdup ("{\"error\":{\"code\":503}}");
            }
        }
    }
  if (!reply)
    {
      self->unexpected++;
      status = 404;
      reply = g_strdup ("{\"error\":{\"code\":404,\"message\":\"Not Found\"}}");
    }
  gsize length = strlen (reply);
  g_autoptr (GBytes) bytes = g_bytes_new_take (reply, length);
  g_task_return_pointer (task, gcal_conference_http_response_new (status, NULL, bytes), (GDestroyNotify) gcal_conference_http_response_free);
}
static void
node_unref (gpointer node)
{
  if (node)
    json_node_unref (node);
}
static void
google_stub_finalize (GObject *object)
{
  g_ptr_array_unref (((GoogleStub *) object)->calls);
  g_hash_table_unref (((GoogleStub *) object)->events);
  g_hash_table_unref (((GoogleStub *) object)->cancelled);
  g_hash_table_unref (((GoogleStub *) object)->exceptions);
  g_hash_table_unref (((GoogleStub *) object)->amended);
  G_OBJECT_CLASS (google_stub_parent_class)->finalize (object);
}
static void
google_stub_class_init (GoogleStubClass *klass)
{
  klass->send_async = google_send;
  G_OBJECT_CLASS (klass)->finalize = google_stub_finalize;
}
static void
google_stub_init (GoogleStub *self)
{
  self->calls = g_ptr_array_new_with_free_func (google_call_free);
  self->events = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, node_unref);
  self->cancelled = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->exceptions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->amended = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, node_unref);
}

/* GNOME Online Accounts on the private session bus: one Google account. */
static void
goa_method (GDBusConnection *bus, const char *sender, const char *path, const char *interface, const char *name,
            GVariant *args, GDBusMethodInvocation *invocation, gpointer data)
{
  if (g_str_equal (name, "GetAccessToken"))
    {
      g_dbus_method_invocation_return_value (invocation, g_variant_new ("(si)", "fixture-token", 3600));
      return;
    }
  g_assert_cmpstr (name, ==, "GetManagedObjects");
  GVariantBuilder objects, interfaces, properties, empty;
  g_variant_builder_init (&objects, G_VARIANT_TYPE ("a{oa{sa{sv}}}"));
  g_variant_builder_init (&interfaces, G_VARIANT_TYPE ("a{sa{sv}}"));
  g_variant_builder_init (&properties, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&properties, "{sv}", "Id", g_variant_new_string ("123"));
  g_variant_builder_add (&properties, "{sv}", "ProviderType", g_variant_new_string ("google"));
  g_variant_builder_add (&properties, "{sv}", "CalendarDisabled", g_variant_new_boolean (FALSE));
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.Account", g_variant_builder_end (&properties));
  g_variant_builder_init (&empty, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.OAuth2Based", g_variant_builder_end (&empty));
  g_variant_builder_init (&empty, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&interfaces, "{s@a{sv}}", "org.gnome.OnlineAccounts.Calendar", g_variant_builder_end (&empty));
  g_variant_builder_add (&objects, "{o@a{sa{sv}}}", "/org/gnome/OnlineAccounts/Accounts/123", g_variant_builder_end (&interfaces));
  g_dbus_method_invocation_return_value (invocation, g_variant_new ("(@a{oa{sa{sv}}})", g_variant_builder_end (&objects)));
}

/*
 * The application around the dialog.
 */

GcalManager *__wrap_gcal_context_get_manager (GcalContext *context);
GcalManager *
__wrap_gcal_context_get_manager (GcalContext *context)
{
  return current->calendar_manager;
}
GcalConferenceManager *__wrap_gcal_context_get_conference_manager (GcalContext *context);
GcalConferenceManager *
__wrap_gcal_context_get_conference_manager (GcalContext *context)
{
  return current->manager;
}
void __wrap_gcal_manager_set_default_calendar (GcalManager *manager, GcalCalendar *calendar);
void
__wrap_gcal_manager_set_default_calendar (GcalManager *manager, GcalCalendar *calendar)
{
}
GcalCalendar *__wrap_gcal_manager_get_default_calendar (GcalManager *manager);
GcalCalendar *
__wrap_gcal_manager_get_default_calendar (GcalManager *manager)
{
  return current->calendar;
}
GList *__wrap_gcal_manager_get_calendars (GcalManager *manager);
GList *
__wrap_gcal_manager_get_calendars (GcalManager *manager)
{
  return g_list_append (g_list_prepend (NULL, current->calendar), current->other);
}
GcalTimeline *__wrap_gcal_manager_get_timeline (GcalManager *manager);
GcalTimeline *
__wrap_gcal_manager_get_timeline (GcalManager *manager)
{
  if (!current->timeline)
    current->timeline = gcal_timeline_new_augmented (2.0);
  return current->timeline;
}
gboolean __wrap_gcal_calendar_is_read_only (GcalCalendar *calendar);
gboolean
__wrap_gcal_calendar_is_read_only (GcalCalendar *calendar)
{
  ECalClient *client = gcal_calendar_get_client (calendar);
  return !client || e_client_is_readonly (E_CLIENT (client));
}
void __wrap_gcal_window_show_toast (GtkWindow *window, const gchar *message);
void
__wrap_gcal_window_show_toast (GtkWindow *window, const gchar *message)
{
  g_test_message ("toast: %s", message);
  current->toasts++;
}
GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *__wrap_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info, const char *name, const char *path, const char *interface, GCancellable *cancel, GError **error)
{
  if (g_strcmp0 (name, "org.freedesktop.portal.Desktop") == 0)
    flags |= G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START;
  return __real_g_dbus_proxy_new_for_bus_sync (bus, flags, info, name, path, interface, cancel, error);
}
static guint pending_proxy_requests;
typedef struct
{
  GAsyncReadyCallback callback;
  gpointer data;
} ProxyRequest;
static void
on_test_proxy_ready (GObject *source, GAsyncResult *result, gpointer data)
{
  ProxyRequest *request = data;
  request->callback (source, result, request->data);
  pending_proxy_requests--;
  g_free (request);
}
void __real_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void __wrap_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_proxy_new_for_bus (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info, const char *name, const char *path, const char *interface, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  /* Isolate the clock's optional logind proxy from the host system bus. */
  if (bus == G_BUS_TYPE_SYSTEM)
    {
      ProxyRequest *request = g_new0 (ProxyRequest, 1);
      request->callback = callback;
      request->data = data;
      pending_proxy_requests++;
      __real_g_dbus_proxy_new_for_bus (G_BUS_TYPE_SESSION, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START, info, name, path, interface, cancel, on_test_proxy_ready, request);
      return;
    }
  __real_g_dbus_proxy_new_for_bus (bus, flags, info, name, path, interface, cancel, callback, data);
}

/* The calendar is online and connected. A refresh brings in what Google
 * holds and the calendar has not synced yet. */
gboolean __wrap_e_client_is_online (EClient *client);
gboolean
__wrap_e_client_is_online (EClient *client)
{
  return TRUE;
}
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source);
ESourceConnectionStatus
__wrap_e_source_get_connection_status (ESource *source)
{
  return E_SOURCE_CONNECTION_STATUS_CONNECTED;
}
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
void
__wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  current->refreshes++;
  for (guint i = 0; i < current->unsynced->len; i++)
    {
      ECalComponent *component = g_ptr_array_index (current->unsynced, i);
      g_hash_table_replace (events (current), series_backend_key_for (component), g_object_ref (component));
    }
  g_ptr_array_set_size (current->unsynced, 0);
  for (guint i = 0; i < current->unsynced_removals->len; i++)
    {
      const char *uid = g_ptr_array_index (current->unsynced_removals, i);
      GHashTableIter iter;
      gpointer value;
      g_hash_table_iter_init (&iter, events (current));
      while (g_hash_table_iter_next (&iter, NULL, &value))
        if (g_strcmp0 (e_cal_component_get_uid (value), uid) == 0)
          g_hash_table_iter_remove (&iter);
    }
  g_ptr_array_set_size (current->unsynced_removals, 0);
  for (guint i = 0; i < current->unsynced_dropped->len; i++)
    g_hash_table_remove (events (current), g_ptr_array_index (current->unsynced_dropped, i));
  g_ptr_array_set_size (current->unsynced_dropped, 0);
  g_autoptr (GTask) task = g_task_new (client, cancel, callback, data);
  g_task_return_boolean (task, TRUE);
}
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error);
gboolean
__wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

/* The real adapter does the work; this only notes what it is handed. */
void __real_gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *,
  ESource *, ECalComponent *, ECalComponent *, const GcalConferenceResource *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void __wrap_gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *,
  ESource *, ECalComponent *, ECalComponent *, const GcalConferenceResource *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *service, GcalConferenceConnection *connection,
  const char *account, ESource *source, ECalComponent *desired, ECalComponent *before, const GcalConferenceResource *previous,
  const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  /* An insert asks for a room; an update keeps the event's own. */
  g_assert_true (!before == !previous);
  g_assert_cmpstr (account, ==, "goa:123");
  current->saves++;
  g_clear_object (&handed_over);
  handed_over = e_cal_component_clone (desired);
  __real_gcal_conference_calendar_service_save_async (service, connection, account, source, desired, before, previous, uuid, cancel, callback, data);
}
void __real_gcal_conference_calendar_service_update_occurrence_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *,
  ESource *, const GcalConferenceResource *, const char *, ECalComponent *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void __wrap_gcal_conference_calendar_service_update_occurrence_async (GcalConferenceCalendarService *, GcalConferenceConnection *, const char *,
  ESource *, const GcalConferenceResource *, const char *, ECalComponent *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gcal_conference_calendar_service_update_occurrence_async (GcalConferenceCalendarService *service, GcalConferenceConnection *connection,
  const char *account, ESource *source, const GcalConferenceResource *series, const char *occurrence, ECalComponent *desired,
  const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  /* #76: what Google is asked to hold for the occurrence. */
  g_assert_cmpstr (account, ==, "goa:123");
  g_clear_object (&handed_amendment);
  handed_amendment = E_IS_CAL_COMPONENT (desired) ? e_cal_component_clone (desired) : NULL;
  __real_gcal_conference_calendar_service_update_occurrence_async (service, connection, account, source, series, occurrence, desired, uuid, cancel, callback, data);
}
gboolean __real_gcal_conference_calendar_service_update_occurrence_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
gboolean __wrap_gcal_conference_calendar_service_update_occurrence_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
gboolean
__wrap_gcal_conference_calendar_service_update_occurrence_finish (GcalConferenceCalendarService *service, GAsyncResult *result, GError **error)
{
  g_autoptr (GError) local = NULL;
  gboolean amended = __real_gcal_conference_calendar_service_update_occurrence_finish (service, result, &local);
  if (!amended)
    {
      /* The adapter's own reason, for the log of a failure (#76). */
      g_test_message ("Meet adapter refused the occurrence: %s", local ? local->message : "(no error)");
      if (handed_amendment)
        {
          g_autofree char *ics = e_cal_component_get_as_string (handed_amendment);
          g_test_message ("it was handed: %s", ics);
        }
      g_propagate_error (error, g_steal_pointer (&local));
    }
  return amended;
}
GcalConferenceCalendarReceipt *__real_gcal_conference_calendar_service_save_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
GcalConferenceCalendarReceipt *__wrap_gcal_conference_calendar_service_save_finish (GcalConferenceCalendarService *, GAsyncResult *, GError **);
GcalConferenceCalendarReceipt *
__wrap_gcal_conference_calendar_service_save_finish (GcalConferenceCalendarService *service, GAsyncResult *result, GError **error)
{
  g_autoptr (GError) local = NULL;
  GcalConferenceCalendarReceipt *receipt = __real_gcal_conference_calendar_service_save_finish (service, result, &local);
  if (!receipt)
    {
      /* The adapter's own reason, for the log of a failure. */
      g_test_message ("Meet adapter refused: %s", local ? local->message : "(no error)");
      g_free (adapter_refusal);
      adapter_refusal = g_strdup (local ? local->message : "");
      if (handed_over)
        {
          g_autofree char *ics = e_cal_component_get_as_string (handed_over);
          g_test_message ("it was handed: %s", ics);
        }
      g_propagate_error (error, g_steal_pointer (&local));
    }
  else
    g_clear_object (&handed_over);
  return receipt;
}

static GcalAskRecurrenceCallback recurrence_callback;
static gpointer recurrence_data;
static GcalEvent *recurrence_event;
void __wrap_gcal_util_ask_recurrence_modification_type (GtkWidget *, GcalEvent *, gboolean, GcalAskRecurrenceCallback, gpointer);
void
__wrap_gcal_util_ask_recurrence_modification_type (GtkWidget *parent, GcalEvent *event, gboolean deleting, GcalAskRecurrenceCallback callback, gpointer data)
{
  g_assert_null (recurrence_callback);
  recurrence_callback = callback;
  recurrence_data = data;
  recurrence_event = event;
}

/*
 * Driving it.
 */

/* Let the chain run, answering what the user and EDS would: the calendar's
 * email address (the organizer), and empty range queries. Every calendar
 * write must go through the write backend, never straight to the client. */
static void
serve (void)
{
  if (gcal_test_calendar_transport.identity_task)
    gcal_test_calendar_complete_identity (OWNER);
  if (gcal_test_calendar_transport.query_task)
    gcal_test_calendar_complete_query (NULL);
  g_assert_null (gcal_test_calendar_transport.create_task);
  g_assert_null (gcal_test_calendar_transport.update_task);
  g_assert_null (gcal_test_calendar_transport.remove_task);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_main_context_iteration (NULL, FALSE);
}
#define RUN_UNTIL(condition)                                                     \
  G_STMT_START                                                                   \
  {                                                                              \
    gint64 deadline_ = g_get_monotonic_time () + 30 * G_TIME_SPAN_SECOND;       \
    while (!(condition))                                                         \
      {                                                                          \
        g_assert_cmpint (g_get_monotonic_time (), <, deadline_);                 \
        serve ();                                                                \
        g_usleep (200);                                                          \
      }                                                                          \
    for (guint settle_ = 0; settle_ < 50; settle_++)                             \
      serve ();                                                                  \
  }                                                                              \
  G_STMT_END

static void
answer_recurrence (GcalRecurrenceModType mod)
{
  RUN_UNTIL (recurrence_callback != NULL);
  GcalAskRecurrenceCallback callback = recurrence_callback;
  recurrence_callback = NULL;
  callback (recurrence_event, mod, recurrence_data);
}

static void
on_closed (AdwDialog *dialog, Fixture *f)
{
  f->closed = TRUE;
}
static GPtrArray *journaled_operations (Fixture *f);
static char *calendar_calls (Fixture *f, guint from);
static char *calendar_writes (Fixture *f, guint from);
/* What the chain did so far, for a failure's log. */
static void
describe (Fixture *f)
{
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  for (guint i = 0; i < journal->len; i++)
    {
      GcalConferenceOperation *op = g_ptr_array_index (journal, i);
      g_test_message ("operation %u: state %d reason %d refusal %d split %d action %u future %d source %d removing %d",
                      i, op->state, op->reason, op->refusal, op->split_series, op->split_action_index,
                      op->split_future_committed, op->split_source_committed, op->removing);
    }
  g_autofree char *rest = calendar_calls (f, 0);
  g_autofree char *eds = calendar_writes (f, 0);
  g_test_message ("Google [%s]; calendar [%s]; unexpected %u, refused %u, refreshes %u",
                  rest, eds, f->google->unexpected, f->backend->parent.refused, f->refreshes);
}
static void
on_banner_revealed (AdwBanner *banner, GParamSpec *pspec, Fixture *f)
{
  if (adw_banner_get_revealed (banner))
    {
      g_test_message ("banner: %s", adw_banner_get_title (banner));
      g_free (f->banner);
      f->banner = g_strdup (adw_banner_get_title (banner));
      describe (f);
      f->banner_reveals++;
    }
}
static void
on_removal_finished (GcalEventRemoval *removal, gboolean success, GError *error, Fixture *f)
{
  g_assert_no_error (error);
  g_assert_true (success);
  f->removal_finished = TRUE;
}
/* As the window does once its Undo toast is dismissed. */
static void
on_remove_event (GcalEventEditorDialog *dialog, GcalEvent *event, gint mod, Fixture *f)
{
  g_assert_null (f->removal);
  f->removal = gcal_event_removal_new (f->calendar_manager, f->manager, event, mod);
  g_signal_connect (f->removal, "finished", G_CALLBACK (on_removal_finished), f);
  g_assert_true (gcal_event_removal_commit (f->removal));
}
static GcalEventEditorDialog *
open_editor (Fixture *f, GcalEvent *event, gboolean is_new)
{
  GcalEventEditorDialog *dialog = GCAL_EVENT_EDITOR_DIALOG (g_object_ref_sink (gcal_event_editor_dialog_new ()));
  f->closed = FALSE;
  g_signal_connect (dialog, "closed", G_CALLBACK (on_closed), f);
  g_signal_connect (dialog, "remove-event", G_CALLBACK (on_remove_event), f);
  GObject *banner = gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "save_banner");
  g_signal_connect (banner, "notify::revealed", G_CALLBACK (on_banner_revealed), f);
  gcal_event_editor_dialog_present_event (dialog, GTK_WIDGET (f->window), event, is_new);
  for (guint i = 0; i < 50; i++)
    serve ();
  return dialog;
}
static GtkWidget *
find_button_row (GtkWidget *widget)
{
  if (ADW_IS_BUTTON_ROW (widget))
    return widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child; child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *row = find_button_row (child);
      if (row)
        return row;
    }
  return NULL;
}

/* "METHOD /path" of every Calendar API call from @from on, ";"-separated. */
static char *
calendar_calls (Fixture *f, guint from)
{
  g_autoptr (GStrvBuilder) lines = g_strv_builder_new ();
  for (guint i = from; i < f->google->calls->len; i++)
    {
      GoogleCall *call = g_ptr_array_index (f->google->calls, i);
      g_autofree char *line = g_strdup_printf ("%s %s", call->method, call->path);
      g_strv_builder_add (lines, line);
    }
  g_auto (GStrv) all = g_strv_builder_end (lines);
  return g_strjoinv ("; ", all);
}
/* Every calendar write from @from on, ";"-separated. */
static char *
calendar_writes (Fixture *f, guint from)
{
  g_autoptr (GStrvBuilder) lines = g_strv_builder_new ();
  for (guint i = from; i < f->backend->writes->len; i++)
    g_strv_builder_add (lines, g_ptr_array_index (f->backend->writes, i));
  g_auto (GStrv) all = g_strv_builder_end (lines);
  return g_strjoinv ("; ", all);
}
static GPtrArray *
journaled_operations (Fixture *f)
{
  GPtrArray *operations = g_ptr_array_new_with_free_func (g_object_unref);
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload FROM operations ORDER BY rowid", -1, &stmt, NULL), ==, SQLITE_OK);
  while (sqlite3_step (stmt) == SQLITE_ROW)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT, (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
      g_assert_no_error (error);
      GcalConferenceOperation *operation = gcal_conference_operation_deserialize (value, &error);
      g_assert_no_error (error);
      g_ptr_array_add (operations, operation);
    }
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return operations;
}
static guint
ownership_rows (Fixture *f)
{
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT COUNT(*) FROM ownership", -1, &stmt, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  guint rows = (guint) sqlite3_column_int (stmt, 0);
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return rows;
}
/* Every operation so far is done: nothing pending, nothing that needs
 * attention, and the dialog never said "Not saved". */
static void
assert_settled (Fixture *f, guint operations)
{
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  g_assert_cmpuint (journal->len, ==, operations);
  for (guint i = 0; i < journal->len; i++)
    {
      GcalConferenceOperation *op = g_ptr_array_index (journal, i);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
    }
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_cmpuint (f->banner_reveals, ==, 0);
  g_assert_cmpuint (f->toasts, ==, 0);
  g_assert_cmpuint (f->google->unexpected, ==, 0);
  g_assert_cmpuint (f->backend->parent.refused, ==, 0);
  g_assert_null (handed_over);
  g_clear_object (&handed_amendment);
}
static GcalConferenceOperation *
operation_for (Fixture *f, const char *saved_uid)
{
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  for (guint i = 0; i < journal->len; i++)
    {
      GcalConferenceOperation *op = g_ptr_array_index (journal, i);
      if (g_strcmp0 (op->saved_event_uid, saved_uid) == 0)
        return g_object_ref (op);
    }
  g_assert_not_reached ();
}
/* The insert names the operation as its conference request and its event
 * ID, carries the guest and the series, and asks for a Meet room. */
static void
assert_insert (GoogleCall *call, GcalConferenceOperation *op, const char *rule)
{
  g_assert_cmpstr (call->method, ==, "POST");
  JsonObject *body = json_node_get_object (call->body);
  g_autofree char *id = g_strconcat ("gcal", op->uuid, NULL);
  char *write = id;
  for (char *read = id; *read; read++)
    if (*read != '-')
      *write++ = *read;
  *write = 0;
  g_assert_true (json_object_has_member (body, "id"));
  g_assert_cmpstr (json_object_get_string_member (body, "id"), ==, id);
  JsonObject *conference = json_object_get_object_member (body, "conferenceData");
  g_assert_nonnull (conference);
  JsonObject *request = json_object_get_object_member (conference, "createRequest");
  g_assert_nonnull (request);
  g_assert_cmpstr (json_object_get_string_member (request, "requestId"), ==, op->uuid);
  g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (request, "conferenceSolutionKey"), "type"), ==, "hangoutsMeet");
  g_assert_true (json_object_has_member (body, "attendees"));
  JsonArray *attendees = json_object_get_array_member (body, "attendees");
  g_assert_cmpuint (json_array_get_length (attendees), ==, 1);
  g_assert_cmpstr (json_object_get_string_member (json_array_get_object_element (attendees, 0), "email"), ==, GUEST);
  g_assert_true (json_object_has_member (body, "recurrence"));
  JsonArray *recurrence = json_object_get_array_member (body, "recurrence");
  g_assert_cmpuint (json_array_get_length (recurrence), ==, 1);
  g_assert_cmpstr (json_array_get_string_element (recurrence, 0), ==, rule);
}
static ECalComponent *
stored_master (Fixture *f, const char *uid)
{
  g_autofree char *key = g_strdup_printf ("%s|", uid);
  return g_hash_table_lookup (events (f), key);
}
static guint
stored_records (Fixture *f, const char *uid)
{
  guint records = 0;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init (&iter, events (f));
  while (g_hash_table_iter_next (&iter, NULL, &value))
    records += g_strcmp0 (e_cal_component_get_uid (value), uid) == 0;
  return records;
}
static void
assert_meetings (Fixture *f, const char *uid, const char *meetings)
{
  ECalComponent *master = stored_master (f, uid);
  g_assert_nonnull (master);
  g_autofree char *actual = series_backend_meetings (e_cal_component_get_icalcomponent (master));
  g_assert_cmpstr (actual, ==, meetings);
}
/* The room this half owns: Google's event, and the link the calendar shows. */
static void
assert_owned (Fixture *f, const char *uid, const char *remote_id, const char *link)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceResource) resource = gcal_conference_store_lookup_owned (f->store, "source", uid, "", NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (resource);
  g_assert_cmpstr (resource->provider_id, ==, "meet");
  g_assert_cmpstr (resource->remote_id, ==, remote_id);
  g_assert_cmpstr (resource->join_uri, ==, link);
  g_autofree char *shown = gcal_conference_component_dup_join_uri (stored_master (f, uid));
  g_assert_cmpstr (shown, ==, link);
}
static void
assert_not_owned (Fixture *f, const char *uid)
{
  g_autoptr (GcalConferenceResource) resource = gcal_conference_store_lookup_owned (f->store, "source", uid, "", NULL, NULL);
  g_assert_null (resource);
}
/* The occurrence @day days after the first meeting of @uid, as the calendar
 * projects it from the stored series. */
static GcalEvent *
occurrence (Fixture *f, const char *uid, int day)
{
  g_autoptr (ECalComponent) copy = e_cal_component_clone (stored_master (f, uid));
  ICalComponent *ical = e_cal_component_get_icalcomponent (copy);
  ICalTime *start = i_cal_component_get_dtstart (ical), *end = i_cal_component_get_dtend (ical);
  i_cal_time_adjust (start, day, 0, 0, 0);
  i_cal_time_adjust (end, day, 0, 0, 0);
  i_cal_component_set_recurrenceid (ical, start);
  i_cal_component_set_dtstart (ical, start);
  i_cal_component_set_dtend (ical, end);
  g_object_unref (start);
  g_object_unref (end);
  return gcal_event_new (f->calendar, copy, NULL);
}
static const char *
remote_id_of (GoogleCall *insert)
{
  return json_object_get_string_member (json_node_get_object (insert->body), "id");
}
/* "METHOD /calendars/…/events/@id@query", as calendar_calls lists it. */
static char *
event_call (const char *method, const char *id, const char *query)
{
  return g_strdup_printf ("%s %s%s%s", method, EVENT, id, query);
}
/* The etag Google holds now for its event @id. */
static char *
google_etag (Fixture *f, const char *id)
{
  JsonNode *event = g_hash_table_lookup (f->google->events, id);
  g_assert_nonnull (event);
  return g_strdup (json_object_get_string_member (json_node_get_object (event), "etag"));
}
static gboolean
google_deleted (Fixture *f, const char *id)
{
  gpointer event = NULL;
  return g_hash_table_lookup_extended (f->google->events, id, NULL, &event) && !event;
}

typedef struct
{
  char *uid, *link, *remote_id, *request_id;
} Half;
/* A split's calls: the future half's insert, then the past half's own
 * event shortened in place, read first, with its guests told. */
static char *
split_calls (const Half *past)
{
  g_autofree char *inspect = event_call ("GET", past->remote_id, "");
  g_autofree char *patch = event_call ("PATCH", past->remote_id, "?conferenceDataVersion=1&sendUpdates=all");
  return g_strjoin ("; ", OWNER_CHECK, INSERT, OWNER_CHECK, inspect, patch, NULL);
}
static void
half_clear (Half *half)
{
  g_clear_pointer (&half->uid, g_free);
  g_clear_pointer (&half->link, g_free);
  g_clear_pointer (&half->remote_id, g_free);
  g_clear_pointer (&half->request_id, g_free);
}

/* Eight daily meetings, ended by a count or by the last one's date. */
#define COUNT_RULE "RRULE:FREQ=DAILY;COUNT=8"
#define UNTIL_RULE "RRULE:FREQ=DAILY;UNTIL=20270111T150000Z"
/* New event, daily for eight meetings, one guest, the Meet connection: Save. */
static void
create_series (Fixture *f, Half *series, const char *rule)
{
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:new-series@example.org\r\nDTSTAMP:20261201T000000Z\r\n"
    "DTSTART:20270104T150000Z\r\nDTEND:20270104T160000Z\r\n%s\r\nSUMMARY:Planning\r\nEND:VEVENT\r\n", rule);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_autoptr (GcalEvent) event = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, event, TRUE);
  GcalAttendeesSection *attendees = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  g_assert_true (gcal_attendees_section_add_email (attendees, GUEST, NULL));
  GcalConferenceSection *conference = GCAL_CONFERENCE_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section"));
  g_autoptr (GError) error = NULL;
  g_assert_true (gcal_conference_section_select_connection (conference, CONNECTION_UUID, &error));
  g_assert_no_error (error);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  RUN_UNTIL (f->closed);
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));

  /* Google: the owner check, then one insert that sends the invitation. */
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("create: Google %s", rest);
  g_assert_cmpstr (rest, ==, OWNER_CHECK "; " INSERT);
  GoogleCall *insert = g_ptr_array_index (f->google->calls, f->google->calls->len - 1);
  /* The calendar itself is not written: Google's copy arrives by sync. */
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("create: calendar writes [%s]", eds);
  g_assert_cmpstr (eds, ==, "");
  g_assert_cmpuint (f->google->inserts, ==, 1);
  series->uid = g_strdup ("meet-chain-1@google.com");
  series->link = g_strdup ("https://meet.google.com/abc-defg-hib");
  g_autoptr (GcalConferenceOperation) op = operation_for (f, series->uid);
  assert_insert (insert, op, rule);
  series->remote_id = g_strdup (remote_id_of (insert));
  series->request_id = g_strdup (op->uuid);
  g_assert_cmpuint (stored_records (f, series->uid), ==, 1);
  assert_meetings (f, series->uid, PAST_MEETINGS " " FUTURE_MEETINGS);
  assert_owned (f, series->uid, series->remote_id, series->link);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  assert_settled (f, 1);
}

/* Its third meeting: a new title, Save, All Future Events. */
static void
split_series (Fixture *f, Half *past, Half *future, gboolean until)
{
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autofree char *etag = google_etag (f, past->remote_id);
  g_autoptr (GcalEvent) third = occurrence (f, past->uid, 2);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, third, FALSE);
  GcalAttendeesSection *attendees = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  gcal_event_set_summary (gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (attendees)), "Planning, later");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  RUN_UNTIL (f->closed);
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));

  /* Google: one new insert for the future half, with its own room request,
   * then the past half's rule ended through the Calendar API, which tells
   * the guest (#68). */
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("split: Google %s", rest);
  g_autofree char *expected = split_calls (past);
  g_assert_cmpstr (rest, ==, expected);
  g_assert_cmpuint (f->google->inserts, ==, 2);
  g_assert_cmpuint (f->google->patches, ==, 1);
  GoogleCall *insert = g_ptr_array_index (f->google->calls, calls + 1);
  future->uid = g_strdup ("meet-chain-2@google.com");
  future->link = g_strdup ("https://meet.google.com/abc-defg-hic");
  g_autoptr (GcalConferenceOperation) op = operation_for (f, future->uid);
  /* The rest of the series: its last six meetings. */
  assert_insert (insert, op, until ? UNTIL_RULE : "RRULE:FREQ=DAILY;COUNT=6");
  future->remote_id = g_strdup (remote_id_of (insert));
  future->request_id = g_strdup (op->uuid);
  /* The new series asks for its own room: nothing of L1 goes with it. */
  g_autofree char *sent = json_to_string (insert->body, FALSE);
  g_assert_null (strstr (sent, past->link));
  g_assert_null (strstr (sent, past->remote_id));
  g_assert_cmpstr (future->request_id, !=, past->request_id);
  g_assert_cmpstr (future->remote_id, !=, past->remote_id);

  /* The past half's PATCH: its rule alone changes, ended before the third
   * meeting, on the event as it was read; its room stays. */
  GoogleCall *patch = g_ptr_array_index (f->google->calls, f->google->calls->len - 1);
  g_assert_cmpstr (patch->if_match, ==, etag);
  JsonObject *body = json_node_get_object (patch->body);
  g_assert_false (json_object_has_member (body, "conferenceData"));
  g_assert_false (json_object_has_member (body, "id"));
  g_assert_true (json_object_has_member (body, "recurrence"));
  JsonArray *shortened = json_object_get_array_member (body, "recurrence");
  g_assert_cmpuint (json_array_get_length (shortened), ==, 1);
  const char *sent_rule = json_array_get_string_element (shortened, 0);
  g_test_message ("split: PATCH rule %s", sent_rule);
  g_assert_cmpstr (sent_rule, ==, until ? "RRULE:FREQ=DAILY;UNTIL=20270106T145959Z" : "RRULE:FREQ=DAILY;COUNT=2");
  g_autofree char *patched = json_to_string (patch->body, FALSE);
  g_assert_null (strstr (patched, future->link));
  g_assert_null (strstr (patched, "createRequest"));

  /* The calendar is not written: Google's copy of both halves arrives by
   * sync. */
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("split: calendar writes [%s]", eds);
  g_assert_cmpstr (eds, ==, "");
  ECalComponent *past_master = stored_master (f, past->uid);
  ICalProperty *rule = i_cal_component_get_first_property (e_cal_component_get_icalcomponent (past_master), I_CAL_RRULE_PROPERTY);
  g_assert_nonnull (rule);
  g_autofree char *rule_text = i_cal_property_as_ical_string (rule);
  g_object_unref (rule);
  g_strchomp (rule_text);
  g_test_message ("split: past rule %s", rule_text);
  /* Ended before the third meeting: by its date, or a count of two. */
  if (until)
    {
      g_assert_nonnull (strstr (rule_text, "UNTIL="));
      g_assert_null (strstr (rule_text, "COUNT="));
    }
  else
    g_assert_cmpstr (rule_text, ==, "RRULE:FREQ=DAILY;COUNT=2");
  assert_meetings (f, past->uid, PAST_MEETINGS);
  assert_meetings (f, future->uid, FUTURE_MEETINGS);
  g_assert_cmpuint (stored_records (f, past->uid), ==, 1);
  g_assert_cmpuint (stored_records (f, future->uid), ==, 1);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored_master (f, future->uid))), ==, "Planning, later");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (past_master)), ==, "Planning");

  /* Two rooms, L1 kept by the past half and L2 made for the future half. */
  g_assert_cmpstr (future->link, !=, past->link);
  assert_owned (f, past->uid, past->remote_id, past->link);
  assert_owned (f, future->uid, future->remote_id, future->link);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 2);
}

/* The first meeting of @half: Delete Event, All Future Events. */
static void
delete_half (Fixture *f, Half *half, const Half *kept, const char *kept_meetings, guint operations)
{
  guint calls = f->google->calls->len, writes = f->backend->writes->len, deletes = f->google->deletes;
  g_autofree char *etag = google_etag (f, half->remote_id);
  g_autoptr (GcalEvent) first = occurrence (f, half->uid, 0);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, first, FALSE);
  GtkWidget *group = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "delete_group"));
  g_assert_true (gtk_widget_get_visible (group));
  GtkWidget *row = find_button_row (group);
  g_assert_nonnull (row);
  f->removal_finished = FALSE;
  g_signal_emit_by_name (row, "activated");
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  RUN_UNTIL (f->removal_finished);
  g_assert_false (gcal_event_removal_get_cleanup_pending (f->removal));
  g_clear_object (&f->removal);

  /* Google: the series' own event is deleted through the Calendar API, read
   * first, which cancels it for the guest (#68). The calendar is not
   * written: the delete arrives by sync. */
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("delete: Google [%s]", rest);
  g_autofree char *inspect = event_call ("GET", half->remote_id, "");
  g_autofree char *cancel = event_call ("DELETE", half->remote_id, "?sendUpdates=all");
  g_autofree char *expected = g_strjoin ("; ", OWNER_CHECK, inspect, cancel, NULL);
  g_assert_cmpstr (rest, ==, expected);
  GoogleCall *call = g_ptr_array_index (f->google->calls, f->google->calls->len - 1);
  g_assert_cmpstr (call->if_match, ==, etag);
  g_assert_null (call->body);
  g_assert_cmpuint (f->google->deletes, ==, deletes + 1);
  g_assert_true (google_deleted (f, half->remote_id));
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("delete: calendar writes [%s]", eds);
  g_assert_cmpstr (eds, ==, "");
  g_assert_cmpuint (stored_records (f, half->uid), ==, 0);
  assert_not_owned (f, half->uid);
  if (kept)
    {
      assert_meetings (f, kept->uid, kept_meetings);
      assert_owned (f, kept->uid, kept->remote_id, kept->link);
      g_assert_cmpuint (ownership_rows (f), ==, 1);
    }
  else
    {
      g_assert_cmpuint (g_hash_table_size (events (f)), ==, 0);
      g_assert_cmpuint (ownership_rows (f), ==, 0);
    }
  assert_settled (f, operations);
}

/* The meeting @day days after the first of @half: Delete Event, @mod. */
static void
remove_meeting (Fixture *f, const Half *half, int day, GcalRecurrenceModType mod)
{
  g_autoptr (GcalEvent) meeting = occurrence (f, half->uid, day);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, meeting, FALSE);
  GtkWidget *group = GTK_WIDGET (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "delete_group"));
  GtkWidget *row = find_button_row (group);
  g_assert_nonnull (row);
  f->removal_finished = FALSE;
  g_signal_emit_by_name (row, "activated");
  answer_recurrence (mod);
  RUN_UNTIL (f->removal_finished);
  g_assert_false (gcal_event_removal_get_cleanup_pending (f->removal));
  g_clear_object (&f->removal);
}
/* Its third meeting alone: Google cancels that occurrence, read first, and
 * tells the guest (#68). The series and its room stay. */
static void
meet_chain_remove_one (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autofree char *etag = google_etag (f, series.remote_id);
  remove_meeting (f, &series, 2, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("remove one: Google [%s]", rest);
  g_autofree char *instance = g_strconcat (series.remote_id, "_20270106T150000Z", NULL);
  g_autofree char *inspect = event_call ("GET", instance, "");
  g_autofree char *cancel = event_call ("DELETE", instance, "?sendUpdates=all");
  g_autofree char *expected = g_strjoin ("; ", OWNER_CHECK, inspect, cancel, NULL);
  g_assert_cmpstr (rest, ==, expected);
  GoogleCall *call = g_ptr_array_index (f->google->calls, f->google->calls->len - 1);
  g_autofree char *instance_etag = g_strdup_printf ("\"%.*s-20270106T150000Z\"", (int) strlen (etag) - 2, etag + 1);
  g_assert_cmpstr (call->if_match, ==, instance_etag);
  g_assert_null (call->body);
  g_assert_cmpuint (f->google->cancels, ==, 1);
  g_assert_cmpuint (f->google->deletes, ==, 0);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  assert_meetings (f, series.uid, PAST_MEETINGS " 20270107T150000Z 20270108T150000Z 20270109T150000Z 20270110T150000Z 20270111T150000Z");
  assert_owned (f, series.uid, series.remote_id, series.link);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  assert_settled (f, 2);
  half_clear (&series);
}
/* From its third meeting on: the series' rule ends before it through the
 * Calendar API, as a split ends its past (#68). The room stays. */
static void
meet_chain_remove_future (Fixture *f, gconstpointer data)
{
  gboolean until = GPOINTER_TO_UINT (data);
  Half series = { 0 };
  create_series (f, &series, until ? UNTIL_RULE : COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autofree char *etag = google_etag (f, series.remote_id);
  remove_meeting (f, &series, 2, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("remove future: Google [%s]", rest);
  g_autofree char *inspect = event_call ("GET", series.remote_id, "");
  g_autofree char *patch = event_call ("PATCH", series.remote_id, "?conferenceDataVersion=1&sendUpdates=all");
  g_autofree char *expected = g_strjoin ("; ", OWNER_CHECK, inspect, patch, NULL);
  g_assert_cmpstr (rest, ==, expected);
  GoogleCall *call = g_ptr_array_index (f->google->calls, f->google->calls->len - 1);
  g_assert_cmpstr (call->if_match, ==, etag);
  JsonObject *body = json_node_get_object (call->body);
  g_assert_false (json_object_has_member (body, "conferenceData"));
  JsonArray *rules = json_object_get_array_member (body, "recurrence");
  g_assert_nonnull (rules);
  g_assert_cmpuint (json_array_get_length (rules), ==, 1);
  g_test_message ("remove future: PATCH rule %s", json_array_get_string_element (rules, 0));
  g_assert_cmpstr (json_array_get_string_element (rules, 0), ==, until ? "RRULE:FREQ=DAILY;UNTIL=20270106T145959Z" : "RRULE:FREQ=DAILY;COUNT=2");
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  assert_meetings (f, series.uid, PAST_MEETINGS);
  assert_owned (f, series.uid, series.remote_id, series.link);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  assert_settled (f, 2);
  half_clear (&series);
}

#define FUTURE_FIRST 1
#define UNTIL 2
static void
meet_chain (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  gboolean future_first = variant & FUTURE_FIRST, until = variant & UNTIL;
  Half past = { 0 }, future = { 0 };
  create_series (f, &past, until ? UNTIL_RULE : COUNT_RULE);
  split_series (f, &past, &future, until);
  if (future_first)
    {
      delete_half (f, &future, &past, PAST_MEETINGS, 3);
      delete_half (f, &past, NULL, NULL, 4);
    }
  else
    {
      delete_half (f, &past, &future, FUTURE_MEETINGS, 3);
      delete_half (f, &future, NULL, NULL, 4);
    }
  /* Through the Calendar API, each once: two inserts, the past half's PATCH,
   * and both halves' deletes. */
  g_assert_cmpuint (f->saves, ==, 3);
  g_assert_cmpuint (f->google->inserts, ==, 2);
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_assert_cmpuint (f->google->deletes, ==, 2);
  g_test_message ("identity reads %u, refreshes %u", f->google->identity_reads, f->refreshes);
  half_clear (&past);
  half_clear (&future);
}

#define NO_ROUTE "Not saved: This calendar cannot send meeting invitations."
/* #66: a refused scope says what does reach the guests, for that scope. */
/* The banner holds the one-line reason; the rest is behind its Details button
 * (and stays in the conference group). */
#define THIS_ONLY_REFUSED "Not saved: Guests can’t be sent a change to this meeting alone."
#define ALL_REFUSED "Not saved: Guests can be sent a change to the whole series only from its first meeting."
#define THIS_ONLY_DETAIL "To change this meeting and the ones after it, save again and choose All Future Events. " \
  "Your changes are still here."
#define ALL_DETAIL "Open the first meeting and save with All Future Events. Your changes are still here."
/* The dialog's title field, as the user changes it. */
static void
set_title (GcalEventEditorDialog *dialog, const char *title)
{
  GcalAttendeesSection *attendees = GCAL_ATTENDEES_SECTION (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "attendees_section"));
  gcal_event_set_summary (gcal_event_editor_section_get_event (GCAL_EVENT_EDITOR_SECTION (attendees)), title);
}
/* Save, answer the scope question with @mod, and wait for the refusal: of
 * that scope, or (GCAL_RECURRENCE_MOD_NONE) before any scope is asked, when
 * no scope could send the change. */
static void
save_refused (Fixture *f, GcalEventEditorDialog *dialog, GcalRecurrenceModType mod)
{
  guint reveals = f->banner_reveals;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  if (mod != GCAL_RECURRENCE_MOD_NONE)
    answer_recurrence (mod);
  RUN_UNTIL (f->banner_reveals > reveals);
  g_assert_null (recurrence_callback);
  if (mod == GCAL_RECURRENCE_MOD_NONE)
    g_assert_true (g_str_has_prefix (f->banner, NO_ROUTE));
  else
    {
      AdwBanner *banner = ADW_BANNER (gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "save_banner"));
      GObject *section = gtk_widget_get_template_child (GTK_WIDGET (dialog), GCAL_TYPE_EVENT_EDITOR_DIALOG, "conference_section");
      gboolean this_only = mod == GCAL_RECURRENCE_MOD_THIS_ONLY;
      const char *description = adw_preferences_group_get_description (ADW_PREFERENCES_GROUP (section));

      g_assert_cmpstr (f->banner, ==, this_only ? THIS_ONLY_REFUSED : ALL_REFUSED);
      g_assert_cmpstr (adw_banner_get_button_label (banner), ==, "Details");
      g_assert_nonnull (strstr (description, this_only ? THIS_ONLY_DETAIL : ALL_DETAIL));
    }
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_false (f->closed);
}
/* Nothing reached Google or the calendar since @calls and @writes. */
static void
assert_untouched (Fixture *f, const Half *series, guint calls, guint writes, guint operations)
{
  g_autofree char *rest = calendar_calls (f, calls);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (rest, ==, "");
  g_assert_cmpstr (eds, ==, "");
  g_assert_cmpuint (stored_records (f, series->uid), ==, 1);
  assert_meetings (f, series->uid, PAST_MEETINGS " " FUTURE_MEETINGS);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored_master (f, series->uid))), ==, "Planning");
  assert_owned (f, series->uid, series->remote_id, series->link);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  g_assert_cmpuint (journal->len, ==, operations);
}

/* A meeting of the series, changed for This Event or for All Events, is
 * written to the calendar alone, which cannot send its guest the change: the
 * save is refused once that scope is chosen, and nothing is written. All
 * Future Events, from the same dialog, goes through the series' room. */
static void
meet_chain_scopes (Fixture *f, gconstpointer data)
{
  Half series = { 0 }, future = { 0 };
  create_series (f, &series, COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GcalEvent) third = occurrence (f, series.uid, 2);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, third, FALSE);
  set_title (dialog, "Planning, later");
  save_refused (f, dialog, GCAL_RECURRENCE_MOD_THIS_ONLY);
  save_refused (f, dialog, GCAL_RECURRENCE_MOD_ALL);
  g_assert_cmpuint (f->banner_reveals, ==, 2);
  assert_untouched (f, &series, calls, writes, 1);
  g_assert_cmpuint (ownership_rows (f), ==, 1);

  f->banner_reveals = 0;
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  RUN_UNTIL (f->closed);
  g_autofree char *rest = calendar_calls (f, calls);
  g_autofree char *expected = split_calls (&series);
  g_assert_cmpstr (rest, ==, expected);
  future.uid = g_strdup ("meet-chain-2@google.com");
  assert_meetings (f, series.uid, PAST_MEETINGS);
  assert_meetings (f, future.uid, FUTURE_MEETINGS);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 2);
  half_clear (&series);
  half_clear (&future);
}

/* Records, for the meeting at @rid, a room of its own from a service that
 * cannot send invitations, as a meeting changed alone could have. */
static void
record_own_room (Fixture *f, const char *uid, const char *rid)
{
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READWRITE, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload,operation_uuid,revision FROM ownership WHERE event_uid=?1 AND rid=''", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, uid, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceResource) room = gcal_conference_resource_deserialize (value, &error);
  g_assert_no_error (error);
  g_autofree char *operation = g_strdup ((const char *) sqlite3_column_text (stmt, 1));
  g_autofree char *revision = g_strdup ((const char *) sqlite3_column_text (stmt, 2));
  sqlite3_finalize (stmt);
  g_free (room->provider_id);
  room->provider_id = g_strdup ("other");
  g_free (room->join_uri);
  room->join_uri = g_strdup ("https://meetings.example.org/j/700");
  room->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT;
  g_autoptr (GVariant) own = gcal_conference_resource_serialize (room);
  g_autofree char *payload = g_variant_print (own, TRUE);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "INSERT INTO ownership(source_uid,event_uid,rid,operation_uuid,revision,payload) VALUES('source',?1,?2,?3,?4,?5)", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, rid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, operation, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 4, revision, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 5, payload, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_DONE);
  sqlite3_finalize (stmt);
  sqlite3_close (db);
}
static void
forget_own_room (Fixture *f, const char *uid, const char *rid)
{
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READWRITE, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "DELETE FROM ownership WHERE event_uid=?1 AND rid=?2", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, rid, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_DONE);
  g_assert_cmpint (sqlite3_changes (db), ==, 1);
  sqlite3_finalize (stmt);
  sqlite3_close (db);
}

/* A meeting with a room of its own is decided by that room, never by its
 * series' room: one that cannot send invitations refuses the save at once,
 * before any scope is asked. Without it, the series' room is offered. */
static void
meet_chain_own_room (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GcalEvent) third = occurrence (f, series.uid, 2);
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (third));
  record_own_room (f, series.uid, rid);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, third, FALSE);
  set_title (dialog, "Planning, later");
  save_refused (f, dialog, GCAL_RECURRENCE_MOD_NONE);
  assert_untouched (f, &series, calls, writes, 1);

  forget_own_room (f, series.uid, rid);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  /* Asked, now: the user cancels it. */
  answer_recurrence (GCAL_RECURRENCE_MOD_NONE);
  for (guint i = 0; i < 50; i++)
    serve ();
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_cmpuint (f->banner_reveals, ==, 1);
  assert_untouched (f, &series, calls, writes, 1);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  half_clear (&series);
}

/* A meeting with a room of its own, removed alone, is decided by that room:
 * the calendar's own write, as before; Google is not asked. */
static void
meet_chain_remove_own_room (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  g_autoptr (GcalEvent) third = occurrence (f, series.uid, 2);
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (third));
  record_own_room (f, series.uid, rid);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  remove_meeting (f, &series, 2, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_autofree char *rest = calendar_calls (f, calls);
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("remove own room: Google [%s]; calendar [%s]", rest, eds);
  g_assert_cmpstr (rest, ==, "");
  g_autofree char *removed = g_strdup_printf ("REMOVE THIS %s|%s", series.uid, rid);
  g_assert_cmpstr (eds, ==, removed);
  g_assert_cmpuint (f->google->cancels, ==, 0);
  half_clear (&series);
}
static void
on_inserted (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
/* A new Meet event straight through the manager, carrying @name:@value;
 * @refusal, if given, the check named beside a refusal. */
static GcalConferenceOperation *
insert_with (Fixture *f, const char *name, const char *value, GcalConferenceRefusal *refusal, GError **error)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:insert@example.org\r\nDTSTAMP:20261201T000000Z\r\n"
    "DTSTART:20270104T150000Z\r\nDTEND:20270104T160000Z\r\nSUMMARY:Review\r\nEND:VEVENT\r\n");
  ICalProperty *property = i_cal_property_new_x (value);
  i_cal_property_set_x_name (property, name);
  i_cal_component_take_property (e_cal_component_get_icalcomponent (component), property);
  g_autoptr (GcalEvent) event = gcal_event_new (f->calendar, component, NULL);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) CONNECTION_UUID, FALSE };
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, event, f->calendar, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  GcalConferenceOperation *op = gcal_conference_manager_save_finish (f->manager, result, error);
  if (refusal && !op)
    *refusal = gcal_conference_result_get_refusal (result, *error);
  return op;
}
/* An insert asks Google for a room of its own: Google's property for another
 * event's room, in any case, is left out. Any other property the calendar API
 * cannot keep still stops the insert before it is sent, and on a save's
 * first attempt that refusal is final (#77): not saved, its check named,
 * nothing pending. */
static void
meet_chain_insert_properties (Fixture *f, gconstpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) inserted = insert_with (f, "x-Google-Conference", "https://meet.google.com/old-room-xyz", NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (inserted);
  g_autofree char *rest = calendar_calls (f, 0);
  g_assert_cmpstr (rest, ==, OWNER_CHECK "; " INSERT);
  GoogleCall *insert = g_ptr_array_index (f->google->calls, 1);
  g_autofree char *sent = json_to_string (insert->body, FALSE);
  g_assert_null (strstr (sent, "old-room-xyz"));
  g_assert_null (strstr (sent, "oogle-Conference"));
  assert_settled (f, 1);

  guint calls = f->google->calls->len;
  g_assert_null (adapter_refusal);
  GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_NONE;
  g_autoptr (GcalConferenceOperation) refused = insert_with (f, "X-FIXTURE-FIELD", "kept", &refusal, &error);
  g_test_message ("other property: %s, state %d", error ? error->message : "no error", refused ? (int) refused->state : -1);
  g_assert_cmpstr (adapter_refusal, ==, "This event contains properties the calendar API cannot preserve");
  g_assert_null (refused);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpint (refusal, ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  GcalConferenceOperation *journaled = g_ptr_array_index (journal, journal->len - 1);
  g_assert_cmpint (journaled->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpint (journaled->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpint (journaled->refusal, ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
  g_assert_false (journaled->calendar_committed);
  g_autofree char *after = calendar_calls (f, calls);
  g_assert_null (strstr (after, "POST"));
  g_assert_cmpuint (f->google->inserts, ==, 1);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  g_clear_object (&handed_over);
}

/* A field another app added to the series in the calendar, that the
 * Calendar API cannot keep. */
static void
set_fixture_field (Fixture *f, const char *uid, gboolean present)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (stored_master (f, uid));
  for (ICalProperty *property = i_cal_component_get_first_property (ical, I_CAL_X_PROPERTY); property;)
    {
      ICalProperty *next = i_cal_component_get_next_property (ical, I_CAL_X_PROPERTY);
      if (!g_strcmp0 (i_cal_property_get_x_name (property), "X-FIXTURE-FIELD"))
        i_cal_component_remove_property (ical, property);
      g_object_unref (property);
      property = next;
    }
  if (present)
    {
      ICalProperty *property = i_cal_property_new_x ("kept");
      i_cal_property_set_x_name (property, "X-FIXTURE-FIELD");
      i_cal_component_take_property (ical, property);
    }
}
/* One VEVENT set of a split, as the journal keeps it. */
#define D3425680_SET(uid, day, count) \
  "BEGIN:VCALENDAR\\r\\nBEGIN:VEVENT\\r\\nUID:" uid "\\r\\nDTSTAMP:20261201T000000Z\\r\\nDTSTART:" day "T150000Z\\r\\n" \
  "DTEND:" day "T160000Z\\r\\nRRULE:FREQ=DAILY;COUNT=" count "\\r\\nSUMMARY:Planning\\r\\nEND:VEVENT\\r\\nEND:VCALENDAR\\r\\n"
#define D3425680_EVENT(uid, day) \
  "BEGIN:VEVENT\\r\\nUID:" uid "\\r\\nDTSTAMP:20261201T000000Z\\r\\nDTSTART:" day "T150000Z\\r\\nDTEND:" day "T160000Z\\r\\n" \
  "SUMMARY:Planning\\r\\nEND:VEVENT\\r\\n"
/* The journal row d3425680 writes for a split cancelled before its plan,
 * every field its gcal-conference-operation.c writes for one, typed as it
 * writes them, in the text the journal stores (#67). Frozen here so a later
 * change to how the journal is written cannot pass unseen (#77). state 8
 * DONE, mod 7 ALL, write_kind 1 UPDATE, choice_kind 0 KEEP, reason 3
 * UNSUPPORTED; refusal 1 UNSPECIFIED. */
static const char d3425680_cancelled_split[] =
  "{'uuid': <'3f6c2a8e-1d47-4b9a-9e52-7c0d4b1a6e93'>, 'source_uid': <'source'>, "
  "'event_uid': <'meet-chain-1@google.com'>, 'recurrence_id': <''>, 'target_uid': <'source'>, "
  "'saved_event_uid': <'meet-chain-2@google.com'>, "
  "'ownership_uuid': <'5b0e7d3c-2f1a-4c86-8d94-1e6a3b7c9f20'>, 'account_key': <'goa:123'>, "
  "'connection_uuid': <'" CONNECTION_UUID "'>, "
  "'before_ics': <'" D3425680_EVENT ("meet-chain-1@google.com", "20270106") "'>, "
  "'desired_ics': <'" D3425680_EVENT ("meet-chain-2@google.com", "20270106") "'>, "
  "'intent_ics': <'" D3425680_EVENT ("meet-chain-2@google.com", "20270106") "'>, "
  "'split_before_set_ics': <'" D3425680_SET ("meet-chain-1@google.com", "20270104", "8") "'>, "
  "'split_past_set_ics': <'" D3425680_SET ("meet-chain-1@google.com", "20270104", "2") "'>, "
  "'split_future_set_ics': <'" D3425680_SET ("meet-chain-2@google.com", "20270106", "6") "'>, "
  "'state': <uint32 8>, 'mod': <uint32 7>, 'write_kind': <uint32 1>, 'choice_kind': <uint32 0>, "
  "'reason': <uint32 3>, 'split_action_index': <uint32 0>, 'refusal': <uint32 1>, "
  "'split_series': <true>, 'split_source_removed': <false>, 'split_future_committed': <false>, "
  "'split_source_committed': <false>, 'cleanup_only': <false>, 'removing': <false>, "
  "'cancel_requested': <true>, 'retained_space': <false>, 'calendar_committed': <false>, "
  "'preserve_ownership': <false>, 'remote_update_attempted': <false>, 'remote_updated': <false>, "
  "'previous_resource': <('meet', '" CONNECTION_UUID "', '111111', 'https://accounts.google.com', 'meet-chain-1', "
  "'https://meet.google.com/abc-defg-hij', '', uint32 7)>}";
/* d3425680 rejects a row without these. */
static const char *const d3425680_required[] = {
  "uuid", "source_uid", "event_uid", "recurrence_id", "state", "mod", "write_kind", "choice_kind", "reason",
  "removing", "cancel_requested", "retained_space", "calendar_committed", "preserve_ownership",
  "remote_update_attempted", "remote_updated", NULL
};
static guint
row_uint (GVariant *row, const char *key)
{
  guint value = G_MAXUINT;
  g_assert_true (g_variant_lookup (row, key, "u", &value));
  return value;
}
static gboolean
row_bool (GVariant *row, const char *key)
{
  gboolean value = FALSE;
  g_variant_lookup (row, key, "b", &value);
  return value;
}
/* A refused split is journaled as a split cancelled before its plan, the
 * journal every build reads (#67). Checked against d3425680's own row, not
 * against today's serializer (#77): every field written is one d3425680
 * writes, typed as it writes it; every field it requires is there; and its
 * rules for a split with no plan hold, done only cancelled. */
static void
assert_d3425680_journal (GcalConferenceOperation *refused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) frozen = g_variant_parse (G_VARIANT_TYPE_VARDICT, d3425680_cancelled_split, NULL, NULL, &error);
  g_assert_no_error (error);
  /* The numbers above are d3425680's: journaled values never change. */
  g_assert_cmpint (GCAL_CONFERENCE_OPERATION_DONE, ==, 8);
  g_assert_cmpint (GCAL_RECURRENCE_MOD_ALL, ==, 7);
  g_assert_cmpint (GCAL_CALENDAR_WRITE_UPDATE, ==, 1);
  g_assert_cmpint (GCAL_CONFERENCE_CHOICE_KEEP, ==, 0);
  g_assert_cmpint (GCAL_CONFERENCE_ERROR_UNSUPPORTED, ==, 3);
  g_autoptr (GVariant) kept = gcal_conference_operation_serialize (refused);
  GVariantIter iter;
  const char *key;
  GVariant *value;
  g_variant_iter_init (&iter, kept);
  guint unlike = 0;
  while (g_variant_iter_next (&iter, "{&sv}", &key, &value))
    {
      g_autoptr (GVariant) field = value;
      g_autoptr (GVariant) old = g_variant_lookup_value (frozen, key, NULL);
      if (!old || !g_variant_type_equal (g_variant_get_type (old), g_variant_get_type (field)))
        {
          g_test_message ("not as the d3425680 journal writes it: %s (%s)", key, g_variant_get_type_string (field));
          unlike++;
        }
    }
  for (guint i = 0; d3425680_required[i]; i++)
    {
      g_autoptr (GVariant) field = g_variant_lookup_value (kept, d3425680_required[i], NULL);
      if (!field)
        {
          g_test_message ("missing for d3425680: %s", d3425680_required[i]);
          unlike++;
        }
    }
  g_assert_cmpuint (unlike, ==, 0);
  /* d3425680's rules for a split with no plan. */
  const char *recurrence = NULL, *source = NULL, *target = NULL;
  g_assert_true (g_variant_lookup (kept, "recurrence_id", "&s", &recurrence));
  g_assert_cmpstr (recurrence, ==, "");
  g_assert_true (g_variant_lookup (kept, "source_uid", "&s", &source));
  g_assert_true (g_variant_lookup (kept, "target_uid", "&s", &target));
  g_assert_cmpstr (source, ==, target);
  g_assert_cmpuint (row_uint (kept, "state"), ==, 8);
  g_assert_cmpuint (row_uint (kept, "mod"), ==, 7);
  g_assert_cmpuint (row_uint (kept, "write_kind"), ==, 1);
  g_assert_cmpuint (row_uint (kept, "reason"), <=, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_true (row_bool (kept, "split_series"));
  g_assert_true (row_bool (kept, "cancel_requested"));
  g_assert_false (row_bool (kept, "split_future_committed"));
  g_assert_false (row_bool (kept, "split_source_committed"));
  g_assert_false (row_bool (kept, "calendar_committed"));
  g_assert_false (row_bool (kept, "cleanup_only"));
  g_assert_false (row_bool (kept, "removing"));
  g_assert_false (row_bool (kept, "preserve_ownership"));
  { guint index = 0; g_variant_lookup (kept, "split_action_index", "u", &index); g_assert_cmpuint (index, ==, 0); }
  { g_autoptr (GVariant) plan = g_variant_lookup_value (kept, "split_actions", NULL); g_assert_null (plan); }
  { g_autoptr (GVariant) account = g_variant_lookup_value (kept, "account_key", NULL); g_assert_nonnull (account); }
  for (const char *const *set = (const char *const[]) { "split_before_set_ics", "split_past_set_ics", "split_future_set_ics", NULL }; *set; set++)
    { g_autoptr (GVariant) text = g_variant_lookup_value (kept, *set, NULL); g_assert_nonnull (text); }
  /* d3425680's own row reads here as the refused split it is. */
  g_autoptr (GcalConferenceOperation) old = gcal_conference_operation_deserialize (frozen, &error);
  g_assert_no_error (error);
  g_assert_true (old->split_series);
  g_assert_null (old->split_actions);
  g_assert_cmpint (old->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (old->cancel_requested);
  /* Done with no plan and not cancelled, this build rejects it too. */
  g_autoptr (GcalConferenceOperation) read = gcal_conference_operation_deserialize (kept, &error);
  g_assert_no_error (error);
  read->cancel_requested = FALSE;
  g_autoptr (GVariant) uncancelled = gcal_conference_operation_serialize (read);
  g_autoptr (GcalConferenceOperation) rejected = gcal_conference_operation_deserialize (uncancelled, NULL);
  g_assert_null (rejected);
}
#define REFUSED "Not saved: This event has details its online calendar can’t keep with this meeting. Your changes are still here."
/* Its third meeting, the series carrying that field: a new title, Save, All
 * Future Events. The adapter refuses the future half's insert before sending
 * anything, so the save is refused (#67): not saved, the edit still in the
 * dialog, nothing pending and nothing to resolve, Google and the calendar
 * untouched. Without the field, a new editor then splits the series. */
static void
meet_chain_split_refused (Fixture *f, gconstpointer data)
{
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  set_fixture_field (f, past.uid, TRUE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GcalEvent) third = occurrence (f, past.uid, 2);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, third, FALSE);
  set_title (dialog, "Planning, later");
  guint reveals = f->banner_reveals;
  g_assert_null (adapter_refusal);
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  RUN_UNTIL (f->banner_reveals > reveals || f->closed);
  describe (f);
  g_assert_false (f->closed);
  g_assert_null (recurrence_callback);
  g_assert_cmpstr (adapter_refusal, ==, "This event contains properties the calendar API cannot preserve");
  g_assert_cmpstr (f->banner, ==, REFUSED);
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));
  g_assert_cmpuint (f->toasts, ==, 0);
  assert_untouched (f, &past, calls, writes, 2);
  g_assert_cmpuint (f->google->inserts, ==, 1);
  g_assert_cmpuint (f->google->patches, ==, 0);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  /* Journaled as the refusal it is: done, nothing left to resolve. */
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  GcalConferenceOperation *refused = g_ptr_array_index (journal, 1);
  g_assert_cmpint (refused->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpint (refused->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpint (refused->refusal, ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
  g_assert_null (refused->resource);
  g_assert_null (refused->split_actions);
  g_assert_false (refused->split_future_committed);
  g_assert_true (refused->cancel_requested);
  assert_d3425680_journal (refused);
  g_assert_cmpuint (f->google->unexpected, ==, 0);
  g_assert_cmpuint (f->backend->parent.refused, ==, 0);
  g_clear_object (&handed_over);

  adw_dialog_force_close (ADW_DIALOG (dialog));
  RUN_UNTIL (f->closed);
  set_fixture_field (f, past.uid, FALSE);
  f->banner_reveals = 0;
  g_autoptr (GcalEvent) again = occurrence (f, past.uid, 2);
  g_autoptr (GcalEventEditorDialog) retry = open_editor (f, again, FALSE);
  set_title (retry, "Planning, later");
  gtk_widget_activate_action (GTK_WIDGET (retry), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  RUN_UNTIL (f->closed);
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("split after the refusal: Google %s", rest);
  g_autofree char *expected = split_calls (&past);
  g_assert_cmpstr (rest, ==, expected);
  g_assert_cmpuint (f->google->inserts, ==, 2);
  g_assert_cmpuint (f->google->patches, ==, 1);
  assert_meetings (f, past.uid, PAST_MEETINGS);
  assert_meetings (f, "meet-chain-2@google.com", FUTURE_MEETINGS);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 3);
  g_autoptr (GPtrArray) after = journaled_operations (f);
  g_assert_false (((GcalConferenceOperation *) g_ptr_array_index (after, 2))->cancel_requested);
  half_clear (&past);
}

/* Google answers the split's first write, the future half's insert, with
 * an error. A 4xx refuses it and creates nothing: the split ends refused,
 * journaled as a split cancelled before its plan, nothing to resolve (#67).
 * A 5xx may have created it: the split is unknown and waits to be resolved,
 * as before. Nothing else is sent or written either way. */
static void
meet_chain_split_answered (Fixture *f, gconstpointer data)
{
  guint answer = GPOINTER_TO_UINT (data);
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GcalEvent) original = occurrence (f, past.uid, 2);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Planning, later");
  gcal_event_settle_sequence (edited, original);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  f->google->insert_status = answer;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, original, edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_test_message ("insert answered %u: %s, state %d", answer, error ? error->message : "no error", op ? (int) op->state : -1);
  g_clear_object (&handed_over);
  g_assert_cmpuint (f->google->insert_status, ==, 0);
  g_autofree char *rest = calendar_calls (f, calls);
  g_autofree char *sent = g_strjoin ("; ", OWNER_CHECK, INSERT, NULL);
  g_assert_cmpstr (rest, ==, sent);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  g_assert_cmpuint (f->google->inserts, ==, 1);
  g_assert_cmpuint (f->google->patches, ==, 0);
  assert_meetings (f, past.uid, PAST_MEETINGS " " FUTURE_MEETINGS);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  g_assert_cmpuint (journal->len, ==, 2);
  GcalConferenceOperation *split = g_ptr_array_index (journal, 1);
  g_assert_true (split->split_series);
  g_assert_false (split->split_future_committed);
  g_assert_false (split->calendar_committed);
  guint unresolved = g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager));
  if (answer < 500)
    {
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      g_assert_null (op);
      g_assert_cmpint (split->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpint (split->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      g_assert_null (split->resource);
      g_assert_null (split->split_actions);
      g_assert_true (split->cancel_requested);
      assert_d3425680_journal (split);
      g_assert_cmpuint (unresolved, ==, 0);
    }
  else
    {
      g_assert_no_error (error);
      g_assert_nonnull (op);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
      g_assert_cmpint (split->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
      g_assert_cmpint (split->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_false (split->cancel_requested);
      g_assert_cmpuint (unresolved, ==, 1);
    }
  g_assert_cmpuint (f->google->unexpected, ==, 0);
  half_clear (&past);
}

static void
done (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
/* What the manager does at start-up, or when asked to check again. */
static void
recover (Fixture *f)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, done, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, &error));
  g_assert_no_error (error);
}
/* Google deletes the series, and its reply is lost: the delete is unknown.
 * Asked again, the service finds the event gone and never deletes (or
 * cancels for the guest) twice. */
static void
meet_chain_retry_delete (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (ECalComponent) copy = e_cal_component_clone (stored_master (f, series.uid));
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, copy, NULL);
  f->google->lose_reply = TRUE;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, master, GCAL_RECURRENCE_MOD_ALL, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  g_assert_cmpuint (journal->len, ==, 2);
  GcalConferenceOperation *op = g_ptr_array_index (journal, 1);
  g_assert_true (op->removing);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_false (op->calendar_committed);
  g_autofree char *inspect = event_call ("GET", series.remote_id, "");
  g_autofree char *cancel = event_call ("DELETE", series.remote_id, "?sendUpdates=all");
  g_autofree char *sent = g_strjoin ("; ", OWNER_CHECK, inspect, cancel, NULL);
  g_autofree char *rest = calendar_calls (f, calls);
  g_assert_cmpstr (rest, ==, sent);
  g_assert_true (google_deleted (f, series.remote_id));
  g_assert_cmpuint (ownership_rows (f), ==, 1);

  calls = f->google->calls->len;
  recover (f);
  g_autofree char *again = calendar_calls (f, calls);
  g_test_message ("retry delete: Google [%s]", again);
  g_autofree char *checked = g_strjoin ("; ", OWNER_CHECK, inspect, NULL);
  g_assert_cmpstr (again, ==, checked);
  g_assert_cmpuint (f->google->deletes, ==, 1);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  g_assert_cmpuint (stored_records (f, series.uid), ==, 0);
  assert_not_owned (f, series.uid);
  g_assert_cmpuint (ownership_rows (f), ==, 0);
  assert_settled (f, 2);
  half_clear (&series);
}
/* Google shortens the past series, and its reply is lost: the split is
 * unknown. Its recovery finds the rule already shortened and never sends
 * (or tells the guest) it twice. */
static void
meet_chain_retry_truncate (Fixture *f, gconstpointer data)
{
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  guint writes = f->backend->writes->len;
  g_autoptr (GcalEvent) original = occurrence (f, past.uid, 2);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Planning, later");
  gcal_event_settle_sequence (edited, original);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  f->google->lose_reply = TRUE;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, original, edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autofree char *split = split_calls (&past);
  g_autofree char *rest = calendar_calls (f, 0);
  g_assert_true (g_str_has_suffix (rest, split));
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_clear_object (&handed_over);

  guint calls = f->google->calls->len;
  recover (f);
  g_autofree char *again = calendar_calls (f, calls);
  g_test_message ("retry truncate: Google [%s]", again);
  g_autofree char *inspect = event_call ("GET", past.remote_id, "");
  g_autofree char *checked = g_strjoin ("; ", OWNER_CHECK, inspect, NULL);
  g_assert_cmpstr (again, ==, checked);
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_assert_cmpuint (f->google->inserts, ==, 2);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  assert_meetings (f, past.uid, PAST_MEETINGS);
  assert_meetings (f, "meet-chain-2@google.com", FUTURE_MEETINGS);
  assert_owned (f, past.uid, past.remote_id, past.link);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 2);
  half_clear (&past);
}
/* Google cancels one occurrence, and its reply is lost: asked again, the
 * service finds it cancelled and never cancels it twice. */
static void
meet_chain_retry_cancel_one (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  g_autoptr (GcalEvent) third = occurrence (f, series.uid, 2);
  f->google->lose_reply = TRUE;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, third, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (f->google->cancels, ==, 1);

  guint calls = f->google->calls->len;
  recover (f);
  g_autofree char *again = calendar_calls (f, calls);
  g_test_message ("retry cancel: Google [%s]", again);
  g_autofree char *instance = g_strconcat (series.remote_id, "_20270106T150000Z", NULL);
  g_autofree char *inspect = event_call ("GET", instance, "");
  g_autofree char *checked = g_strjoin ("; ", OWNER_CHECK, inspect, NULL);
  g_assert_cmpstr (again, ==, checked);
  g_assert_cmpuint (f->google->cancels, ==, 1);
  assert_meetings (f, series.uid, PAST_MEETINGS " 20270107T150000Z 20270108T150000Z 20270109T150000Z 20270110T150000Z 20270111T150000Z");
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  assert_settled (f, 2);
  half_clear (&series);
}
/* #69: the meeting @day days after the first of @half, changed in Google's
 * own calendar: Google holds it as a modified occurrence, and the calendar
 * as a record of its own. Returns its RECURRENCE-ID. */
static char *
add_override (Fixture *f, const Half *half, int day)
{
  g_autoptr (GcalEvent) meeting = occurrence (f, half->uid, day);
  ECalComponent *component = e_cal_component_clone (gcal_event_get_component (meeting));
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  ICalProperty *rule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
  g_assert_nonnull (rule);
  i_cal_component_remove_property (ical, rule);
  g_object_unref (rule);
  i_cal_component_set_summary (ical, "Planning, moved");
  char *rid = e_cal_component_get_recurid_as_string (component);
  g_hash_table_replace (events (f), series_backend_key_for (component), component);
  g_hash_table_add (f->google->exceptions, g_strdup_printf ("%s_%s", half->remote_id, rid));
  return rid;
}
#define KEEP_OVERRIDE 0
#define DROP_OVERRIDE 1
/* #76: the Google calls a split before a later meeting changed in Google
 * makes, the future series created first: that meeting moves into it, changed
 * through the Calendar API (GET, then PATCH with sendUpdates=all, which tells
 * the guest), then the past series is ended. */
static char *
split_amend_calls (Fixture *f, const Half *past, const char *rid)
{
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", "meet-chain-2@google.com", "", NULL, NULL);
  g_assert_nonnull (future);
  g_autofree char *moved = g_strconcat (future->remote_id, "_", rid, NULL);
  g_autofree char *read = event_call ("GET", moved, "");
  g_autofree char *amend = event_call ("PATCH", moved, "?sendUpdates=all");
  g_autofree char *inspect = event_call ("GET", past->remote_id, "");
  g_autofree char *truncate = event_call ("PATCH", past->remote_id, "?conferenceDataVersion=1&sendUpdates=all");
  return g_strjoin ("; ", OWNER_CHECK, INSERT, OWNER_CHECK, read, amend, OWNER_CHECK, inspect, truncate, NULL);
}
/* #76: the future series' own record of the meeting at @rid, as the calendar
 * synced it from Google, holds the summary Google holds for it. */
static void
assert_amended (Fixture *f, const char *rid)
{
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", "meet-chain-2@google.com", "", NULL, NULL);
  g_autofree char *moved = g_strconcat (future->remote_id, "_", rid, NULL);
  JsonNode *changes = g_hash_table_lookup (f->google->amended, moved);
  g_assert_nonnull (changes);
  g_autofree char *key = g_strdup_printf ("meet-chain-2@google.com|%s", rid);
  ECalComponent *record = g_hash_table_lookup (events (f), key);
  g_assert_nonnull (record);
  const char *summary = json_object_get_string_member (json_node_get_object (changes), "summary");
  g_test_message ("amended %s: \"%s\"", rid, summary);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (record)), ==, summary);
  g_assert_cmpuint (stored_records (f, "meet-chain-2@google.com"), ==, 2);
}
/* #69: a later meeting changed in Google, then the series split before it
 * (All Future Events). Google ends the past series with a PATCH, then drops
 * that meeting with it, which the split counts as removed, or keeps it, and
 * the split cancels it through the Calendar API, which tells the guest. The
 * calendar never removes it alone, and the split asks nothing. That meeting
 * moves into the future series through the Calendar API too, never by the
 * calendar alone (#76). */
static void
meet_chain_split_override (Fixture *f, gconstpointer data)
{
  gboolean drop = GPOINTER_TO_UINT (data) == DROP_OVERRIDE;
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  g_autofree char *rid = add_override (f, &past, 4);
  f->google->drop_exceptions = drop;
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GcalEvent) third = occurrence (f, past.uid, 2);
  g_autoptr (GcalEventEditorDialog) dialog = open_editor (f, third, FALSE);
  set_title (dialog, "Planning, later");
  gtk_widget_activate_action (GTK_WIDGET (dialog), "event-editor.save", NULL);
  answer_recurrence (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  RUN_UNTIL (f->closed);
  g_assert_false (gcal_event_editor_dialog_is_saving (dialog));

  g_autofree char *rest = calendar_calls (f, calls);
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("split override (%s): Google [%s]; calendar [%s]", drop ? "dropped" : "kept", rest, eds);
  g_autofree char *split = split_amend_calls (f, &past, rid);
  g_autofree char *instance = g_strconcat (past.remote_id, "_", rid, NULL);
  g_autofree char *inspect = event_call ("GET", instance, "");
  g_autofree char *cancel = event_call ("DELETE", instance, "?sendUpdates=all");
  g_autofree char *expected = drop ? g_strdup (split) : g_strjoin ("; ", split, OWNER_CHECK, inspect, cancel, NULL);
  g_assert_cmpstr (rest, ==, expected);
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_assert_cmpuint (f->google->amends, ==, 1);
  g_assert_cmpuint (f->google->cancels, ==, drop ? 0 : 1);
  g_assert_cmpuint (f->google->deletes, ==, 0);
  /* Nothing of the past series is written to the calendar, nor of the
   * future one (#76). */
  g_autofree char *past_key = g_strconcat (" ", past.uid, "|", NULL);
  g_assert_null (strstr (eds, past_key));
  g_assert_null (strstr (eds, " meet-chain-2@google.com|"));
  assert_amended (f, rid);
  g_assert_cmpuint (stored_records (f, past.uid), ==, 1);
  assert_meetings (f, past.uid, PAST_MEETINGS);
  assert_meetings (f, "meet-chain-2@google.com", FUTURE_MEETINGS);
  assert_owned (f, past.uid, past.remote_id, past.link);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 2);
  half_clear (&past);
}
#define RENAMED 0
#define RENAMED_CANCELLED 1
#define GONE 2
/* A day either side of the third meeting's start (#76). */
#define WINDOW_QUERY "/instances?timeMin=2027-01-05T15%3A00%3A00Z&timeMax=2027-01-07T15%3A00%3A00Z&showDeleted=true"
/* #69: an occurrence's ID is derived, "<series>_<start>"; not found under
 * it, the series' instances tell. Google holds it under an ID of its own:
 * it is cancelled under that ID, telling the guest. Google lists it
 * cancelled there, or holds no meeting then: it counts as cancelled, and
 * nothing is sent. */
static void
meet_chain_occurrence_missing (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  g_autofree char *derived = g_strconcat (series.remote_id, "_20270106T150000Z", NULL);
  g_autofree char *named = g_strconcat (derived, "_r", NULL);
  if (variant == GONE)
    {
      /* Google's series was ended before its third meeting elsewhere; the
       * calendar has not synced that yet. */
      JsonObject *event = json_node_get_object (g_hash_table_lookup (f->google->events, series.remote_id));
      JsonArray *rules = json_array_new ();
      json_array_add_string_element (rules, "RRULE:FREQ=DAILY;COUNT=2");
      json_object_set_array_member (event, "recurrence", rules);
    }
  else
    f->google->occurrence_suffix = "_r";
  if (variant == RENAMED_CANCELLED)
    g_hash_table_add (f->google->cancelled, g_strdup (named));
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  remove_meeting (f, &series, 2, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("occurrence missing (%u): Google [%s]", variant, rest);
  g_autofree char *inspect = event_call ("GET", derived, "");
  g_autofree char *list = event_call ("GET", series.remote_id, "/instances?originalStart=2027-01-06T15%3A00%3A00Z&showDeleted=true");
  g_autofree char *inspect_named = event_call ("GET", named, "");
  g_autofree char *cancel_named = event_call ("DELETE", named, "?sendUpdates=all");
  /* Gone: none starts then, and none within a day is held but the second
   * meeting, a whole day before (#76). */
  g_autofree char *window = event_call ("GET", series.remote_id, WINDOW_QUERY);
  g_autofree char *expected = variant == RENAMED ? g_strjoin ("; ", OWNER_CHECK, inspect, list, inspect_named, cancel_named, NULL)
                            : variant == GONE    ? g_strjoin ("; ", OWNER_CHECK, inspect, list, window, NULL)
                                                 : g_strjoin ("; ", OWNER_CHECK, inspect, list, NULL);
  g_assert_cmpstr (rest, ==, expected);
  g_assert_cmpuint (f->google->instance_reads, ==, 1);
  g_assert_cmpuint (f->google->window_reads, ==, variant == GONE ? 1 : 0);
  g_assert_cmpuint (f->google->cancels, ==, variant == RENAMED ? 1 : 0);
  g_assert_cmpuint (f->google->deletes, ==, 0);
  if (variant == RENAMED)
    {
      GoogleCall *call = g_ptr_array_index (f->google->calls, f->google->calls->len - 1);
      g_assert_nonnull (call->if_match);
      g_assert_true (g_hash_table_contains (f->google->cancelled, named));
    }
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  assert_owned (f, series.uid, series.remote_id, series.link);
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  assert_settled (f, 2);
  half_clear (&series);
}
/* #76: the split's change of a meeting moving into the future series is
 * applied, and Google's reply to it is lost: the split's outcome is unknown.
 * Recovery finds it changed, by the calendar's read or by asking Google, and
 * finishes the split without changing it, or telling the guest, twice. */
static void
meet_chain_retry_split_amend (Fixture *f, gconstpointer data)
{
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  g_autofree char *rid = add_override (f, &past, 4);
  f->google->drop_exceptions = TRUE;
  g_autoptr (GcalEvent) original = occurrence (f, past.uid, 2);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Planning, later");
  gcal_event_settle_sequence (edited, original);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  guint writes = f->backend->writes->len;
  f->google->lose_reply_to = "PATCH";
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, original, edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_autofree char *split = calendar_calls (f, 0);
  g_test_message ("split amend: state %d, reason %d; Google [%s]", op->state, op->reason, split);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_cmpuint (f->google->amends, ==, 1);
  g_assert_cmpuint (f->google->patches, ==, 0);
  g_assert_null (f->google->lose_reply_to);
  g_clear_object (&handed_over);

  guint calls = f->google->calls->len;
  recover (f);
  g_autofree char *again = calendar_calls (f, calls);
  g_test_message ("retry split amend: Google [%s]", again);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", "meet-chain-2@google.com", "", NULL, NULL);
  g_assert_nonnull (future);
  g_autofree char *moved = g_strconcat (future->remote_id, "_", rid, NULL);
  g_autofree char *amend = event_call ("PATCH", moved, "?sendUpdates=all");
  g_assert_null (strstr (again, amend));
  g_assert_cmpuint (f->google->amends, ==, 1);
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_assert_cmpuint (f->google->inserts, ==, 2);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_null (strstr (eds, " meet-chain-2@google.com|"));
  assert_amended (f, rid);
  assert_meetings (f, past.uid, PAST_MEETINGS);
  assert_owned (f, past.uid, past.remote_id, past.link);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 2);
  half_clear (&past);
}
/* #76: the meeting @day days after the first of @series, changed to
 * @summary, as the manager hands it to the adapter: its own record, without
 * the rule, the organizer or the room, which Google sets. */
static ECalComponent *
amendment (Fixture *f, const Half *series, int day, const char *summary)
{
  g_autoptr (GcalEvent) meeting = occurrence (f, series->uid, day);
  ECalComponent *component = e_cal_component_clone (gcal_event_get_component (meeting));
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  const ICalPropertyKind kinds[] = { I_CAL_RRULE_PROPERTY, I_CAL_ORGANIZER_PROPERTY, I_CAL_STATUS_PROPERTY, I_CAL_X_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
    {
      ICalProperty *property;
      while ((property = i_cal_component_get_first_property (ical, kinds[i])))
        {
          i_cal_component_remove_property (ical, property);
          g_object_unref (property);
        }
    }
  i_cal_component_set_summary (ical, summary);
  return component;
}
/* #76: changes the meeting @rid of @series to @desired through the adapter;
 * its error, if any, in @error. */
static gboolean
amend_meeting (Fixture *f, const GcalConferenceResource *series, const char *rid, ECalComponent *desired, GError **error)
{
  g_autofree char *uuid = g_uuid_string_random ();
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_update_occurrence_async (GCAL_CONFERENCE_CALENDAR_SERVICE (f->meet), f->connection, "goa:123",
    gcal_calendar_get_source (f->calendar), series, rid, desired, uuid, NULL, done, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  return gcal_conference_calendar_service_update_occurrence_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (f->meet), result, error);
}
/* #76: one meeting of a Meet series changed through the Calendar API: read,
 * then PATCHed with sendUpdates=all. Asked again, Google holds it already:
 * nothing is sent twice. A time without a zone, or a meeting cancelled, is
 * a CONFLICT, and nothing is changed. */
static void
meet_chain_occurrence_amend (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  g_autoptr (GcalConferenceResource) room = gcal_conference_store_lookup_owned (f->store, "source", series.uid, "", NULL, NULL);
  g_assert_nonnull (room);
  g_autoptr (ECalComponent) moved = amendment (f, &series, 4, "Planning, moved");
  g_autofree char *instance = g_strconcat (series.remote_id, "_20270108T150000Z", NULL);
  g_autofree char *read = event_call ("GET", instance, "");
  g_autofree char *amend = event_call ("PATCH", instance, "?sendUpdates=all");

  guint calls = f->google->calls->len;
  g_autoptr (GError) floating = NULL;
  g_assert_false (amend_meeting (f, room, "20270108T150000", moved, &floating));
  g_assert_error (floating, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->google->calls->len, ==, calls);

  /* #77: a field Google cannot keep is refused before anything is sent,
   * the check behind it named beside the error. */
  {
    g_autoptr (ECalComponent) unkept = amendment (f, &series, 4, "Planning, moved");
    ICalProperty *property = i_cal_property_new_x ("kept");
    i_cal_property_set_x_name (property, "X-FIXTURE-FIELD");
    i_cal_component_take_property (e_cal_component_get_icalcomponent (unkept), property);
    g_autofree char *uuid = g_uuid_string_random ();
    GAsyncResult *pending = NULL;
    gcal_conference_calendar_service_update_occurrence_async (GCAL_CONFERENCE_CALENDAR_SERVICE (f->meet), f->connection, "goa:123",
      gcal_calendar_get_source (f->calendar), room, "20270108T150000Z", unkept, uuid, NULL, done, &pending);
    RUN_UNTIL (pending != NULL);
    g_autoptr (GAsyncResult) result = pending;
    g_autoptr (GError) refused = NULL;
    g_assert_false (gcal_conference_calendar_service_update_occurrence_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (f->meet), result, &refused));
    g_assert_error (refused, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
    g_assert_cmpint (gcal_conference_result_get_refusal (result, refused), ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
    g_assert_cmpuint (f->google->calls->len, ==, calls);
    g_assert_cmpuint (f->google->amends, ==, 0);
  }

  for (guint attempt = 0; attempt < 2; attempt++)
    {
      calls = f->google->calls->len;
      g_autoptr (GError) error = NULL;
      gboolean amended = amend_meeting (f, room, "20270108T150000Z", moved, &error);
      g_assert_no_error (error);
      g_assert_true (amended);
      g_autofree char *rest = calendar_calls (f, calls);
      g_test_message ("amend (%u): Google [%s]", attempt, rest);
      g_autofree char *expected = attempt ? g_strjoin ("; ", OWNER_CHECK, read, NULL) : g_strjoin ("; ", OWNER_CHECK, read, amend, NULL);
      g_assert_cmpstr (rest, ==, expected);
      g_assert_cmpuint (f->google->amends, ==, 1);
    }
  JsonNode *changes = g_hash_table_lookup (f->google->amended, instance);
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object (changes), "summary"), ==, "Planning, moved");
  g_assert_false (json_object_has_member (json_node_get_object (changes), "recurrence"));
  g_assert_false (json_object_has_member (json_node_get_object (changes), "conferenceData"));

  /* Cancelled: nothing to change. */
  g_autofree char *gone = g_strconcat (series.remote_id, "_20270109T150000Z", NULL);
  g_hash_table_add (f->google->cancelled, g_strdup (gone));
  g_autoptr (ECalComponent) later = amendment (f, &series, 5, "Planning, moved");
  calls = f->google->calls->len;
  g_autoptr (GError) cancelled = NULL;
  g_assert_false (amend_meeting (f, room, "20270109T150000Z", later, &cancelled));
  g_assert_error (cancelled, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("amend cancelled: Google [%s]", rest);
  g_assert_null (strstr (rest, "PATCH"));
  g_assert_cmpuint (f->google->amends, ==, 1);
  g_clear_object (&handed_amendment);
  half_clear (&series);
}
/* #76: the removal of the third meeting, This Event, through the manager:
 * the operation it leaves, and what was sent since @calls. */
static GcalConferenceOperation *
remove_third (Fixture *f, const Half *series, GError **error)
{
  g_autoptr (GcalEvent) third = occurrence (f, series->uid, 2);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, third, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  gboolean removed = gcal_conference_manager_remove_finish (f->manager, result, error);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  g_assert_true (!removed == (error && *error));
  return g_object_ref (g_ptr_array_index (journal, journal->len - 1));
}
/* #76: Google reads the series' zone otherwise than the calendar did, so its
 * meetings start an hour later. The third one is not found at the start
 * computed here, and none starts there; but one is held an hour from it,
 * which may be the meeting meant. Nothing is cancelled, and the removal
 * waits for the user: never a success that leaves the meeting live. */
static void
meet_chain_occurrence_near (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  JsonObject *event = json_node_get_object (g_hash_table_lookup (f->google->events, series.remote_id));
  JsonObject *start = json_object_get_object_member (event, "start");
  json_object_set_string_member (start, "dateTime", "2027-01-04T16:00:00Z");
  json_object_remove_member (start, "timeZone");
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = remove_third (f, &series, &error);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_autofree char *rest = calendar_calls (f, calls);
  g_test_message ("occurrence near: Google [%s]", rest);
  g_autofree char *derived = g_strconcat (series.remote_id, "_20270106T150000Z", NULL);
  g_autofree char *inspect = event_call ("GET", derived, "");
  g_autofree char *list = event_call ("GET", series.remote_id, "/instances?originalStart=2027-01-06T15%3A00%3A00Z&showDeleted=true");
  g_autofree char *window = event_call ("GET", series.remote_id, WINDOW_QUERY);
  g_autofree char *expected = g_strjoin ("; ", OWNER_CHECK, inspect, list, window, NULL);
  g_assert_cmpstr (rest, ==, expected);
  g_assert_cmpuint (f->google->cancels, ==, 0);
  g_assert_cmpuint (f->google->deletes, ==, 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_autofree char *eds = calendar_writes (f, writes);
  g_assert_cmpstr (eds, ==, "");
  g_assert_cmpuint (stored_records (f, series.uid), ==, 1);
  assert_owned (f, series.uid, series.remote_id, series.link);
  half_clear (&series);
}
/* #76: a meeting's time without a zone names no instant, so none of
 * Google's occurrences: refused before anything is sent, never counted as
 * cancelled. */
static void
meet_chain_occurrence_floating (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  g_autoptr (GcalConferenceResource) room = gcal_conference_store_lookup_owned (f->store, "source", series.uid, "", NULL, NULL);
  g_assert_nonnull (room);
  guint calls = f->google->calls->len;
  const char *occurrences[] = { "20270106T150000", "20270106T150000Z" };
  for (guint i = 0; i < G_N_ELEMENTS (occurrences); i++)
    {
      GAsyncResult *pending = NULL;
      gcal_conference_calendar_service_cancel_occurrence_async (GCAL_CONFERENCE_CALENDAR_SERVICE (f->meet), f->connection, "goa:123",
        gcal_calendar_get_source (f->calendar), room, occurrences[i], NULL, done, &pending);
      RUN_UNTIL (pending != NULL);
      g_autoptr (GAsyncResult) result = pending;
      g_autoptr (GError) error = NULL;
      gboolean cancelled = gcal_conference_calendar_service_remove_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (f->meet), result, &error);
      g_test_message ("occurrence %s: %s", occurrences[i], error ? error->message : "cancelled");
      if (i == 0)
        {
          g_assert_false (cancelled);
          g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
          g_assert_cmpuint (f->google->calls->len, ==, calls);
        }
      else
        {
          /* The same meeting in UTC is Google's own, and cancelled. */
          g_assert_no_error (error);
          g_assert_true (cancelled);
        }
    }
  g_assert_cmpuint (f->google->cancels, ==, 1);
  half_clear (&series);
}
/* #76: Google cancels the meeting it holds under an ID of its own (#69),
 * and its reply is lost. Asked again, the derived ID still misses, and the
 * series lists that meeting cancelled: never cancelled twice. */
static void
meet_chain_retry_retargeted (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  f->google->occurrence_suffix = "_r";
  f->google->lose_reply_to = "DELETE";
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = remove_third (f, &series, &error);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_cmpuint (f->google->cancels, ==, 1);
  g_assert_null (f->google->lose_reply_to);

  guint calls = f->google->calls->len;
  recover (f);
  g_autofree char *again = calendar_calls (f, calls);
  g_test_message ("retry retargeted: Google [%s]", again);
  g_autofree char *derived = g_strconcat (series.remote_id, "_20270106T150000Z", NULL);
  g_autofree char *inspect = event_call ("GET", derived, "");
  g_autofree char *list = event_call ("GET", series.remote_id, "/instances?originalStart=2027-01-06T15%3A00%3A00Z&showDeleted=true");
  g_autofree char *checked = g_strjoin ("; ", OWNER_CHECK, inspect, list, NULL);
  g_assert_cmpstr (again, ==, checked);
  g_assert_cmpuint (f->google->cancels, ==, 1);
  assert_meetings (f, series.uid, PAST_MEETINGS " 20270107T150000Z 20270108T150000Z 20270109T150000Z 20270110T150000Z 20270111T150000Z");
  g_assert_cmpuint (ownership_rows (f), ==, 1);
  assert_settled (f, 2);
  half_clear (&series);
}
/* #76: the split cancels a later meeting Google kept (#69), and Google's
 * reply to that cancel is lost: the split's outcome is unknown. Recovery
 * finds it cancelled, by the calendar's read or by asking Google, and
 * finishes the split without cancelling it twice. */
static void
meet_chain_retry_split_cancel (Fixture *f, gconstpointer data)
{
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  g_autofree char *rid = add_override (f, &past, 4);
  g_autoptr (GcalEvent) original = occurrence (f, past.uid, 2);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Planning, later");
  gcal_event_settle_sequence (edited, original);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  f->google->lose_reply_to = "DELETE";
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, original, edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_autofree char *split = calendar_calls (f, 0);
  g_test_message ("split cancel: state %d, reason %d; Google [%s]", op->state, op->reason, split);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_assert_cmpuint (f->google->cancels, ==, 1);
  g_assert_null (f->google->lose_reply_to);
  g_clear_object (&handed_over);

  guint calls = f->google->calls->len;
  recover (f);
  g_autofree char *again = calendar_calls (f, calls);
  g_test_message ("retry split cancel: Google [%s]", again);
  g_assert_null (strstr (again, "DELETE"));
  g_assert_cmpuint (f->google->cancels, ==, 1);
  g_assert_cmpuint (f->google->patches, ==, 1);
  g_assert_cmpuint (f->google->inserts, ==, 2);
  g_assert_cmpuint (stored_records (f, past.uid), ==, 1);
  assert_meetings (f, past.uid, PAST_MEETINGS);
  assert_meetings (f, "meet-chain-2@google.com", FUTURE_MEETINGS);
  assert_owned (f, past.uid, past.remote_id, past.link);
  g_assert_cmpuint (ownership_rows (f), ==, 2);
  assert_settled (f, 2);
  half_clear (&past);
}
/* #69: an owned event of another service that is its calendar event, as a
 * Teams event is, is deleted by the calendar's own write, as before #68:
 * the Calendar API path is Google Meet's alone. */
static void
meet_chain_remove_other_service (Fixture *f, gconstpointer data)
{
  Half series = { 0 };
  create_series (f, &series, COUNT_RULE);
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READWRITE, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload FROM ownership WHERE event_uid=?1 AND rid=''", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, series.uid, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
  g_assert_no_error (error);
  sqlite3_finalize (stmt);
  g_autoptr (GcalConferenceResource) room = gcal_conference_resource_deserialize (value, &error);
  g_assert_no_error (error);
  g_assert_true (room->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
  g_free (room->provider_id);
  room->provider_id = g_strdup ("teams");
  g_autoptr (GVariant) relabelled = gcal_conference_resource_serialize (room);
  g_autofree char *payload = g_variant_print (relabelled, TRUE);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "UPDATE ownership SET payload=?1 WHERE event_uid=?2 AND rid=''", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, payload, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, series.uid, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_DONE);
  g_assert_cmpint (sqlite3_changes (db), ==, 1);
  sqlite3_finalize (stmt);
  sqlite3_close (db);

  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (ECalComponent) copy = e_cal_component_clone (stored_master (f, series.uid));
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, copy, NULL);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, master, GCAL_RECURRENCE_MOD_ALL, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  gboolean removed = gcal_conference_manager_remove_finish (f->manager, result, &error);
  g_autofree char *rest = calendar_calls (f, calls);
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("other service: %s; Google [%s]; calendar [%s]", error ? error->message : "removed", rest, eds);
  describe (f);
  g_assert_no_error (error);
  g_assert_true (removed);
  g_assert_cmpstr (rest, ==, "");
  g_autofree char *written = g_strdup_printf ("REMOVE ALL %s|", series.uid);
  g_assert_cmpstr (eds, ==, written);
  g_assert_cmpuint (f->google->deletes, ==, 0);
  g_assert_cmpuint (stored_records (f, series.uid), ==, 0);
  g_assert_cmpuint (ownership_rows (f), ==, 0);
  assert_settled (f, 2);
  half_clear (&series);
}
static void
setup (Fixture *f, gconstpointer data)
{
  current = f;
  f->directory = g_dir_make_tmp ("calendar-meet-chain-XXXXXX", NULL);
  f->path = g_build_filename (f->directory, "conferences.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  f->unsynced = g_ptr_array_new_with_free_func (g_object_unref);
  f->unsynced_removals = g_ptr_array_new_with_free_func (g_free);
  f->unsynced_dropped = g_ptr_array_new_with_free_func (g_free);

  /* The Google account. */
  f->bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  g_assert_nonnull (f->bus);
  g_autoptr (GVariant) reply = g_dbus_connection_call_sync (f->bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                                                            g_variant_new ("(su)", "org.gnome.OnlineAccounts", 0), G_VARIANT_TYPE ("(u)"), 0, -1, NULL, NULL);
  g_assert_nonnull (reply);
  guint32 name_reply = 0;
  g_variant_get (reply, "(u)", &name_reply);
  g_assert_true (name_reply == 1 || name_reply == 4);
  const char *xml = "<node><interface name='org.freedesktop.DBus.ObjectManager'><method name='GetManagedObjects'><arg direction='out' type='a{oa{sa{sv}}}'/></method></interface>"
                    "<interface name='org.gnome.OnlineAccounts.OAuth2Based'><method name='GetAccessToken'><arg direction='out' type='s'/><arg direction='out' type='i'/></method></interface></node>";
  g_autoptr (GDBusNodeInfo) info = g_dbus_node_info_new_for_xml (xml, NULL);
  static const GDBusInterfaceVTable vtable = { .method_call = goa_method };
  f->root_id = g_dbus_connection_register_object (f->bus, "/org/gnome/OnlineAccounts", info->interfaces[0], &vtable, f, NULL, NULL);
  f->token_id = g_dbus_connection_register_object (f->bus, "/org/gnome/OnlineAccounts/Accounts/123", info->interfaces[1], &vtable, f, NULL, NULL);
  f->google = g_object_new (google_stub_get_type (), NULL);
  f->auth = gcal_conference_workstation_new (GCAL_CONFERENCE_HTTP (f->google), f->bus);
  GAsyncResult *pending = NULL;
  gcal_conference_workstation_connect_async (f->auth, "meet", "goa:123", CONNECTION_UUID, NULL, NULL, done, &pending);
  while (!pending)
    g_main_context_iteration (NULL, TRUE);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  f->connection = gcal_conference_workstation_connect_finish (f->auth, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (f->connection);
  g_assert_true (gcal_conference_store_put_workstation_connection (f->store, f->connection, "goa:123", NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "goa:123", CONNECTION_UUID, TRUE, NULL));

  /* Its calendar, the owner's primary one. */
  f->calendars = gcal_test_calendar_model_new ();
  f->calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  f->other = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  ESource *source = gcal_calendar_get_source (f->calendar);
  e_source_goa_set_account_id (e_source_get_extension (source, E_SOURCE_EXTENSION_GOA), "123");
  e_source_resource_set_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE), OWNER);
  f->sources = g_list_store_new (E_TYPE_SOURCE);
  g_list_store_append (f->sources, source);
  g_list_store_append (f->sources, gcal_calendar_get_source (f->other));
  f->backend = g_object_new (chain_backend_get_type (), NULL);
  f->calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", f->backend, NULL);
  GListStore *model = G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager));
  g_list_store_append (model, f->calendar);
  g_list_store_append (model, f->other);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  f->meet = GCAL_CONFERENCE_PROVIDER (gcal_conference_calendar_service_new ("meet", f->auth, TRUE));
  gcal_conference_manager_add_provider (f->manager, f->meet);

  f->application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (f->application));
  f->window = GTK_WINDOW (adw_window_new ());
  gtk_window_present (f->window);
  /* The connection's own identity check is not part of the chain. */
  g_ptr_array_set_size (f->google->calls, 0);
  f->google->identity_reads = 0;
}
static void
teardown (Fixture *f, gconstpointer data)
{
  gtk_window_destroy (f->window);
  while (pending_proxy_requests)
    g_main_context_iteration (NULL, TRUE);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_application_set_default (NULL);
  g_clear_object (&f->application);
  g_assert_null (recurrence_callback);
  g_clear_object (&handed_over);
  g_clear_pointer (&adapter_refusal, g_free);
  g_clear_object (&f->removal);
  g_clear_object (&f->manager);
  g_clear_object (&f->meet);
  g_clear_object (&f->calendar_manager);
  g_clear_object (&f->backend);
  g_clear_object (&f->timeline);
  g_clear_object (&f->calendar);
  g_clear_object (&f->other);
  g_clear_object (&f->sources);
  g_clear_object (&f->calendars);
  g_clear_object (&f->connection);
  g_clear_object (&f->store);
  g_clear_object (&f->auth);
  g_clear_object (&f->google);
  g_dbus_connection_unregister_object (f->bus, f->root_id);
  g_dbus_connection_unregister_object (f->bus, f->token_id);
  g_clear_object (&f->bus);
  g_clear_pointer (&f->unsynced, g_ptr_array_unref);
  g_clear_pointer (&f->unsynced_removals, g_ptr_array_unref);
  g_clear_pointer (&f->unsynced_dropped, g_ptr_array_unref);
  g_clear_pointer (&f->banner, g_free);
  gcal_test_calendar_transport_clear ();
  g_unlink (f->path);
  g_rmdir (f->directory);
  g_free (f->path);
  g_free (f->directory);
  current = NULL;
}

/* The Broadway test display can report one frame's timings twice, as
 * week-view-scroll and event-popover hit (tools/ci/known-failures.txt). That
 * warning is about the display, not the chain: only it is written without
 * aborting. Every other message goes to GLib's own writer, fatal as ever. */
static GLogWriterOutput
write_log (GLogLevelFlags level, const GLogField *fields, gsize n_fields, gpointer data)
{
  const char *domain = NULL, *message = NULL;
  for (gsize i = 0; i < n_fields; i++)
    {
      if (fields[i].length != -1)
        continue;
      if (g_str_equal (fields[i].key, "GLIB_DOMAIN"))
        domain = fields[i].value;
      else if (g_str_equal (fields[i].key, "MESSAGE"))
        message = fields[i].value;
    }
  if (g_strcmp0 (domain, "Gdk") == 0 && message && g_str_has_prefix (message, "Duplicate call to gdk_frame_timings_submitted()"))
    return g_log_writer_standard_streams (level & ~G_LOG_FLAG_FATAL, fields, n_fields, data);
  return g_log_writer_default (level, fields, n_fields, data);
}

/* Retry of an operation waiting in Needs Attention. */
static void
retry (Fixture *f, const char *uuid)
{
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_manager_retry_async (f->manager, uuid, NULL, done, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, &error));
  g_assert_no_error (error);
}
#define ELSEWHERE "Room 2"
/* A split of a Meet series: once Google wrote the future series, and before
 * it ends the past one, the series moves to another room elsewhere, on Google
 * and in the calendar (#79). The split keeps that edit and carries it into
 * the future series through the Calendar API with sendUpdates=all, which
 * tells the guests, never written to the calendar alone. With @data, Google's
 * reply to that carry is lost: the split waits as unknown, and Retry finds
 * Google holding the carry, never sending it (or telling the guests) twice. */
static void
meet_chain_split_carry (Fixture *f, gconstpointer data)
{
  gboolean lost = GPOINTER_TO_UINT (data);
  Half past = { 0 };
  create_series (f, &past, COUNT_RULE);
  guint calls = f->google->calls->len, writes = f->backend->writes->len;
  g_autoptr (GcalEvent) original = occurrence (f, past.uid, 2);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Planning, later");
  gcal_event_settle_sequence (edited, original);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  f->google->edit_id = past.remote_id;
  f->google->edit_uid = past.uid;
  f->google->edit_location = ELSEWHERE;
  if (lost)
    f->google->lose_reply_to = "PATCH";
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, original, edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, on_inserted, &pending);
  RUN_UNTIL (pending != NULL);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_autofree char *sent = calendar_calls (f, calls);
  g_autofree char *eds = calendar_writes (f, writes);
  g_test_message ("carry%s: %s, state %d, reason %d; Google [%s]; calendar [%s]", lost ? " lost" : "",
                  error ? error->message : "no error", op ? (int) op->state : -1, op ? (int) op->reason : -1, sent, eds);
  g_clear_object (&handed_over);
  g_assert_no_error (error);
  g_assert_nonnull (op);
  g_assert_null (f->google->edit_id);
  g_autoptr (GPtrArray) journal = journaled_operations (f);
  GcalConferenceOperation *split = g_ptr_array_index (journal, 1);
  g_assert_nonnull (split->resource);
  const char *future = split->resource->remote_id;
  g_autofree char *inspect = event_call ("GET", future, "");
  g_autofree char *carry = event_call ("PATCH", future, "?conferenceDataVersion=1&sendUpdates=all");
  g_autofree char *carried = g_strjoin ("; ", OWNER_CHECK, INSERT, OWNER_CHECK, inspect, carry, NULL);
  g_autofree char *ended = split_calls (&past);
  g_autofree char *rest = g_strjoin ("; ", carried, ended + strlen (OWNER_CHECK "; " INSERT "; "), NULL);
  /* The carry is Google's: what it sets, guarded by the series' etag. */
  GoogleCall *patch = g_ptr_array_index (f->google->calls, calls + 4);
  g_assert_cmpstr (patch->method, ==, "PATCH");
  g_assert_nonnull (patch->if_match);
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object (patch->body), "location"), ==, ELSEWHERE);
  g_assert_null (strstr (eds, " meet-chain-2@google.com|"));
  if (lost)
    {
      g_assert_cmpstr (sent, ==, carried);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_null (f->google->lose_reply_to);
      g_assert_cmpuint (f->google->patches, ==, 1);
      calls = f->google->calls->len;
      retry (f, op->uuid);
      g_autofree char *again = calendar_calls (f, calls);
      g_test_message ("carry retried: Google [%s]", again);
      /* Read, found holding the carry, and never sent again. */
      g_autofree char *checked = g_strjoin ("; ", OWNER_CHECK, inspect, ended + strlen (OWNER_CHECK "; " INSERT "; "), NULL);
      g_assert_cmpstr (again, ==, checked);
    }
  else
    g_assert_cmpstr (sent, ==, rest);
  g_free (eds); eds = calendar_writes (f, writes);
  g_assert_null (strstr (eds, " meet-chain-2@google.com|"));
  g_assert_cmpuint (f->google->patches, ==, 2);
  assert_meetings (f, past.uid, PAST_MEETINGS);
  assert_meetings (f, "meet-chain-2@google.com", FUTURE_MEETINGS);
  g_assert_cmpstr (i_cal_component_get_location (e_cal_component_get_icalcomponent (stored_master (f, past.uid))), ==, ELSEWHERE);
  g_assert_cmpstr (i_cal_component_get_location (e_cal_component_get_icalcomponent (stored_master (f, "meet-chain-2@google.com"))), ==, ELSEWHERE);
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object (g_hash_table_lookup (f->google->events, future)), "location"), ==, ELSEWHERE);
  assert_settled (f, 2);
  half_clear (&past);
}

int
main (int argc, char **argv)
{
  g_log_set_writer_func (write_log, NULL, NULL);
  gtk_test_init (&argc, &argv, NULL);
  /* As in the editor's tests: no frame-clock animation or blinking cursor to
   * race the dialog's banner and closing. */
  g_object_set (gtk_settings_get_default (), "gtk-cursor-blink", FALSE, "gtk-enable-animations", FALSE, NULL);
  /* Series A deletes the past half first, series B the future half. */
  g_test_add ("/meet-chain/count/series-a", Fixture, GUINT_TO_POINTER (0), setup, meet_chain, teardown);
  g_test_add ("/meet-chain/count/series-b", Fixture, GUINT_TO_POINTER (FUTURE_FIRST), setup, meet_chain, teardown);
  g_test_add ("/meet-chain/until/series-a", Fixture, GUINT_TO_POINTER (UNTIL), setup, meet_chain, teardown);
  g_test_add ("/meet-chain/until/series-b", Fixture, GUINT_TO_POINTER (UNTIL | FUTURE_FIRST), setup, meet_chain, teardown);
  g_test_add ("/meet-chain/scope/this-or-all-events", Fixture, NULL, setup, meet_chain_scopes, teardown);
  g_test_add ("/meet-chain/scope/own-room", Fixture, NULL, setup, meet_chain_own_room, teardown);
  g_test_add ("/meet-chain/insert/properties", Fixture, NULL, setup, meet_chain_insert_properties, teardown);
  g_test_add ("/meet-chain/split/refused", Fixture, NULL, setup, meet_chain_split_refused, teardown);
  g_test_add ("/meet-chain/split/insert-refused", Fixture, GUINT_TO_POINTER (400), setup, meet_chain_split_answered, teardown);
  g_test_add ("/meet-chain/split/insert-unknown", Fixture, GUINT_TO_POINTER (503), setup, meet_chain_split_answered, teardown);
  g_test_add ("/meet-chain/retry/delete", Fixture, NULL, setup, meet_chain_retry_delete, teardown);
  g_test_add ("/meet-chain/retry/truncate", Fixture, NULL, setup, meet_chain_retry_truncate, teardown);
  g_test_add ("/meet-chain/retry/cancel-one", Fixture, NULL, setup, meet_chain_retry_cancel_one, teardown);
  g_test_add ("/meet-chain/remove/this-event", Fixture, NULL, setup, meet_chain_remove_one, teardown);
  g_test_add ("/meet-chain/remove/own-room", Fixture, NULL, setup, meet_chain_remove_own_room, teardown);
  g_test_add ("/meet-chain/remove/this-and-future/count", Fixture, GUINT_TO_POINTER (FALSE), setup, meet_chain_remove_future, teardown);
  g_test_add ("/meet-chain/remove/this-and-future/until", Fixture, GUINT_TO_POINTER (TRUE), setup, meet_chain_remove_future, teardown);
  g_test_add ("/meet-chain/split/override-kept", Fixture, GUINT_TO_POINTER (KEEP_OVERRIDE), setup, meet_chain_split_override, teardown);
  g_test_add ("/meet-chain/split/override-dropped", Fixture, GUINT_TO_POINTER (DROP_OVERRIDE), setup, meet_chain_split_override, teardown);
  g_test_add ("/meet-chain/occurrence/renamed", Fixture, GUINT_TO_POINTER (RENAMED), setup, meet_chain_occurrence_missing, teardown);
  g_test_add ("/meet-chain/occurrence/renamed-cancelled", Fixture, GUINT_TO_POINTER (RENAMED_CANCELLED), setup, meet_chain_occurrence_missing, teardown);
  g_test_add ("/meet-chain/occurrence/gone", Fixture, GUINT_TO_POINTER (GONE), setup, meet_chain_occurrence_missing, teardown);
  g_test_add ("/meet-chain/occurrence/near", Fixture, NULL, setup, meet_chain_occurrence_near, teardown);
  g_test_add ("/meet-chain/occurrence/floating", Fixture, NULL, setup, meet_chain_occurrence_floating, teardown);
  g_test_add ("/meet-chain/retry/retargeted", Fixture, NULL, setup, meet_chain_retry_retargeted, teardown);
  g_test_add ("/meet-chain/retry/split-cancel", Fixture, NULL, setup, meet_chain_retry_split_cancel, teardown);
  g_test_add ("/meet-chain/retry/split-amend", Fixture, NULL, setup, meet_chain_retry_split_amend, teardown);
  g_test_add ("/meet-chain/split/carry", Fixture, GUINT_TO_POINTER (0), setup, meet_chain_split_carry, teardown);
  g_test_add ("/meet-chain/retry/split-carry", Fixture, GUINT_TO_POINTER (1), setup, meet_chain_split_carry, teardown);
  g_test_add ("/meet-chain/occurrence/amend", Fixture, NULL, setup, meet_chain_occurrence_amend, teardown);
  g_test_add ("/meet-chain/remove/other-service", Fixture, NULL, setup, meet_chain_remove_other_service, teardown);
  return g_test_run ();
}
