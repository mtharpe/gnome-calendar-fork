/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-calendar-payload.h"
#include <json-glib/json-glib.h>
#include <libical/ical.h>

/* Calendar event contracts (no standalone meeting resource is created):
 * https://developers.google.com/workspace/calendar/api/v3/reference/events
 * https://developers.google.com/workspace/calendar/api/v3/reference/calendarList/get
 * https://learn.microsoft.com/en-us/graph/api/resources/calendar?view=graph-rest-1.0
 * https://learn.microsoft.com/en-us/graph/api/event-update?view=graph-rest-1.0
 */

/* Kept independent of the UI event header; this is the shared public-link
 * validator, implemented by gcal-conference-event.c. */
gboolean gcal_conference_event_validate_join_uri (const char *, const char *);
struct _GcalConferenceCalendarService
{
  GObject parent_instance;
  char *provider;
  GcalConferenceWorkstation *auth;
  gboolean enabled;
};
static void provider_init (GcalConferenceProviderInterface *iface);
G_DEFINE_FINAL_TYPE_WITH_CODE (GcalConferenceCalendarService, gcal_conference_calendar_service, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, provider_init))

typedef enum
{
  CALENDAR,
  LOOKUP,
  INSPECT,
  MUTATE,
  POLL,
  /* The series' occurrences at one start, to tell what a miss means (#69). */
  INSTANCES,
  /* And within a day of it, when none started there (#76). */
  WINDOW
} Stage;
typedef struct
{
  GcalConferenceConnection *connection;
  char *account, *calendar, *base, *event_uri, *uuid, *event_id, *uid;
  /* Cancelling one occurrence: the series' own event ID (#68), and the
   * occurrence's start, as given (#69). */
  char *series_id, *occurrence;
  GBytes *payload, *before;
  GcalConferenceResource *previous;
  Stage stage;
  gboolean creating, deleting, mutated, reconciling, series, original_series;
  /* The occurrence was found under an ID of Google's own (#69). */
  gboolean retargeted;
  /* Changing one occurrence of the series @series_id (#76). */
  gboolean amending;
  guint polls;
} Call;
static void send_request (GTask *, const char *, const char *, GBytes *, const char *, Stage);
static void
reject (GTask *task, GcalConferenceError code, const char *message)
{
  g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, code, "%s", message);
}
/* The event cannot be sent without losing part of it: refused before any
 * request, the check named beside the error (#77). */
static void
reject_payload (GTask *task, const GError *error)
{
  gcal_conference_task_set_refusal (task, gcal_conference_calendar_payload_get_refusal (error));
  reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, error->message);
}
static void
call_free (Call *c)
{
  g_clear_object (&c->connection);
  g_free (c->account);
  g_free (c->calendar);
  g_free (c->base);
  g_free (c->event_uri);
  g_free (c->uuid);
  g_free (c->event_id);
  g_free (c->uid);
  g_free (c->series_id);
  g_free (c->occurrence);
  g_clear_pointer (&c->payload, g_bytes_unref);
  g_clear_pointer (&c->before, g_bytes_unref);
  g_clear_pointer (&c->previous, gcal_conference_resource_free);
  g_free (c);
}
void
gcal_conference_calendar_receipt_free (GcalConferenceCalendarReceipt *r)
{
  if (r)
    {
      gcal_conference_resource_free (r->resource);
      g_free (r->event_uid);
      g_free (r);
    }
}
GcalConferenceCalendarReceipt *
gcal_conference_calendar_receipt_copy (const GcalConferenceCalendarReceipt *r)
{
  if (!r)
    return NULL;
  GcalConferenceCalendarReceipt *copy = g_new0 (GcalConferenceCalendarReceipt, 1);
  copy->resource = gcal_conference_resource_copy (r->resource);
  copy->event_uid = g_strdup (r->event_uid);
  return copy;
}
static const char *
get_id (GcalConferenceProvider *p)
{
  return GCAL_CONFERENCE_CALENDAR_SERVICE (p)->provider;
}
static GcalConferenceCapabilities
get_caps (GcalConferenceProvider *p)
{
  GcalConferenceCalendarService *self = GCAL_CONFERENCE_CALENDAR_SERVICE (p);
  return self->enabled ? GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE |
                         GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT |
                         (g_str_equal (self->provider, "meet") ? GCAL_CONFERENCE_CAPABILITY_SERIES_LINK : 0) : 0;
}
static void
provider_init (GcalConferenceProviderInterface *iface)
{
  iface->get_id = get_id;
  iface->get_capabilities = get_caps;
}
static void
finalize (GObject *object)
{
  GcalConferenceCalendarService *s = GCAL_CONFERENCE_CALENDAR_SERVICE (object);
  g_free (s->provider);
  g_clear_object (&s->auth);
  G_OBJECT_CLASS (gcal_conference_calendar_service_parent_class)->finalize (object);
}
static void
gcal_conference_calendar_service_class_init (GcalConferenceCalendarServiceClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}
static void
gcal_conference_calendar_service_init (GcalConferenceCalendarService *self)
{
  (void) self;
}
GcalConferenceCalendarService *
gcal_conference_calendar_service_new (const char *provider, GcalConferenceWorkstation *auth, gboolean enabled)
{
  g_return_val_if_fail (g_strcmp0 (provider, "meet") == 0 || g_strcmp0 (provider, "teams") == 0, NULL);
  g_return_val_if_fail (GCAL_IS_CONFERENCE_WORKSTATION (auth), NULL);
  GcalConferenceCalendarService *self = g_object_new (GCAL_TYPE_CONFERENCE_CALENDAR_SERVICE, NULL);
  self->provider = g_strdup (provider);
  self->auth = g_object_ref (auth);
  self->enabled = enabled;
  return self;
}
GcalConferenceWorkstation *
gcal_conference_calendar_service_get_auth (GcalConferenceCalendarService *self)
{
  return self->auth;
}
static const char *
string (JsonObject *o, const char *key)
{
  JsonNode *n = o ? json_object_get_member (o, key) : NULL;
  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_STRING ? json_node_get_string (n) : NULL;
}
static JsonObject *
object (JsonObject *o, const char *key)
{
  JsonNode *n = o ? json_object_get_member (o, key) : NULL;
  return n && JSON_NODE_HOLDS_OBJECT (n) ? json_node_get_object (n) : NULL;
}
static gboolean
boolean (JsonObject *o, const char *key)
{
  JsonNode *n = o ? json_object_get_member (o, key) : NULL;
  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_BOOLEAN && json_node_get_boolean (n);
}
static JsonObject *
parse_bytes (GBytes *body, JsonParser *parser)
{
  if (!body)
    return NULL;
  gsize n;
  const char *s = g_bytes_get_data (body, &n);
  if (n > 1024 * 1024 || !json_parser_load_from_data (parser, s, n, NULL))
    return NULL;
  JsonNode *root = json_parser_get_root (parser);
  return root && JSON_NODE_HOLDS_OBJECT (root) ? json_node_get_object (root) : NULL;
}
static gboolean
valid_path_segment (const char *id)
{
  if (!id || !*id || g_str_equal (id, ".") || g_str_equal (id, ".."))
    return FALSE;
  for (const unsigned char *p = (const unsigned char *) id; *p; p++)
    if (*p < 0x20 || *p == 0x7f || *p == '/' || *p == '?' || *p == '#')
      return FALSE;
  return TRUE;
}
static gboolean
is_google (GTask *task)
{
  return g_str_equal (GCAL_CONFERENCE_CALENDAR_SERVICE (g_task_get_source_object (task))->provider, "meet");
}
static gboolean
scope_matches (GTask *task, JsonObject *event, gboolean expected_series)
{
  const char *forbidden_google[] = {"recurringEventId", "originalStartTime"};
  const char *forbidden_graph[] = {"seriesMasterId"};
  const char **forbidden = is_google (task) ? forbidden_google : forbidden_graph;
  guint length = is_google (task) ? G_N_ELEMENTS (forbidden_google) : G_N_ELEMENTS (forbidden_graph);
  for (guint i = 0; i < length; i++)
    {
      JsonNode *node = json_object_get_member (event, forbidden[i]);
      if (node && !JSON_NODE_HOLDS_NULL (node)) return FALSE;
    }
  JsonNode *recurrence = json_object_get_member (event, "recurrence");
  if (recurrence && !JSON_NODE_HOLDS_NULL (recurrence) && !JSON_NODE_HOLDS_ARRAY (recurrence))
    return FALSE;
  gboolean series = recurrence && JSON_NODE_HOLDS_ARRAY (recurrence) && json_array_get_length (json_node_get_array (recurrence)) > 0;
  if (series != expected_series || (series && !is_google (task))) return FALSE;
  if (series)
    for (guint i = 0; i < json_array_get_length (json_node_get_array (recurrence)); i++)
      {
        JsonNode *rule = json_array_get_element (json_node_get_array (recurrence), i);
        if (!JSON_NODE_HOLDS_VALUE (rule) || json_node_get_value_type (rule) != G_TYPE_STRING ||
            !*json_node_get_string (rule)) return FALSE;
      }
  return is_google (task) || g_strcmp0 (string (event, "type"), "singleInstance") == 0;
}
static gboolean
preserve_google_attendee_metadata (Call *call, JsonObject *server)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *payload = parse_bytes (call->payload, parser);
  if (!payload) return FALSE;
  JsonNode *requested_node = json_object_get_member (payload, "attendees");
  if (!requested_node) return TRUE; /* An unchanged array is omitted entirely. */
  JsonNode *old_node = json_object_get_member (server, "attendees");
  if (!old_node || JSON_NODE_HOLDS_NULL (old_node)) return TRUE;
  if (!JSON_NODE_HOLDS_ARRAY (requested_node) || !JSON_NODE_HOLDS_ARRAY (old_node) || boolean (server, "attendeesOmitted")) return FALSE;
  JsonArray *requested = json_node_get_array (requested_node), *old = json_node_get_array (old_node);
  const char *known[] = {"email", "displayName", "optional", "resource", "responseStatus", "comment", "additionalGuests", "id", "self", "organizer", NULL};
  for (guint i = 0; i < json_array_get_length (requested); i++)
    {
      JsonNode *person_node = json_array_get_element (requested, i);
      if (!JSON_NODE_HOLDS_OBJECT (person_node)) return FALSE;
      JsonObject *person = json_node_get_object (person_node);
      const char *email = string (person, "email");
      if (!email) return FALSE;
      for (guint j = 0; j < json_array_get_length (old); j++)
        {
          JsonNode *entry = json_array_get_element (old, j);
          if (!JSON_NODE_HOLDS_OBJECT (entry)) return FALSE;
          JsonObject *previous = json_node_get_object (entry);
          const char *address = string (previous, "email");
          if (!address) return FALSE;
          if (g_ascii_strcasecmp (email, address)) continue;
          g_autoptr (GList) keys = json_object_get_members (previous);
          for (GList *key = keys; key; key = key->next)
            if (!g_strv_contains (known, key->data)) return FALSE;
          const char *preserve[] = {"comment", "additionalGuests"};
          for (guint k = 0; k < G_N_ELEMENTS (preserve); k++)
            {
              JsonNode *value = json_object_get_member (previous, preserve[k]);
              if (value) json_object_set_member (person, preserve[k], json_node_copy (value));
            }
        }
    }
  g_autofree char *json = json_to_string (json_parser_get_root (parser), FALSE);
  g_bytes_unref (call->payload);
  call->payload = g_bytes_new (json, strlen (json));
  return TRUE;
}
static gboolean
owned_event (GTask *task, JsonObject *event)
{
  Call *c = g_task_get_task_data (task);
  JsonObject *organizer = object (event, "organizer");
  if (is_google (task))
    return boolean (organizer, "self");
  const char *address = string (object (organizer, "emailAddress"), "address");
  const char *email = gcal_conference_connection_get_email (c->connection);
  return address && email && *email && !g_ascii_strcasecmp (address, email) && boolean (event, "isOrganizer");
}
static const char *
join_uri (GTask *task, JsonObject *event)
{
  if (!is_google (task))
    return boolean (event, "isOnlineMeeting") ? string (object (event, "onlineMeeting"), "joinUrl") : NULL;
  const char *uri = string (event, "hangoutLink");
  if (uri)
    return uri;
  JsonObject *conference = object (event, "conferenceData");
  JsonNode *node = conference ? json_object_get_member (conference, "entryPoints") : NULL;
  if (node && JSON_NODE_HOLDS_ARRAY (node))
    {
      JsonArray *entries = json_node_get_array (node);
      for (guint i = 0; i < json_array_get_length (entries); i++)
        {
          JsonNode *entry = json_array_get_element (entries, i);
          if (JSON_NODE_HOLDS_OBJECT (entry))
            {
              JsonObject *o = json_node_get_object (entry);
              if (g_strcmp0 (string (o, "entryPointType"), "video") == 0)
                return string (o, "uri");
            }
        }
    }
  return NULL;
}
/* Compare precisely the writable projection produced from the original ICS.
 * Extra server fields are irrelevant, but every represented field must agree.
 * Conservative differences abort rather than overwriting a concurrent change. */
static gboolean
default_member (const char *key, JsonNode *expected, JsonObject *actual)
{
  if (JSON_NODE_HOLDS_ARRAY (expected) && json_array_get_length (json_node_get_array (expected)) == 0)
    return g_str_equal (key, "attendees") || g_str_equal (key, "overrides") || g_str_equal (key, "recurrence");
  if (!JSON_NODE_HOLDS_VALUE (expected))
    return FALSE;
  if (json_node_get_value_type (expected) == G_TYPE_BOOLEAN)
    return !json_node_get_boolean (expected) && (g_str_equal (key, "optional") || g_str_equal (key, "resource"));
  if (json_node_get_value_type (expected) != G_TYPE_STRING)
    return FALSE;
  const char *v = json_node_get_string (expected);
  if (!*v)
    return TRUE;
  if ((g_str_equal (key, "visibility") && g_str_equal (v, "default")) ||
      (g_str_equal (key, "transparency") && g_str_equal (v, "opaque")) ||
      (g_str_equal (key, "responseStatus") && g_str_equal (v, "needsAction")))
    return TRUE;
  const char *stamp = string (actual, "dateTime");
  return g_str_equal (key, "timeZone") && g_str_equal (v, "UTC") && stamp &&
         (g_str_has_suffix (stamp, "Z") || g_str_has_suffix (stamp, "+00:00"));
}
static gboolean
equal_time (JsonObject *expected, JsonObject *actual)
{
  const char *es = string (expected, "dateTime"), *as = string (actual, "dateTime");
  if (!es || !as)
    return FALSE;
  const char *ez = string (expected, "timeZone"), *az = string (actual, "timeZone");
  g_autoptr (GTimeZone) etz = g_time_zone_new_identifier (ez ? ez : "UTC");
  g_autoptr (GTimeZone) atz = g_time_zone_new_identifier (az ? az : "UTC");
  if (!etz || !atz)
    return FALSE;
  g_autoptr (GDateTime) et = g_date_time_new_from_iso8601 (es, etz);
  g_autoptr (GDateTime) at = g_date_time_new_from_iso8601 (as, atz);
  return et && at && g_date_time_equal (et, at);
}
static gboolean
subset (JsonNode *expected, JsonNode *actual)
{
  if (!expected || !actual)
    return FALSE;
  if (JSON_NODE_HOLDS_OBJECT (expected) && JSON_NODE_HOLDS_OBJECT (actual))
    {
      JsonObject *e = json_node_get_object (expected), *a = json_node_get_object (actual);
      GList *keys = json_object_get_members (e);
      gboolean same = TRUE;
      for (GList *l = keys; l && same; l = l->next)
        {
          JsonNode *en = json_object_get_member (e, l->data), *an = json_object_get_member (a, l->data);
          if (g_str_equal (l->data, "dateTime"))
            same = equal_time (e, a);
          else
            same = an ? subset (en, an) : default_member (l->data, en, a);
        }
      g_list_free (keys);
      return same;
    }
  if (JSON_NODE_HOLDS_ARRAY (expected) && JSON_NODE_HOLDS_ARRAY (actual))
    {
      JsonArray *e = json_node_get_array (expected), *a = json_node_get_array (actual);
      if (json_array_get_length (e) != json_array_get_length (a))
        return FALSE;
      for (guint i = 0; i < json_array_get_length (e); i++)
        if (!subset (json_array_get_element (e, i), json_array_get_element (a, i)))
          return FALSE;
      return TRUE;
    }
  return json_node_equal (expected, actual);
}
static gboolean
holds (GBytes *snapshot, JsonObject *event)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *expected = snapshot ? parse_bytes (snapshot, parser) : NULL;
  if (!expected)
    return FALSE;
  /* APIs omit default-valued members. Add only documented equivalent defaults. */
  g_autoptr (JsonNode) actual_node = json_node_new (JSON_NODE_OBJECT);
  json_node_set_object (actual_node, event);
  JsonNode *expected_node = json_parser_get_root (parser);
  return subset (expected_node, actual_node);
}
/* An occurrence of the series @series_id, as Google lists it: never a series. */
static gboolean
occurrence_of (JsonObject *event, const char *series_id)
{
  JsonNode *recurrence = json_object_get_member (event, "recurrence");
  return !g_strcmp0 (string (event, "recurringEventId"), series_id) && object (event, "originalStartTime") &&
         (!recurrence || JSON_NODE_HOLDS_NULL (recurrence));
}
/* Whether @event, an occurrence, was first planned to start at @occurrence
 * (a UTC time or a date, as cancel_occurrence takes it). */
static gboolean
starts_at (JsonObject *event, const char *occurrence)
{
  JsonObject *original = object (event, "originalStartTime");
  if (strlen (occurrence) == 8)
    {
      g_autofree char *date = g_strdup_printf ("%.4s-%.2s-%.2s", occurrence, occurrence + 4, occurrence + 6);
      return !g_strcmp0 (string (original, "date"), date);
    }
  const char *text = string (original, "dateTime");
  g_autoptr (GDateTime) at = text ? g_date_time_new_from_iso8601 (text, NULL) : NULL;
  g_autoptr (GDateTime) expected = g_date_time_new_from_iso8601 (occurrence, NULL);
  return at && expected && g_date_time_equal (at, expected);
}
/* Google's instances of the series that first started at the occurrence's
 * start, cancelled ones too: an occurrence's ID is derived, so a miss
 * under it proves nothing by itself (#69). */
static void
list_instances (GTask *task)
{
  Call *c = g_task_get_task_data (task);
  const char *o = c->occurrence;
  g_autofree char *start = strlen (o) == 8 ? g_strdup_printf ("%.4s-%.2s-%.2s", o, o + 4, o + 6)
                                           : g_strdup_printf ("%.4s-%.2s-%.2sT%.2s:%.2s:%.2sZ", o, o + 4, o + 6, o + 9, o + 11, o + 13);
  g_autofree char *series = g_uri_escape_string (c->series_id, NULL, FALSE);
  g_autofree char *at = g_uri_escape_string (start, NULL, FALSE);
  g_autofree char *uri = g_strdup_printf ("%s/events/%s/instances?originalStart=%s&showDeleted=true", c->base, series, at);
  send_request (task, "GET", uri, NULL, NULL, INSTANCES);
}
/* The series' instances within a day either side of the occurrence's start,
 * cancelled ones too (#76). */
static void
list_window (GTask *task)
{
  Call *c = g_task_get_task_data (task);
  g_autoptr (GDateTime) at = g_date_time_new_from_iso8601 (c->occurrence, NULL);
  if (!at)
    {
      reject (task, c->mutated ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_CONFLICT, "The occurrence could not be identified");
      return;
    }
  g_autoptr (GDateTime) from = g_date_time_add_days (at, -1);
  g_autoptr (GDateTime) to = g_date_time_add_days (at, 1);
  g_autofree char *min = g_date_time_format (from, "%Y-%m-%dT%H:%M:%SZ");
  g_autofree char *max = g_date_time_format (to, "%Y-%m-%dT%H:%M:%SZ");
  g_autofree char *series = g_uri_escape_string (c->series_id, NULL, FALSE);
  g_autofree char *escaped_min = g_uri_escape_string (min, NULL, FALSE);
  g_autofree char *escaped_max = g_uri_escape_string (max, NULL, FALSE);
  g_autofree char *uri = g_strdup_printf ("%s/events/%s/instances?timeMin=%s&timeMax=%s&showDeleted=true", c->base, series, escaped_min, escaped_max);
  send_request (task, "GET", uri, NULL, NULL, WINDOW);
}
/* None of the series' meetings started at the occurrence's start, which was
 * computed here: if Google reads the event's zone otherwise, the meeting
 * meant starts elsewhere (#76). One still held less than a day from it may be
 * that meeting: the occurrence cannot be told, and nothing is cancelled.
 * Meetings a whole day or more away, and cancelled ones, are not it. */
static void
on_window (GTask *task, JsonObject *list)
{
  Call *c = g_task_get_task_data (task);
  JsonNode *items = list ? json_object_get_member (list, "items") : NULL;
  if (!items || !JSON_NODE_HOLDS_ARRAY (items))
    {
      reject (task, c->mutated ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, "The calendar returned an invalid response");
      return;
    }
  g_autoptr (GDateTime) expected = g_date_time_new_from_iso8601 (c->occurrence, NULL);
  gboolean near = !expected || json_object_has_member (list, "nextPageToken");
  JsonArray *array = json_node_get_array (items);
  for (guint i = 0; !near && i < json_array_get_length (array); i++)
    {
      JsonNode *item = json_array_get_element (array, i);
      JsonObject *event = JSON_NODE_HOLDS_OBJECT (item) ? json_node_get_object (item) : NULL;
      if (!event || !occurrence_of (event, c->series_id) || !g_strcmp0 (string (event, "status"), "cancelled"))
        continue;
      const char *text = string (object (event, "originalStartTime"), "dateTime");
      g_autoptr (GDateTime) at = text ? g_date_time_new_from_iso8601 (text, NULL) : NULL;
      GTimeSpan gap = at ? g_date_time_difference (at, expected) : 0;
      near = !at || (gap < G_TIME_SPAN_DAY && gap > -G_TIME_SPAN_DAY);
    }
  if (near)
    {
      reject (task, c->mutated ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_CONFLICT,
              "The occurrence could not be identified: a meeting of the series near it is still held");
      return;
    }
  g_task_return_boolean (task, TRUE);
}
/* What the series says of the occurrence: cancelled is cancelled; one held
 * under another ID is read and cancelled under that ID, once. None starting
 * there: a date is cancelled, a time asks what is held within a day (#76).
 * One to change is read under that ID too; cancelled, or none, is a
 * CONFLICT (#76). */
static void
on_instances (GTask *task, JsonObject *list)
{
  Call *c = g_task_get_task_data (task);
  JsonNode *items = list ? json_object_get_member (list, "items") : NULL;
  if (!items || !JSON_NODE_HOLDS_ARRAY (items))
    {
      reject (task, c->mutated ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, "The calendar returned an invalid response");
      return;
    }
  JsonArray *array = json_node_get_array (items);
  JsonObject *held = NULL;
  for (guint i = 0; i < json_array_get_length (array); i++)
    {
      JsonNode *item = json_array_get_element (array, i);
      JsonObject *event = JSON_NODE_HOLDS_OBJECT (item) ? json_node_get_object (item) : NULL;
      if (!event || !occurrence_of (event, c->series_id) || !starts_at (event, c->occurrence))
        continue;
      if (!g_strcmp0 (string (event, "status"), "cancelled"))
        {
          if (c->amending)
            reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The meeting to change was cancelled");
          else
            g_task_return_boolean (task, TRUE);
          return;
        }
      if (held)
        {
          reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The occurrence could not be identified uniquely");
          return;
        }
      held = event;
    }
  if (!held)
    {
      /* The series holds no meeting that started there. */
      if (c->amending)
        reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The series holds no meeting to change");
      else if (strlen (c->occurrence) == 8)
        g_task_return_boolean (task, TRUE);
      else
        list_window (task);
      return;
    }
  const char *id = string (held, "id");
  if (c->retargeted || !valid_path_segment (id) || !g_strcmp0 (id, c->event_id))
    {
      reject (task, c->mutated ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_CONFLICT,
              "The occurrence could not be identified");
      return;
    }
  c->retargeted = TRUE;
  g_free (c->event_id);
  c->event_id = g_strdup (id);
  g_autofree char *encoded = g_uri_escape_string (id, NULL, FALSE);
  g_free (c->event_uri);
  c->event_uri = g_strdup_printf ("%s/events/%s", c->base, encoded);
  send_request (task, "GET", c->event_uri, NULL, NULL, INSPECT);
}
/* The occurrence to change, as Google holds it: a live occurrence of the
 * series, organized here, with the series' room (#76). One already holding
 * the change, from an earlier attempt whose reply was lost, counts as
 * changed: never sent, or told to the guests, twice. */
static void
amend_occurrence (GTask *task, JsonObject *event)
{
  Call *c = g_task_get_task_data (task);
  const char *etag = string (event, "etag");
  if (!g_strcmp0 (string (event, "status"), "cancelled"))
    {
      reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The meeting to change was cancelled");
      return;
    }
  if (g_strcmp0 (string (event, "id"), c->event_id) || !owned_event (task, event) || !occurrence_of (event, c->series_id) ||
      g_strcmp0 (string (event, "iCalUID"), c->uid) || !etag || !*etag || g_strcmp0 (join_uri (task, event), c->previous->join_uri))
    {
      reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The meeting changed or its ownership cannot be verified");
      return;
    }
  if (holds (c->payload, event))
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  if (!preserve_google_attendee_metadata (c, event))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Attendee metadata cannot be preserved safely");
      return;
    }
  g_autofree char *uri = g_strconcat (c->event_uri, "?sendUpdates=all", NULL);
  send_request (task, "PATCH", uri, c->payload, etag, MUTATE);
}
static gboolean
snapshot_matches (Call *c, JsonObject *event)
{
  return holds (c->before, event);
}
/* An update Google already holds, from an earlier attempt whose receipt was
 * lost (#68): confirmed as it is, never sent (or told to the guests) twice. */
static gboolean
update_applied (Call *c, JsonObject *event)
{
  return !c->creating && !c->deleting && c->previous && holds (c->payload, event);
}
static void
return_receipt (GTask *task, JsonObject *event)
{
  Call *c = g_task_get_task_data (task);
  GcalConferenceCalendarService *self = g_task_get_source_object (task);
  const char *id = string (event, "id"), *uid = string (event, is_google (task) ? "iCalUID" : "id");
  const char *uri = join_uri (task, event);
  if (!id || !*id || !uid || !*uid || !owned_event (task, event) || (is_google (task) && !scope_matches (task, event, c->series)) ||
      (c->event_id && g_strcmp0 (id, c->event_id)) ||
      (!c->creating && g_strcmp0 (uid, c->uid)) ||
      !gcal_conference_event_validate_join_uri (self->provider, uri))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "The calendar did not confirm the saved event and its conference");
      return;
    }
  GcalConferenceCalendarReceipt *receipt = g_new0 (GcalConferenceCalendarReceipt, 1);
  receipt->event_uid = g_strdup (uid);
  receipt->resource = gcal_conference_resource_new (self->provider, gcal_conference_connection_get_uuid (c->connection),
                                                    gcal_conference_connection_get_subject (c->connection), gcal_conference_connection_get_issuer (c->connection), id, uri, NULL);
  receipt->resource->capabilities = get_caps (GCAL_CONFERENCE_PROVIDER (self));
  /* Provider support is broader than this particular resource's scope. */
  if (!c->series) receipt->resource->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_conference_calendar_receipt_free);
}
static gboolean
poll_conference (gpointer data)
{
  GTask *task = data;
  Call *c = g_task_get_task_data (task);
  send_request (task, "GET", c->event_uri, NULL, NULL, POLL);
  return G_SOURCE_REMOVE;
}
static void
on_response (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Call *c = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_workstation_send_finish (GCAL_CONFERENCE_WORKSTATION (source), result, &error);
  gboolean mutation = c->stage == MUTATE;
  if (!response)
    {
      if (c->mutated || mutation)
        reject (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Calendar save was not confirmed; do not retry automatically");
      else
        g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  guint status = gcal_conference_http_response_get_status (response);
  /* An event already deleted is what a delete asks for: an earlier attempt
   * whose receipt was lost, or a delete made elsewhere (#68). The owned
   * calendar was checked first; nothing is deleted or told twice. */
  if (c->deleting && is_google (task) && (c->stage == INSPECT || mutation) && (status == 404 || status == 410))
    {
      /* An occurrence's own ID is derived: its series tells (#69). */
      if (c->series_id)
        list_instances (task);
      else
        g_task_return_boolean (task, TRUE);
      return;
    }
  /* An occurrence to change not found under its derived ID: its series
   * tells (#76). */
  if (c->amending && c->stage == INSPECT && (status == 404 || status == 410))
    {
      list_instances (task);
      return;
    }
  /* No series left: none of its meetings is held (#69), and none can be
   * changed (#76). */
  if ((c->stage == INSTANCES || c->stage == WINDOW) && (status == 404 || status == 410))
    {
      if (c->amending)
        reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The series holds no meeting to change");
      else
        g_task_return_boolean (task, TRUE);
      return;
    }
  if (mutation && is_google (task) && c->creating && status == 409)
    {
      c->reconciling = TRUE;
      c->mutated = TRUE;
      send_request (task, "GET", c->event_uri, NULL, NULL, POLL);
      return;
    }
  if (status < 200 || status >= 300)
    {
      GcalConferenceError code = c->mutated && !mutation ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : status == 401                                                                                                  ? GCAL_CONFERENCE_ERROR_AUTH_REQUIRED
                                                                                               : status == 403                                                                                                    ? GCAL_CONFERENCE_ERROR_INELIGIBLE
                                                                                               : status == 412                                                                                                    ? GCAL_CONFERENCE_ERROR_CONFLICT
                                                                                               : (c->mutated || mutation) && (status >= 500 || status == 408 || status == 409 || (status >= 300 && status < 400)) ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME
                                                                                                                                                                                                                  : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      reject (task, code, "The selected calendar rejected the request");
      return;
    }
  if (mutation)
    c->mutated = TRUE;
  if (mutation && c->deleting)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *event = parse_bytes (gcal_conference_http_response_get_body (response), parser);
  if (!event)
    {
      reject (task, c->mutated ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, "The calendar returned an invalid response");
      return;
    }
  if (c->stage == CALENDAR)
    {
      gboolean owner;
      if (is_google (task))
        owner = g_strcmp0 (string (event, "accessRole"), "owner") == 0 && g_strcmp0 (string (event, "id"), c->calendar) == 0;
      else
        {
          const char *address = string (object (event, "owner"), "address"), *email = gcal_conference_connection_get_email (c->connection);
          owner = address && email && *email && !g_ascii_strcasecmp (address, email) && boolean (event, "canEdit") && g_strcmp0 (string (event, "id"), c->calendar) == 0;
          if (owner && !c->deleting)
            {
              JsonNode *providers = json_object_get_member (event, "allowedOnlineMeetingProviders");
              owner = FALSE;
              if (providers && JSON_NODE_HOLDS_ARRAY (providers))
                {
                  JsonArray *array = json_node_get_array (providers);
                  for (guint i = 0; i < json_array_get_length (array); i++)
                    {
                      JsonNode *n = json_array_get_element (array, i);
                      if (JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_STRING && g_strcmp0 (json_node_get_string (n), "teamsForBusiness") == 0)
                        owner = TRUE;
                    }
                }
            }
        }
      if (!owner)
        {
          reject (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "The selected calendar is not an owned calendar eligible for this conference");
          return;
        }
      if (c->creating)
        {
          g_autofree char *uri = g_strconcat (c->base, is_google (task) ? "/events?conferenceDataVersion=1&sendUpdates=all" : "/events", NULL);
          send_request (task, "POST", uri, c->payload, NULL, MUTATE);
        }
      else if (c->event_uri)
        send_request (task, "GET", c->event_uri, NULL, NULL, INSPECT);
      else
        {
          g_autofree char *uid = g_uri_escape_string (c->uid, NULL, FALSE);
          g_autofree char *uri = g_strdup_printf ("%s/events?iCalUID=%s&maxResults=2", c->base, uid);
          send_request (task, "GET", uri, NULL, NULL, LOOKUP);
        }
      return;
    }
  if (c->stage == LOOKUP)
    {
      JsonNode *items = json_object_get_member (event, "items");
      if (!items || !JSON_NODE_HOLDS_ARRAY (items) || json_array_get_length (json_node_get_array (items)) != 1)
        {
          reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The original event could not be identified uniquely");
          return;
        }
      JsonNode *item = json_array_get_element (json_node_get_array (items), 0);
      event = JSON_NODE_HOLDS_OBJECT (item) ? json_node_get_object (item) : NULL;
      const char *id = string (event, "id");
      if (!valid_path_segment (id))
        {
          reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The original calendar event could not be identified");
          return;
        }
      c->event_id = g_strdup (id);
      g_autofree char *encoded = g_uri_escape_string (id, NULL, FALSE);
      c->event_uri = g_strdup_printf ("%s/events/%s", c->base, encoded);
      send_request (task, "GET", c->event_uri, NULL, NULL, INSPECT);
      return;
    }
  if (c->stage == WINDOW)
    {
      on_window (task, event);
      return;
    }
  if (c->stage == INSTANCES)
    {
      on_instances (task, event);
      return;
    }
  if (c->amending && c->stage == INSPECT)
    {
      amend_occurrence (task, event);
      return;
    }
  if (c->amending && mutation)
    {
      if (!g_strcmp0 (string (event, "id"), c->event_id) && occurrence_of (event, c->series_id) && holds (c->payload, event))
        g_task_return_boolean (task, TRUE);
      else
        reject (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "The calendar did not confirm the changed meeting");
      return;
    }
  if (c->stage == INSPECT && c->deleting && is_google (task) && g_strcmp0 (string (event, "status"), "cancelled") == 0 &&
      (!c->series_id || occurrence_of (event, c->series_id)))
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  if (c->stage == INSPECT)
    {
      const char *id = string (event, "id"), *uid = string (event, is_google (task) ? "iCalUID" : "id");
      const char *etag = string (event, is_google (task) ? "etag" : "@odata.etag");
      if (!id || g_strcmp0 (id, c->event_id) || !owned_event (task, event) ||
          !(c->series_id ? occurrence_of (event, c->series_id) : scope_matches (task, event, c->original_series)) ||
          (!c->deleting && g_strcmp0 (uid, c->uid)) || !etag || !*etag ||
          (!c->previous && !c->deleting && join_uri (task, event)) ||
          (c->previous && g_strcmp0 (join_uri (task, event), c->previous->join_uri)) ||
          (!c->deleting && !snapshot_matches (c, event) && !update_applied (c, event)))
        {
          reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The calendar event changed or its ownership cannot be verified");
          return;
        }
      if (!c->deleting && !snapshot_matches (c, event))
        {
          return_receipt (task, event);
          return;
        }
      if (!c->deleting && is_google (task) && !preserve_google_attendee_metadata (c, event))
        {
          reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Attendee metadata cannot be preserved safely");
          return;
        }
      g_autofree char *uri = is_google (task) ? g_strconcat (c->event_uri, c->deleting ? "?sendUpdates=all" : "?conferenceDataVersion=1&sendUpdates=all", NULL) : g_strdup (c->event_uri);
      send_request (task, c->deleting ? "DELETE" : "PATCH", uri, c->deleting ? NULL : c->payload, etag, MUTATE);
      return;
    }
  if (c->reconciling && g_strcmp0 (string (object (object (event, "extendedProperties"), "private"), "gcalOperation"), c->uuid))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "The existing event is not proven to belong to this operation");
      return;
    }
  if (is_google (task) && !join_uri (task, event))
    {
      const char *state = string (object (object (object (event, "conferenceData"), "createRequest"), "status"), "statusCode");
      if (g_strcmp0 (state, "pending") == 0 && c->polls++ < 12)
        {
          g_timeout_add_full (G_PRIORITY_DEFAULT, 500, poll_conference, g_object_ref (task), g_object_unref);
          return;
        }
    }
  return_receipt (task, event);
}
static void
send_request (GTask *task, const char *method, const char *uri, GBytes *body, const char *etag, Stage stage)
{
  Call *c = g_task_get_task_data (task);
  GcalConferenceCalendarService *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new_conditional (method, uri, NULL, body ? "application/json" : NULL, body, etag, &error);
  if (!request)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  c->stage = stage;
  gcal_conference_workstation_send_async (self->auth, c->connection, c->account, request, g_task_get_cancellable (task), on_response, g_object_ref (task));
}
static GTask *
start (GcalConferenceCalendarService *self, GcalConferenceConnection *connection, const char *account, ESource *source, const GcalConferenceResource *previous, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data, gpointer tag)
{
  GTask *task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, tag);
  g_task_set_check_cancellable (task, FALSE);
  if (!self->enabled)
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Calendar API writes are disabled");
      return task;
    }
  if (!GCAL_IS_CONFERENCE_CONNECTION (connection) || g_strcmp0 (gcal_conference_connection_get_provider (connection), self->provider) ||
      !account || !g_str_has_prefix (account, "goa:") || !account[4] ||
      (previous && !gcal_conference_provider_owns_resource (GCAL_CONFERENCE_PROVIDER (self), connection, previous)))
    {
      reject (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "The calendar connection does not own this operation");
      return task;
    }
  g_autoptr (GError) error = NULL;
  char *calendar = gcal_conference_calendar_payload_dup_calendar_id (self->provider, source, &error);
  if (!calendar)
    {
      reject_payload (task, error);
      return task;
    }
  if (!valid_path_segment (calendar))
    {
      g_free (calendar);
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The selected calendar cannot be mapped safely to the calendar API");
      return task;
    }
  Call *c = g_new0 (Call, 1);
  c->calendar = calendar;
  c->account = g_strdup (account);
  c->connection = g_object_ref (connection);
  c->previous = previous ? gcal_conference_resource_copy (previous) : NULL;
  g_autofree char *encoded = g_uri_escape_string (calendar, NULL, FALSE);
  c->base = g_strdup_printf (g_str_equal (self->provider, "meet") ? "https://www.googleapis.com/calendar/v3/calendars/%s" : "https://graph.microsoft.com/v1.0/me/calendars/%s", encoded);
  g_task_set_task_data (task, c, (GDestroyNotify) call_free);
  return task;
}
static icalcomponent *
native (ECalComponent *component)
{
  return i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (component)));
}
static GHashTable *
attendee_responses (ECalComponent *component)
{
  GHashTable *responses = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  icalcomponent *ical = native (component);
  for (icalproperty *p = icalcomponent_get_first_property (ical, ICAL_ATTENDEE_PROPERTY); p;
       p = icalcomponent_get_next_property (ical, ICAL_ATTENDEE_PROPERTY))
    {
      const char *address = icalproperty_get_attendee (p);
      if (!address)
        goto fail;
      g_autofree char *key = g_ascii_strdown (address, -1);
      if (g_hash_table_contains (responses, key))
        goto fail;
      icalparameter *param = icalproperty_get_first_parameter (p, ICAL_PARTSTAT_PARAMETER);
      int status = param ? icalparameter_get_partstat (param) : ICAL_PARTSTAT_NEEDSACTION;
      if (icalproperty_get_next_parameter (p, ICAL_PARTSTAT_PARAMETER))
        goto fail;
      g_hash_table_insert (responses, g_steal_pointer (&key), GINT_TO_POINTER (status + 1));
    }
  return responses;
fail:
  g_hash_table_unref (responses);
  return NULL;
}
static gboolean
graph_responses_unchanged (ECalComponent *before, ECalComponent *desired)
{
  g_autoptr (GHashTable) original = attendee_responses (before);
  g_autoptr (GHashTable) edited = attendee_responses (desired);
  if (!original || !edited)
    return FALSE;
  GHashTableIter iter;
  gpointer key, response;
  g_hash_table_iter_init (&iter, edited);
  while (g_hash_table_iter_next (&iter, &key, &response))
    {
      gpointer old = g_hash_table_lookup (original, key);
      if (old ? old != response : GPOINTER_TO_INT (response) != ICAL_PARTSTAT_NEEDSACTION + 1)
        return FALSE;
    }
  return TRUE;
}
static GBytes *
without_member (GBytes *bytes, const char *member)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonObject *o = parse_bytes (bytes, parser);
  if (!o)
    return NULL;
  json_object_remove_member (o, member);
  g_autofree char *json = json_to_string (json_parser_get_root (parser), FALSE);
  return g_bytes_new (json, strlen (json));
}
static gboolean
omit_member (GBytes **bytes, const char *member)
{
  GBytes *replacement = without_member (*bytes, member);
  if (!replacement)
    return FALSE;
  g_bytes_unref (*bytes);
  *bytes = replacement;
  return TRUE;
}
static gboolean
same_attendees (ECalComponent *before, ECalComponent *desired)
{
  g_autoptr (GHashTable) counts = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  icalcomponent *old = native (before), *edited = native (desired);
  if (icalcomponent_count_properties (old, ICAL_ATTENDEE_PROPERTY) != icalcomponent_count_properties (edited, ICAL_ATTENDEE_PROPERTY)) return FALSE;
  for (icalproperty *p = icalcomponent_get_first_property (old, ICAL_ATTENDEE_PROPERTY); p; p = icalcomponent_get_next_property (old, ICAL_ATTENDEE_PROPERTY))
    {
      char *text = icalproperty_as_ical_string_r (p);
      guint count = GPOINTER_TO_UINT (g_hash_table_lookup (counts, text));
      g_hash_table_replace (counts, text, GUINT_TO_POINTER (count + 1));
    }
  for (icalproperty *p = icalcomponent_get_first_property (edited, ICAL_ATTENDEE_PROPERTY); p; p = icalcomponent_get_next_property (edited, ICAL_ATTENDEE_PROPERTY))
    {
      char *text = icalproperty_as_ical_string_r (p);
      guint count = GPOINTER_TO_UINT (g_hash_table_lookup (counts, text));
      if (!count) { g_free (text); return FALSE; }
      g_hash_table_replace (counts, text, GUINT_TO_POINTER (count - 1));
    }
  return TRUE;
}
static void
clear_attendees (ECalComponent *component)
{
  icalcomponent *ical = native (component);
  icalproperty *property;
  while ((property = icalcomponent_get_first_property (ical, ICAL_ATTENDEE_PROPERTY)))
    { icalcomponent_remove_property (ical, property); icalproperty_free (property); }
}
void
gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *self, GcalConferenceConnection *connection, const char *account, ESource *source, ECalComponent *desired, ECalComponent *before, const GcalConferenceResource *previous, const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = start (self, connection, account, source, previous, cancel, callback, data, gcal_conference_calendar_service_save_async);
  Call *c = g_task_get_task_data (task);
  if (!c)
    return;
  if (!E_IS_CAL_COMPONENT (desired) || (before && !E_IS_CAL_COMPONENT (before)))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Valid event snapshots are required");
      return;
    }
  c->series = e_cal_component_has_recurrences (desired);
  c->original_series = before ? e_cal_component_has_recurrences (before) : c->series;
  /* Stored ownership describes the original master. The edited projection may
   * deliberately turn that same exact event into or out of a recurring series. */
  if ((before && !is_google (task) && c->original_series != c->series) ||
      (previous && !!(previous->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != c->original_series))
    {
      reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The calendar series scope changed");
      return;
    }
  c->creating = before == NULL;
  c->uuid = g_strdup (uuid);
  if (c->creating && previous)
    {
      reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "A new calendar event cannot replace an existing remote event");
      return;
    }
  if (before && g_str_equal (self->provider, "teams") && !graph_responses_unchanged (before, desired))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Attendee responses are read-only; restore their original response states");
      return;
    }
  g_autoptr (GObject) desired_clone = G_OBJECT (e_cal_component_clone (desired));
  g_autoptr (GObject) before_clone = before ? G_OBJECT (e_cal_component_clone (before)) : NULL;
  desired = E_CAL_COMPONENT (desired_clone);
  before = before_clone ? E_CAL_COMPONENT (before_clone) : NULL;
  /* Unchanged attendee fields are not part of this PATCH. Omit them before
   * conversion too: provider-specific exported parameters need no rewriting
   * during a title/schedule edit, and must never be silently discarded. */
  gboolean unchanged_attendees = before && same_attendees (before, desired);
  if (unchanged_attendees)
    { clear_attendees (before); clear_attendees (desired); }
  gboolean unchanged_description = before &&
                                   icalcomponent_count_properties (native (before), ICAL_DESCRIPTION_PROPERTY) <= 1 &&
                                   icalcomponent_count_properties (native (desired), ICAL_DESCRIPTION_PROPERTY) <= 1 &&
                                   g_strcmp0 (icalcomponent_get_description (native (before)), icalcomponent_get_description (native (desired))) == 0;
  if (unchanged_description)
    {
      e_cal_component_set_descriptions (before, NULL);
      e_cal_component_set_descriptions (desired, NULL);
    }
  g_autoptr (GError) error = NULL;
  c->payload = gcal_conference_calendar_payload_new (self->provider, desired, uuid, c->creating, &error);
  if (!c->payload)
    {
      reject_payload (task, error);
      return;
    }
  if (before)
    {
      c->before = gcal_conference_calendar_payload_new (self->provider, before, uuid, FALSE, &error);
      if (!c->before)
        {
          reject_payload (task, error);
          return;
        }
      c->uid = g_strdup (e_cal_component_get_uid (before));
      if (!c->uid || !*c->uid || g_strcmp0 (e_cal_component_get_uid (desired), c->uid))
        {
          reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The edited event identity changed");
          return;
        }
      c->event_id = g_strdup (previous ? previous->remote_id : g_str_equal (self->provider, "teams") ? c->uid
                                                                                                     : NULL);
    }
  else if (g_str_equal (self->provider, "meet"))
    {
      g_autoptr (JsonParser) parser = json_parser_new ();
      JsonObject *payload = parse_bytes (c->payload, parser);
      if (!payload)
        {
          reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
          return;
        }
      c->event_id = g_strdup (string (payload, "id"));
    }
  if (unchanged_attendees &&
      (!omit_member (&c->payload, "attendees") || !omit_member (&c->before, "attendees")))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
      return;
    }
  if (before && unchanged_description && g_str_equal (self->provider, "meet") &&
      (!omit_member (&c->payload, "description") || !omit_member (&c->before, "description")))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
      return;
    }
  if (before)
    {
      g_autoptr (JsonParser) original_parser = json_parser_new (), edited_parser = json_parser_new ();
      JsonObject *original = parse_bytes (c->before, original_parser), *edited = parse_bytes (c->payload, edited_parser);
      if (!original || !edited)
        {
          reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
          return;
        }
      JsonNode *old_rules = json_object_get_member (original, "recurrence"), *new_rules = json_object_get_member (edited, "recurrence");
      if (old_rules && new_rules && json_node_equal (old_rules, new_rules))
        {
          /* Preserve server-normalized exceptions during unrelated edits.
           * scope_matches still verifies a master, never an instance. */
          if (!omit_member (&c->payload, "recurrence") || !omit_member (&c->before, "recurrence"))
            {
              reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
              return;
            }
        }
      JsonNode *old_people = json_object_get_member (original, "attendees"), *new_people = json_object_get_member (edited, "attendees");
      if (old_people && new_people && json_node_equal (old_people, new_people) &&
          !omit_member (&c->payload, "attendees"))
        {
          reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
          return;
        }
      JsonNode *old_rsvp = json_object_get_member (original, "responseRequested"), *new_rsvp = json_object_get_member (edited, "responseRequested");
      if (old_rsvp && new_rsvp && json_node_equal (old_rsvp, new_rsvp) &&
          !omit_member (&c->payload, "responseRequested"))
        {
          reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
          return;
        }
      /* An update without reminders keeps the server's (calendar default or
       * none), since no VALARM is no information about them. But when the
       * original had reminders and the edit has none, the user removed the
       * last one: a PATCH keeps what it omits, so say it (#29 R7). */
      if (g_str_equal (self->provider, "meet") && json_object_has_member (original, "reminders") &&
          !json_object_has_member (edited, "reminders"))
        {
          g_autoptr (JsonParser) parser = json_parser_new ();
          JsonObject *payload = parse_bytes (c->payload, parser);
          if (!payload)
            {
              reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
              return;
            }
          JsonObject *reminders = json_object_new ();
          json_object_set_boolean_member (reminders, "useDefault", FALSE);
          json_object_set_array_member (reminders, "overrides", json_array_new ());
          json_object_set_object_member (payload, "reminders", reminders);
          g_autofree char *json = json_to_string (json_parser_get_root (parser), FALSE);
          g_clear_pointer (&c->payload, g_bytes_unref);
          c->payload = g_bytes_new (json, strlen (json));
        }
    }
  if (before && !previous)
    {
      g_autoptr (JsonParser) parser = json_parser_new ();
      JsonObject *payload = parse_bytes (c->payload, parser);
      if (!payload)
        {
          reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
          return;
        }
      if (g_str_equal (self->provider, "meet"))
        {
          JsonObject *solution = json_object_new (), *request = json_object_new (), *conference = json_object_new ();
          json_object_set_string_member (solution, "type", "hangoutsMeet");
          json_object_set_string_member (request, "requestId", uuid);
          json_object_set_object_member (request, "conferenceSolutionKey", solution);
          json_object_set_object_member (conference, "createRequest", request);
          json_object_set_object_member (payload, "conferenceData", conference);
        }
      else
        {
          json_object_set_boolean_member (payload, "isOnlineMeeting", TRUE);
          json_object_set_string_member (payload, "onlineMeetingProvider", "teamsForBusiness");
        }
      g_autofree char *json = json_to_string (json_parser_get_root (parser), FALSE);
      g_clear_pointer (&c->payload, g_bytes_unref);
      c->payload = g_bytes_new (json, strlen (json));
    }
  if (c->event_id)
    {
      if (!valid_path_segment (c->event_id))
        {
          reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The calendar event identifier is invalid");
          return;
        }
      g_autofree char *encoded = g_uri_escape_string (c->event_id, NULL, FALSE);
      c->event_uri = g_strdup_printf ("%s/events/%s", c->base, encoded);
    }
  g_autofree char *calendar_encoded = g_uri_escape_string (c->calendar, NULL, FALSE);
  g_autofree char *calendar_uri = g_str_equal (self->provider, "meet") ? g_strdup_printf ("https://www.googleapis.com/calendar/v3/users/me/calendarList/%s", calendar_encoded) : g_strdup (c->base);
  send_request (task, "GET", calendar_uri, NULL, NULL, CALENDAR);
}
GcalConferenceCalendarReceipt *
gcal_conference_calendar_service_save_finish (GcalConferenceCalendarService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_calendar_service_save_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
void
gcal_conference_calendar_service_remove_async (GcalConferenceCalendarService *self, GcalConferenceConnection *connection, const char *account, ESource *source, const GcalConferenceResource *resource, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = start (self, connection, account, source, resource, cancel, callback, data, gcal_conference_calendar_service_remove_async);
  Call *c = g_task_get_task_data (task);
  if (!c)
    return;
  if (!resource || !valid_path_segment (resource->remote_id))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The original remote event is required for deletion");
      return;
    }
  c->deleting = TRUE;
  c->original_series = c->series = !!(resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  c->event_id = g_strdup (resource->remote_id);
  g_autofree char *encoded = g_uri_escape_string (c->event_id, NULL, FALSE);
  c->event_uri = g_strdup_printf ("%s/events/%s", c->base, encoded);
  g_autofree char *calendar_encoded = g_uri_escape_string (c->calendar, NULL, FALSE);
  g_autofree char *calendar_uri = g_str_equal (self->provider, "meet") ? g_strdup_printf ("https://www.googleapis.com/calendar/v3/users/me/calendarList/%s", calendar_encoded) : g_strdup (c->base);
  send_request (task, "GET", calendar_uri, NULL, NULL, CALENDAR);
}
gboolean
gcal_conference_calendar_service_remove_finish (GcalConferenceCalendarService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_calendar_service_remove_async ||
                        g_task_get_source_tag (G_TASK (result)) == gcal_conference_calendar_service_cancel_occurrence_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
/* The occurrence @occurrence of the Google series @series, for a call that
 * cancels or changes it: its RECURRENCE-ID in UTC, or a date (#68). A time
 * without a zone names no instant, so none of Google's meetings, and nothing
 * is sent (#76). */
static gboolean
target_occurrence (GTask *task, const GcalConferenceResource *series, const char *occurrence)
{
  GcalConferenceCalendarService *self = g_task_get_source_object (task);
  Call *c = g_task_get_task_data (task);
  gsize length = occurrence ? strlen (occurrence) : 0;
  if (length > 8 && occurrence[8] == 'T' && occurrence[length - 1] != 'Z')
    {
      reject (task, GCAL_CONFERENCE_ERROR_CONFLICT, "The occurrence could not be identified without its time zone");
      return FALSE;
    }
  if (!g_str_equal (self->provider, "meet") || !series || !valid_path_segment (series->remote_id) ||
      !(length == 8 || (length == 16 && occurrence[15] == 'Z')) || !valid_path_segment (occurrence))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The series' remote event and the occurrence in UTC are required");
      return FALSE;
    }
  c->series_id = g_strdup (series->remote_id);
  c->occurrence = g_strdup (occurrence);
  c->event_id = g_strdup_printf ("%s_%s", series->remote_id, occurrence);
  if (!valid_path_segment (c->event_id))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The series' remote event and the occurrence in UTC are required");
      return FALSE;
    }
  g_autofree char *encoded = g_uri_escape_string (c->event_id, NULL, FALSE);
  c->event_uri = g_strdup_printf ("%s/events/%s", c->base, encoded);
  return TRUE;
}
/* The owner check of the Google calendar, which every change starts with. */
static void
read_owned_calendar (GTask *task)
{
  Call *c = g_task_get_task_data (task);
  g_autofree char *calendar_encoded = g_uri_escape_string (c->calendar, NULL, FALSE);
  g_autofree char *calendar_uri = g_strdup_printf ("https://www.googleapis.com/calendar/v3/users/me/calendarList/%s", calendar_encoded);
  send_request (task, "GET", calendar_uri, NULL, NULL, CALENDAR);
}
/* #68: cancels the occurrence of the Google series @series starting at
 * @occurrence (its RECURRENCE-ID in UTC, or a date), with sendUpdates=all so
 * the guests are told. Google names it "<series ID>_<occurrence>". It is read
 * first, and must be that series' occurrence, organized here, with the
 * series' room; one already cancelled counts as cancelled. Not found under
 * that ID, the series' own instances tell (#69): cancelled there counts as
 * cancelled; one held under another ID of Google's is cancelled under that
 * ID. None starting then counts as cancelled for a date, and for a time
 * unless a meeting of the series within a day of it is still held, which
 * is a CONFLICT (#76), as is a time without a zone.
 * Finish with gcal_conference_calendar_service_remove_finish. */
void
gcal_conference_calendar_service_cancel_occurrence_async (GcalConferenceCalendarService *self, GcalConferenceConnection *connection, const char *account,
                                                         ESource *source, const GcalConferenceResource *series, const char *occurrence,
                                                         GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = start (self, connection, account, source, series, cancel, callback, data, gcal_conference_calendar_service_cancel_occurrence_async);
  if (!g_task_get_task_data (task) || !target_occurrence (task, series, occurrence))
    return;
  ((Call *) g_task_get_task_data (task))->deleting = TRUE;
  read_owned_calendar (task);
}
/* #76: changes the occurrence of the Google series @series starting at
 * @occurrence to @desired, with sendUpdates=all so the guests are told.
 * @desired is that occurrence's own record, an exception of the series: its
 * UID is the series' iCalUID, and its RECURRENCE-ID, @occurrence, is not
 * sent. It is found as cancel_occurrence finds it, and must be a live
 * occurrence of that series, organized here, with the series' room: one
 * cancelled, or none starting then, is a CONFLICT. One already holding
 * @desired counts as changed, so a retry never sends twice.
 * Finish with gcal_conference_calendar_service_update_occurrence_finish. */
void
gcal_conference_calendar_service_update_occurrence_async (GcalConferenceCalendarService *self, GcalConferenceConnection *connection, const char *account,
                                                          ESource *source, const GcalConferenceResource *series, const char *occurrence,
                                                          ECalComponent *desired, const char *uuid, GCancellable *cancel,
                                                          GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = start (self, connection, account, source, series, cancel, callback, data, gcal_conference_calendar_service_update_occurrence_async);
  Call *c = g_task_get_task_data (task);
  if (!c || !target_occurrence (task, series, occurrence))
    return;
  const char *uid = E_IS_CAL_COMPONENT (desired) ? e_cal_component_get_uid (desired) : NULL;
  if (!uid || !*uid || !e_cal_component_is_instance (desired) || e_cal_component_has_recurrences (desired))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The occurrence's own record is required");
      return;
    }
  g_autoptr (GObject) clone = G_OBJECT (e_cal_component_clone (desired));
  ECalComponent *copy = E_CAL_COMPONENT (clone);
  icalproperty *recurrence_id = icalcomponent_get_first_property (native (copy), ICAL_RECURRENCEID_PROPERTY);
  icalcomponent_remove_property (native (copy), recurrence_id);
  icalproperty_free (recurrence_id);
  g_autoptr (GError) error = NULL;
  c->payload = gcal_conference_calendar_payload_new (self->provider, copy, uuid, FALSE, &error);
  if (!c->payload)
    {
      reject_payload (task, error);
      return;
    }
  /* An occurrence has no rule of its own to clear. */
  if (!omit_member (&c->payload, "recurrence"))
    {
      reject (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event cannot be prepared for the calendar API");
      return;
    }
  c->amending = TRUE;
  c->uid = g_strdup (uid);
  read_owned_calendar (task);
}
gboolean
gcal_conference_calendar_service_update_occurrence_finish (GcalConferenceCalendarService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_calendar_service_update_occurrence_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
