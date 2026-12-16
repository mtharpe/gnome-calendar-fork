/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Uninstalled developer diagnostic. --prepare performs GETs only. --run is an
 * explicitly armed one-event test; every mutation is preceded by durable intent.
 * Never log server errors/bodies: they can contain personal data or credentials. */
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-operation.h"
#include "gcal-conference-calendar-payload.h"
#include "gcal-conference-event.h"
#include <json-glib/json-glib.h>
#include <libical/ical.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

static const char *path;
static JsonObject *journal;
static GcalConferenceWorkstation *auth;
static GcalConferenceConnection *connection;
static GError *failure;
static guint last_status;
/* The live invitation test sends real mail: the organizer account and the one
 * recipient come from CALENDAR_INVITATION_ACCOUNT and
 * CALENDAR_INVITATION_RECIPIENT. The placeholders never match a real account,
 * so an unconfigured run stops at the identity check. */
static const char *invitation_account = "organizer@example.com";
static const char *invitation_recipient = "user@example.com";
static const char *invitation_title = "GNOME Calendar invitation compatibility test";
static const char *invitation_updated_title = "GNOME Calendar invitation compatibility test updated";
static const char *invitation_description = "Invitation compatibility: café, 東京, commas\nSecond line; managed Meet link is supplied by Calendar.";
static const char *str (JsonObject *o, const char *k)
{
  JsonNode *n = o ? json_object_get_member (o, k) : NULL;
  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_STRING ? json_node_get_string (n) : NULL;
}
static JsonObject *obj (JsonObject *o, const char *k)
{
  JsonNode *n = o ? json_object_get_member (o, k) : NULL;
  return n && JSON_NODE_HOLDS_OBJECT (n) ? json_node_get_object (n) : NULL;
}
static JsonArray *arr (JsonObject *o, const char *k)
{
  JsonNode *n = o ? json_object_get_member (o, k) : NULL;
  return n && JSON_NODE_HOLDS_ARRAY (n) ? json_node_get_array (n) : NULL;
}
static gboolean yes (JsonObject *o, const char *k)
{
  JsonNode *n = o ? json_object_get_member (o, k) : NULL;
  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_BOOLEAN && json_node_get_boolean (n);
}
static gboolean contains (JsonArray *a, const char *s)
{
  for (guint i = 0; a && i < json_array_get_length (a); i++)
    {
      JsonNode *n = json_array_get_element (a, i);
      if (JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) == G_TYPE_STRING && !g_strcmp0 (json_node_get_string (n), s)) return TRUE;
    }
  return FALSE;
}
static gboolean google (void) { return !g_strcmp0 (str (journal, "provider"), "meet"); }
static gboolean invitation (void) { return !g_strcmp0 (str (journal, "fixture"), "meet-invitation-weekly-v1"); }

static char *invitation_ics (const char *operation)
{
  icalcomponent *ical = icalcomponent_new_vevent ();
  icalcomponent_add_property (ical, icalproperty_new_uid (operation));
  icalcomponent_add_property (ical, icalproperty_new_dtstart (icaltime_from_string ("20261116T120000Z")));
  icalcomponent_add_property (ical, icalproperty_new_dtend (icaltime_from_string ("20261116T121500Z")));
  icalcomponent_add_property (ical, icalproperty_new_summary (invitation_title));
  icalcomponent_add_property (ical, icalproperty_new_description (invitation_description));
  icalcomponent_add_property (ical, icalproperty_new_rrule (icalrecurrencetype_from_string ("FREQ=WEEKLY;COUNT=2")));
  g_autofree char *attendee_uri = g_strconcat ("mailto:", invitation_recipient, NULL);
  icalproperty *attendee = icalproperty_new_attendee (attendee_uri);
  icalproperty_add_parameter (attendee, icalparameter_new_cutype (ICAL_CUTYPE_INDIVIDUAL));
  icalproperty_add_parameter (attendee, icalparameter_new_role (ICAL_ROLE_REQPARTICIPANT));
  icalproperty_add_parameter (attendee, icalparameter_new_partstat (ICAL_PARTSTAT_NEEDSACTION));
  icalproperty_add_parameter (attendee, icalparameter_new_rsvp (ICAL_RSVP_TRUE));
  icalcomponent_add_property (ical, attendee);
  char *text = icalcomponent_as_ical_string_r (ical);
  icalcomponent_free (ical);
  return text;
}

static void set_invitation_fixture (void)
{
  g_autofree char *ics = invitation_ics (str (journal, "operation"));
  json_object_set_string_member (journal, "fixture", "meet-invitation-weekly-v1");
  json_object_set_string_member (journal, "expectedAccount", invitation_account);
  json_object_set_string_member (journal, "recipient", invitation_recipient);
  json_object_set_string_member (journal, "desiredIcs", ics);
  json_object_set_boolean_member (journal, "noAttendees", FALSE);
  json_object_set_string_member (journal, "update", "Entire master: title updated, start/end +30 minutes, managed Meet URL appended to notes; same two weekly occurrences and recipient");
  json_object_set_string_member (journal, "delivery", "Production Google Calendar adapter; sendUpdates=all for create/update/delete; no direct email");
  json_object_set_string_member (journal, "scope", "One disposable master, 2026-11-16 and 2026-11-23, initially 12:00–12:15 UTC; exact ID cancellation of whole series");
  json_object_set_string_member (journal, "authorization", "Preparation is read-only. --run-invitation requires separate explicit recipient/account lifecycle approval; prior lifecycle permissions are consumed.");
}

/* A journal is not a general-purpose request input: only our exact fixture can
 * be armed. Identity/calendar/resource checks below bind all resumed writes. */
static gboolean valid_invitation_fixture (void)
{
  const char *operation = str (journal, "operation");
  if (!invitation () || !google () || !operation || !g_uuid_string_is_valid (operation) ||
      g_strcmp0 (str (journal, "recipient"), invitation_recipient) ||
      g_strcmp0 (str (journal, "expectedAccount"), invitation_account)) return FALSE;
  g_autofree char *expected = invitation_ics (operation);
  GString *id = g_string_new ("gcal");
  for (const char *p = operation; *p; p++) if (*p != '-') g_string_append_c (id, *p);
  gboolean valid = !g_strcmp0 (str (journal, "desiredIcs"), expected) &&
                   !g_strcmp0 (str (journal, "expectedRemoteId"), id->str);
  g_string_free (id, TRUE);
  return valid;
}
static void done (GObject *s, GAsyncResult *r, gpointer p) { *(GAsyncResult **) p = g_object_ref (r); }
static GAsyncResult *await (GAsyncResult **p)
{
  while (!*p) g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (p);
}
static gboolean save (const char *phase)
{
  json_object_set_string_member (journal, "phase", phase);
  g_autoptr (JsonNode) node = json_node_new (JSON_NODE_OBJECT);
  json_node_set_object (node, journal);
  g_autofree char *text = json_to_string (node, TRUE);
  return g_file_set_contents_full (path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, &failure);
}
static JsonNode *load (const char *filename)
{
  struct stat st;
  int fd = open (filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return NULL;
  gboolean valid = fstat (fd, &st) == 0 && S_ISREG (st.st_mode) && st.st_uid == getuid () && !(st.st_mode & 077) && st.st_size < 1024 * 1024;
  GString *data = g_string_new (NULL);
  char buffer[4096];
  ssize_t n = 0;
  while (valid && (n = read (fd, buffer, sizeof buffer)) != 0)
    {
      if (n < 0)
        {
          if (errno == EINTR) continue;
          valid = FALSE;
          break;
        }
      g_string_append_len (data, buffer, n);
      if (data->len > 1024 * 1024) valid = FALSE;
    }
  close (fd);
  g_autoptr (JsonParser) parser = json_parser_new ();
  JsonNode *result = valid && json_parser_load_from_data (parser, data->str, data->len, NULL) ? json_node_copy (json_parser_get_root (parser)) : NULL;
  g_string_free (data, TRUE);
  return result;
}
static gboolean identify (void)
{
  const char *provider = str (journal, "provider"), *key = str (journal, "accountKey"), *uuid = str (journal, "uuid");
  const char *subject = str (journal, "subject"), *issuer = str (journal, "issuer");
  if (!provider || (!g_str_equal (provider, "meet") && !g_str_equal (provider, "teams")) || !key || !uuid || !subject || !issuer) return FALSE;
  g_autoptr (GcalConferenceConnection) existing = gcal_conference_connection_new (uuid, provider, subject, issuer, "", "", &failure);
  if (!existing) return FALSE;
  GAsyncResult *pending = NULL;
  gcal_conference_workstation_connect_async (auth, provider, key, uuid, existing, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = await (&pending);
  connection = gcal_conference_workstation_connect_finish (auth, result, &failure);
  g_print ("identity_verified=%s\n", connection ? "true" : "false");
  if (connection)
    {
      json_object_set_string_member (journal, "email", gcal_conference_connection_get_email (connection));
      json_object_set_string_member (journal, "name", gcal_conference_connection_get_name (connection));
    }
  return connection != NULL;
}
static JsonObject *get (const char *uri)
{
  last_status = 0;
  g_autoptr (GcalConferenceHttpRequest) request = gcal_conference_http_request_new ("GET", uri, NULL, NULL, NULL, &failure);
  if (!request) return NULL;
  GAsyncResult *pending = NULL;
  gcal_conference_workstation_send_async (auth, connection, str (journal, "accountKey"), request, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = await (&pending);
  g_autoptr (GcalConferenceHttpResponse) response = gcal_conference_workstation_send_finish (auth, result, &failure);
  if (!response) return NULL;
  last_status = gcal_conference_http_response_get_status (response);
  if (last_status != 200) return NULL;
  gsize length;
  const char *data = g_bytes_get_data (gcal_conference_http_response_get_body (response), &length);
  g_autoptr (JsonParser) parser = json_parser_new ();
  if (length > 1024 * 1024 || !json_parser_load_from_data (parser, data, length, NULL) || !JSON_NODE_HOLDS_OBJECT (json_parser_get_root (parser))) return NULL;
  return json_object_ref (json_node_get_object (json_parser_get_root (parser)));
}
static char *event_uri (const char *id)
{
  g_autofree char *calendar = g_uri_escape_string (str (journal, "calendarId"), NULL, FALSE);
  g_autofree char *event = g_uri_escape_string (id, NULL, FALSE);
  return g_strdup_printf (google () ? "https://www.googleapis.com/calendar/v3/calendars/%s/events/%s" : "https://graph.microsoft.com/v1.0/me/calendars/%s/events/%s", calendar, event);
}
static gboolean prepare (const char *provider, const char *identity_file, gint selection)
{
  int fd = open (path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return FALSE;
  if (fsync (fd) < 0) { close (fd); return FALSE; }
  close (fd);
  journal = json_object_new ();
  json_object_set_string_member (journal, "provider", provider);
  if (!save ("reserved")) return FALSE;
  g_autoptr (JsonNode) identities = load (identity_file);
  if (!identities || !JSON_NODE_HOLDS_ARRAY (identities)) return FALSE;
  JsonArray *records = json_node_get_array (identities);
  JsonObject *selected_identity = NULL;
  for (guint i = 0; i < json_array_get_length (records); i++)
    {
      JsonNode *n = json_array_get_element (records, i);
      if (!JSON_NODE_HOLDS_OBJECT (n)) continue;
      JsonObject *o = json_node_get_object (n);
      if (g_strcmp0 (str (o, "provider"), provider)) continue;
      if (selected_identity) return FALSE;
      selected_identity = o;
    }
  if (!selected_identity) return FALSE;
  const char *fields[] = { "accountKey", "uuid", "subject", "issuer" };
  for (guint i = 0; i < G_N_ELEMENTS (fields); i++)
    {
      const char *v = str (selected_identity, fields[i]);
      if (!v) return FALSE;
      json_object_set_string_member (journal, fields[i], v);
    }
  if (!identify ()) return FALSE;
  const char *uri = google () ? "https://www.googleapis.com/calendar/v3/users/me/calendarList?minAccessRole=owner&maxResults=250" : "https://graph.microsoft.com/v1.0/me/calendars?$select=id,canEdit,allowedOnlineMeetingProviders,owner,name";
  g_autoptr (JsonObject) calendars = get (uri);
  if (!calendars) return FALSE;
  json_object_set_object_member (journal, "calendarResponse", json_object_ref (calendars));
  JsonArray *items = arr (calendars, google () ? "items" : "value");
  g_autoptr (JsonArray) eligible = json_array_new ();
  for (guint i = 0; items && i < json_array_get_length (items); i++)
    {
      JsonNode *n = json_array_get_element (items, i);
      if (!JSON_NODE_HOLDS_OBJECT (n)) continue;
      JsonObject *o = json_node_get_object (n);
      const char *id = str (o, "id");
      gboolean owner = google () ? yes (o, "primary") && !g_strcmp0 (str (o, "accessRole"), "owner") && contains (arr (obj (o, "conferenceProperties"), "allowedConferenceSolutionTypes"), "hangoutsMeet") :
        yes (o, "canEdit") && str (obj (o, "owner"), "address") && !g_ascii_strcasecmp (str (obj (o, "owner"), "address"), gcal_conference_connection_get_email (connection)) && contains (arr (o, "allowedOnlineMeetingProviders"), "teamsForBusiness");
      if (id && *id && owner) json_array_add_object_element (eligible, json_object_ref (o));
    }
  guint count = json_array_get_length (eligible);
  json_object_set_array_member (journal, "eligibleCalendars", json_array_ref (eligible));
  g_print ("provider_google=%s\nprovider_microsoft=%s\ncalendar_count=%u\neligible_calendar_count=%u\n", google () ? "true" : "false", google () ? "false" : "true", items ? json_array_get_length (items) : 0, count);
  /* Never silently choose among a truncated/paginated or ambiguous collection. */
  if (str (calendars, "nextPageToken") || str (calendars, "@odata.nextLink") || !count || (selection < 0 && count != 1) || selection >= (gint) count)
    { save ("selection_required"); return FALSE; }
  JsonObject *calendar = json_array_get_object_element (eligible, selection < 0 ? 0 : selection);
  json_object_set_string_member (journal, "calendarId", str (calendar, "id"));
  g_autofree char *operation = g_uuid_string_random ();
  json_object_set_string_member (journal, "operation", operation);
  if (google ())
    {
      GString *id = g_string_new ("gcal");
      for (const char *p = operation; *p; p++) if (*p != '-') g_string_append_c (id, *p);
      json_object_set_string_member (journal, "expectedRemoteId", id->str);
      g_string_free (id, TRUE);
    }
  g_autoptr (GDateTime) now = g_date_time_new_now_utc ();
  g_autoptr (GDateTime) tomorrow = g_date_time_add_days (now, 1);
  g_autoptr (GDateTime) start = g_date_time_new_utc (g_date_time_get_year (tomorrow), g_date_time_get_month (tomorrow), g_date_time_get_day_of_month (tomorrow), 12, 0, 0);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 15);
  g_autofree char *a = g_date_time_format (start, "%Y%m%dT%H%M%SZ"), *b = g_date_time_format (end, "%Y%m%dT%H%M%SZ");
  g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:%s\r\nDTSTART:%s\r\nDTEND:%s\r\nSUMMARY:GNOME Calendar temporary integration test\r\nEND:VEVENT\r\n", operation, a, b);
  json_object_set_string_member (journal, "desiredIcs", ics);
  json_object_set_boolean_member (journal, "noAttendees", TRUE);
  if (!save ("prepared")) return FALSE;
  g_print ("prepared=true\nnetwork_mutations=false\n");
  return TRUE;
}
/* Test-local representation of upstream ESourceMicrosoft365Folder's ID. */
typedef struct { ESourceExtension parent; char *id; } DiagnosticM365Folder;
typedef ESourceExtensionClass DiagnosticM365FolderClass;
G_DEFINE_TYPE (DiagnosticM365Folder, diagnostic_m365_folder, E_TYPE_SOURCE_EXTENSION)
static void folder_set (GObject *o, guint i, const GValue *v, GParamSpec *p) { DiagnosticM365Folder *f = (void *) o; g_free (f->id); f->id = g_value_dup_string (v); }
static void folder_get (GObject *o, guint i, GValue *v, GParamSpec *p) { g_value_set_string (v, ((DiagnosticM365Folder *) o)->id); }
static void folder_finalize (GObject *o) { g_free (((DiagnosticM365Folder *) o)->id); G_OBJECT_CLASS (diagnostic_m365_folder_parent_class)->finalize (o); }
static void diagnostic_m365_folder_init (DiagnosticM365Folder *o) {}
static void diagnostic_m365_folder_class_init (DiagnosticM365FolderClass *c)
{
  GObjectClass *o = G_OBJECT_CLASS (c);
  o->set_property = folder_set; o->get_property = folder_get; o->finalize = folder_finalize;
  E_SOURCE_EXTENSION_CLASS (c)->name = "Microsoft365 Folder";
  g_object_class_install_property (o, 1, g_param_spec_string ("id", "ID", "ID", NULL, G_PARAM_READWRITE | E_SOURCE_PARAM_SETTING));
}
static ESource *source_new (void)
{
  const char *id = str (journal, "calendarId");
  if (!id || !*id) return NULL;
  ESource *s = e_source_new_with_uid ("developer-lifecycle-selected", NULL, NULL);
  if (google ()) e_source_resource_set_identity (e_source_get_extension (s, E_SOURCE_EXTENSION_RESOURCE), id);
  else
    {
      g_type_ensure (diagnostic_m365_folder_get_type ());
      e_source_backend_set_backend_name (e_source_get_extension (s, E_SOURCE_EXTENSION_CALENDAR), "microsoft365");
      g_object_set (e_source_get_extension (s, "Microsoft365 Folder"), "id", id, NULL);
    }
  return s;
}
static void store_receipt (GcalConferenceCalendarReceipt *receipt)
{
  g_autoptr (GVariant) value = gcal_conference_resource_serialize (receipt->resource);
  g_autofree char *text = g_variant_print (value, TRUE);
  json_object_set_string_member (journal, "resourceVariant", text);
  json_object_set_string_member (journal, "eventUid", receipt->event_uid);
}
static GcalConferenceResource *read_resource (void)
{
  const char *text = str (journal, "resourceVariant");
  if (!text) return NULL;
  g_autoptr (GVariant) v = g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), text, NULL, NULL, &failure);
  return v ? gcal_conference_resource_deserialize (v, &failure) : NULL;
}
/* Normalize only this diagnostic's zero-attendee, zero-alarm writable projection.
 * Organizer/status/meeting body are deliberately not put into a writable ICS.
 * Preserve server-normalized title, location, times, privacy and availability. */
static ECalComponent *snapshot (JsonObject *event)
{
  const char *id = str (event, "id"), *uid = str (journal, "eventUid");
  const char *title = str (event, google () ? "summary" : "subject");
  const char *start = str (obj (event, "start"), "dateTime"), *end = str (obj (event, "end"), "dateTime");
  JsonArray *attendees = arr (event, "attendees");
  if (!id || !uid || !title || !start || !end || (!invitation () && attendees && json_array_get_length (attendees))) return NULL;
  g_autoptr (GTimeZone) utc = g_time_zone_new_utc ();
  const char *zone = str (obj (event, "start"), "timeZone");
  const char *endzone = str (obj (event, "end"), "timeZone");
  /* Graph returns UTC for our explicitly UTC event. Reject unexpected zones. */
  if (!google () && ((zone && g_ascii_strcasecmp (zone, "UTC")) || (endzone && g_ascii_strcasecmp (endzone, "UTC")))) return NULL;
  g_autoptr (GDateTime) a = g_date_time_new_from_iso8601 (start, utc), b = g_date_time_new_from_iso8601 (end, utc);
  if (!a || !b) return NULL;
  g_autoptr (GDateTime) au = g_date_time_to_utc (a), bu = g_date_time_to_utc (b);
  g_autofree char *as = g_date_time_format (au, "%Y%m%dT%H%M%SZ"), *bs = g_date_time_format (bu, "%Y%m%dT%H%M%SZ");
  icalcomponent *ical = icalcomponent_new_vevent ();
  icalcomponent_add_property (ical, icalproperty_new_uid (uid));
  icalcomponent_add_property (ical, icalproperty_new_summary (title));
  icalcomponent_add_property (ical, icalproperty_new_dtstart (icaltime_from_string (as)));
  icalcomponent_add_property (ical, icalproperty_new_dtend (icaltime_from_string (bs)));
  const char *location = google () ? str (event, "location") : str (obj (event, "location"), "displayName");
  if (location && *location) icalcomponent_add_property (ical, icalproperty_new_location (location));
  const char *description = google () ? str (event, "description") : NULL;
  if (description && *description) icalcomponent_add_property (ical, icalproperty_new_description (description));
  const char *privacy = str (event, google () ? "visibility" : "sensitivity");
  icalcomponent_add_property (ical, icalproperty_new_class (!g_strcmp0 (privacy, "private") ? ICAL_CLASS_PRIVATE : !g_strcmp0 (privacy, "confidential") ? ICAL_CLASS_CONFIDENTIAL : ICAL_CLASS_PUBLIC));
  const char *busy = str (event, google () ? "transparency" : "showAs");
  icalcomponent_add_property (ical, icalproperty_new_transp (!g_strcmp0 (busy, google () ? "transparent" : "free") ? ICAL_TRANSP_TRANSPARENT : ICAL_TRANSP_OPAQUE));
  if (invitation ())
    {
      /* The actual organizer is read-only provider metadata. Keep it in the
       * durable JSON inspection, validate it here, never forge a writable ICS
       * ORGANIZER (the production adapter rejects that property). */
      JsonObject *owner = obj (event, "organizer");
      JsonArray *rules = arr (event, "recurrence");
      JsonObject *person = attendees && json_array_get_length (attendees) == 1 ? json_array_get_object_element (attendees, 0) : NULL;
      if (!google () || !yes (owner, "self") || g_strcmp0 (str (owner, "email"), invitation_account) ||
          !person || g_strcmp0 (str (person, "email"), invitation_recipient) ||
          yes (person, "resource") || yes (person, "optional") ||
          (json_object_has_member (person, "additionalGuests") && json_object_get_int_member (person, "additionalGuests") != 0) ||
          !rules || json_array_get_length (rules) != 1 ||
          str (event, "recurringEventId") || obj (event, "originalStartTime"))
        { icalcomponent_free (ical); return NULL; }
      JsonNode *rule = json_array_get_element (rules, 0);
      if (!JSON_NODE_HOLDS_VALUE (rule) || json_node_get_value_type (rule) != G_TYPE_STRING)
        { icalcomponent_free (ical); return NULL; }
      icalproperty *rrule = icalproperty_new_from_string (json_node_get_string (rule));
      struct icalrecurrencetype recurrence;
      g_autofree char *canonical = NULL;
      if (rrule && icalproperty_isa (rrule) == ICAL_RRULE_PROPERTY)
        { recurrence = icalproperty_get_rrule (rrule); canonical = icalrecurrencetype_as_string_r (&recurrence); }
      if (g_strcmp0 (canonical, "FREQ=WEEKLY;COUNT=2"))
        { if (rrule) icalproperty_free (rrule); icalcomponent_free (ical); return NULL; }
      icalcomponent_add_property (ical, rrule);
      const char *response = str (person, "responseStatus");
      icalparameter_partstat state = !g_strcmp0 (response, "accepted") ? ICAL_PARTSTAT_ACCEPTED :
        !g_strcmp0 (response, "declined") ? ICAL_PARTSTAT_DECLINED :
        !g_strcmp0 (response, "tentative") ? ICAL_PARTSTAT_TENTATIVE : ICAL_PARTSTAT_NEEDSACTION;
      if (response && strcmp (response, "needsAction") && state == ICAL_PARTSTAT_NEEDSACTION)
        { icalcomponent_free (ical); return NULL; }
      g_autofree char *person_uri = g_strconcat ("mailto:", invitation_recipient, NULL);
      icalproperty *person_property = icalproperty_new_attendee (person_uri);
      icalproperty_add_parameter (person_property, icalparameter_new_cutype (ICAL_CUTYPE_INDIVIDUAL));
      icalproperty_add_parameter (person_property, icalparameter_new_role (ICAL_ROLE_REQPARTICIPANT));
      icalproperty_add_parameter (person_property, icalparameter_new_partstat (state));
      icalproperty_add_parameter (person_property, icalparameter_new_rsvp (ICAL_RSVP_TRUE));
      const char *name = str (person, "displayName");
      if (name) icalproperty_add_parameter (person_property, icalparameter_new_cn (name));
      icalcomponent_add_property (ical, person_property);
    }
  char *text = icalcomponent_as_ical_string_r (ical);
  ECalComponent *component = e_cal_component_new_from_string (text);
  free (text); icalcomponent_free (ical);
  return component;
}
static gboolean remove_owned (GcalConferenceCalendarService *service, ESource *source, GcalConferenceResource *resource)
{
  if (!save ("deleting_unknown")) return FALSE;
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_remove_async (service, connection, str (journal, "accountKey"), source, resource, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = await (&pending);
  if (!gcal_conference_calendar_service_remove_finish (service, result, &failure)) return FALSE;
  if (!save ("deleted")) return FALSE;
  g_print ("delete_verified=true\n");
  return TRUE;
}
static GcalConferenceResource *recover_google_create (void)
{
  const char *id = str (journal, "expectedRemoteId"), *operation = str (journal, "operation");
  if (!google () || g_strcmp0 (str (journal, "phase"), "creating_unknown") || !id || !operation) return NULL;
  g_autofree char *uri = event_uri (id);
  g_autoptr (JsonObject) event = get (uri);
  if (!event || g_strcmp0 (str (event, "id"), id) || !yes (obj (event, "organizer"), "self") ||
      g_strcmp0 (str (obj (obj (event, "extendedProperties"), "private"), "gcalOperation"), operation) || !str (event, "iCalUID")) return NULL;
  const char *join = str (event, "hangoutLink");
  if (!join) return NULL;
  GcalConferenceCalendarReceipt receipt = {
    .resource = gcal_conference_resource_new ("meet", str (journal, "uuid"), str (journal, "subject"), str (journal, "issuer"), id, join, NULL),
    .event_uid = (char *) str (event, "iCalUID")
  };
  store_receipt (&receipt);
  json_object_set_object_member (journal, "recoveredEvent", json_object_ref (event));
  if (!save ("recovered_for_cleanup")) { gcal_conference_resource_free (receipt.resource); return NULL; }
  return receipt.resource;
}
static gboolean run (gboolean cleanup)
{
  const char *phase = str (journal, "phase");
  if (!phase || (!cleanup && strcmp (phase, "prepared")) || !strcmp (phase, "deleted")) return FALSE;
  if (!identify ()) return FALSE;
  g_autoptr (ESource) source = source_new ();
  if (!source) return FALSE;
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new (str (journal, "provider"), auth, TRUE);
  if (cleanup)
    {
      g_autoptr (GcalConferenceResource) resource = read_resource ();
      /* Google has a deterministic exact operation ID; recover only when its
       * private operation marker and server ownership both agree. Graph unknown
       * creates have no confirmed ID, so remain retained for manual recovery. */
      if (!resource && !failure) resource = recover_google_create ();
      return resource && remove_owned (service, source, resource);
    }
  const char *ics = str (journal, "desiredIcs"), *operation = str (journal, "operation");
  if (!ics || !operation || !g_uuid_string_is_valid (operation) || !yes (journal, "noAttendees")) return FALSE;
  g_autoptr (ECalComponent) desired = e_cal_component_new_from_string (ics);
  if (!desired) return FALSE;
  icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (desired)));
  if (icalcomponent_count_properties (native, ICAL_ATTENDEE_PROPERTY)) return FALSE;
  if (!save ("creating_unknown")) return FALSE;
  GAsyncResult *pending = NULL;
  gcal_conference_calendar_service_save_async (service, connection, str (journal, "accountKey"), source, desired, NULL, NULL, operation, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = await (&pending);
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &failure);
  if (!receipt) return FALSE;
  store_receipt (receipt);
  if (!save ("created")) return FALSE;
  g_print ("create_verified=true\n");
  g_autofree char *uri = event_uri (receipt->resource->remote_id);
  g_autoptr (JsonObject) actual = get (uri);
  if (!actual || g_strcmp0 (str (actual, "id"), receipt->resource->remote_id) || g_strcmp0 (str (actual, google () ? "iCalUID" : "id"), receipt->event_uid)) return FALSE;
  json_object_set_object_member (journal, "createdEvent", json_object_ref (actual));
  g_autoptr (ECalComponent) before = snapshot (actual);
  if (!before) { save ("inspection_unsupported"); return FALSE; }
  g_autofree char *normalized = e_cal_component_get_as_string (before);
  json_object_set_string_member (journal, "beforeIcs", normalized);
  if (!save ("inspected")) return FALSE;
  g_print ("exact_event_inspected=true\n");
  g_autoptr (ECalComponent) updated = e_cal_component_clone (before);
  icalcomponent *updated_native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (updated)));
  icalcomponent_set_summary (updated_native, "GNOME Calendar temporary integration test updated");
  g_autofree char *updated_ics = e_cal_component_get_as_string (updated);
  json_object_set_string_member (journal, "updatedIcs", updated_ics);
  if (!save ("updating_unknown")) return FALSE;
  gcal_conference_calendar_service_save_async (service, connection, str (journal, "accountKey"), source, updated, before, receipt->resource, operation, NULL, done, &pending);
  g_autoptr (GAsyncResult) update_result = await (&pending);
  g_autoptr (GcalConferenceCalendarReceipt) updated_receipt = gcal_conference_calendar_service_save_finish (service, update_result, &failure);
  if (!updated_receipt || g_strcmp0 (receipt->resource->remote_id, updated_receipt->resource->remote_id) || g_strcmp0 (receipt->event_uid, updated_receipt->event_uid)) return FALSE;
  store_receipt (updated_receipt);
  if (!save ("updated")) return FALSE;
  g_autoptr (JsonObject) final = get (uri);
  if (!final || g_strcmp0 (str (final, "id"), receipt->resource->remote_id) || g_strcmp0 (str (final, google () ? "summary" : "subject"), "GNOME Calendar temporary integration test updated")) return FALSE;
  json_object_set_object_member (journal, "updatedEvent", json_object_ref (final));
  if (!save ("update_verified")) return FALSE;
  g_print ("update_verified=true\n");
  return remove_owned (service, source, updated_receipt->resource);
}
/* Only these phases can proceed. Unknown outcomes reconcile by exact GET;
 * no unknown create or update is ever redispatched. */
static gboolean invitation_phase (const char *phase)
{
  const char *allowed[] = { "prepared_invitation", "creating_unknown_invitation", "created_invitation",
    "inspected_invitation", "updating_unknown_invitation", "updated_invitation",
    "update_verified_invitation", "deleting_unknown_invitation", NULL };
  for (guint i = 0; phase && allowed[i]; i++) if (!strcmp (phase, allowed[i])) return TRUE;
  return FALSE;
}
static gboolean invitation_step_allowed (const char *phase, const char *step)
{
  if (!invitation_phase (phase) || !step) return FALSE;
  if (!strcmp (step, "create"))
    return !strcmp (phase, "prepared_invitation") || !strcmp (phase, "creating_unknown_invitation") ||
           !strcmp (phase, "created_invitation") || !strcmp (phase, "inspected_invitation");
  if (!strcmp (step, "update"))
    return !strcmp (phase, "inspected_invitation") || !strcmp (phase, "updating_unknown_invitation") ||
           !strcmp (phase, "updated_invitation") || !strcmp (phase, "update_verified_invitation");
  if (!strcmp (step, "cancel"))
    return !strcmp (phase, "update_verified_invitation") || !strcmp (phase, "deleting_unknown_invitation");
  return FALSE;
}
static GcalConferenceResource *invitation_resource (JsonObject *event)
{
  const char *id = str (event, "id"), *join = str (event, "hangoutLink");
  if (g_strcmp0 (id, str (journal, "expectedRemoteId")) || !str (event, "iCalUID") ||
      g_strcmp0 (str (obj (obj (event, "extendedProperties"), "private"), "gcalOperation"), str (journal, "operation")) ||
      g_strcmp0 (str (event, "status"), "confirmed") || !join ||
      !gcal_conference_event_validate_join_uri ("meet", join)) return NULL;
  const char *known_uid = str (journal, "eventUid");
  if (known_uid && strcmp (known_uid, str (event, "iCalUID"))) return NULL;
  json_object_set_string_member (journal, "eventUid", str (event, "iCalUID"));
  GcalConferenceResource *resource = gcal_conference_resource_new ("meet", str (journal, "uuid"),
    str (journal, "subject"), str (journal, "issuer"), id, join, NULL);
  resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE |
    GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  return resource;
}
static gboolean invitation_matches (ECalComponent *component, const char *join, gboolean updated)
{
  icalcomponent *ical = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (component)));
  g_autofree char *description = updated ? g_strdup_printf ("%s\nMeet: %s", invitation_description, join) : g_strdup (invitation_description);
  return !g_strcmp0 (icalcomponent_get_summary (ical), updated ? invitation_updated_title : invitation_title) &&
    !g_strcmp0 (icalcomponent_get_description (ical), description) &&
    !icaltime_compare (icalcomponent_get_dtstart (ical), icaltime_from_string (updated ? "20261116T123000Z" : "20261116T120000Z")) &&
    !icaltime_compare (icalcomponent_get_dtend (ical), icaltime_from_string (updated ? "20261116T124500Z" : "20261116T121500Z"));
}
static gboolean run_invitation (const char *step)
{
  g_autofree char *phase = g_strdup (str (journal, "phase"));
  if (!valid_invitation_fixture () || !invitation_step_allowed (phase, step) ||
      g_strcmp0 (str (journal, "calendarId"), invitation_account)) return FALSE;
  if (!identify () || g_ascii_strcasecmp (gcal_conference_connection_get_email (connection), invitation_account)) return FALSE;
  g_autoptr (ESource) source = source_new ();
  if (!source) return FALSE;
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", auth, TRUE);
  const char *operation = str (journal, "operation");
  GAsyncResult *pending = NULL;
  if (!strcmp (phase, "prepared_invitation"))
    {
      g_autoptr (ECalComponent) desired = e_cal_component_new_from_string (str (journal, "desiredIcs"));
      if (!desired || !save ("creating_unknown_invitation")) return FALSE;
      gcal_conference_calendar_service_save_async (service, connection, str (journal, "accountKey"), source,
        desired, NULL, NULL, operation, NULL, done, &pending);
      g_autoptr (GAsyncResult) result = await (&pending);
      g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &failure);
      if (!receipt) return FALSE;
      if (g_strcmp0 (receipt->resource->remote_id, str (journal, "expectedRemoteId"))) return FALSE;
      store_receipt (receipt);
      if (!save ("created_invitation")) return FALSE;
      g_print ("create_verified=true\n");
    }
  g_autofree char *uri = event_uri (str (journal, "expectedRemoteId"));
  g_autoptr (JsonObject) actual = get (uri);
  if (!actual)
    {
      if (!strcmp (phase, "deleting_unknown_invitation") && !failure && (last_status == 404 || last_status == 410))
        { g_print ("delete_verified=true\n"); return save ("deleted_invitation"); }
      return FALSE;
    }
  if (!strcmp (phase, "deleting_unknown_invitation") &&
      !g_strcmp0 (str (actual, "id"), str (journal, "expectedRemoteId")) &&
      !g_strcmp0 (str (actual, "status"), "cancelled"))
    { g_print ("delete_verified=true\n"); return save ("deleted_invitation"); }
  g_autoptr (GcalConferenceResource) resource = invitation_resource (actual);
  if (!resource) return FALSE;
  g_autoptr (ECalComponent) before = snapshot (actual);
  if (!before) return FALSE;
  gboolean already_updated = invitation_matches (before, resource->join_uri, TRUE);
  gboolean unknown_update = !strcmp (phase, "updating_unknown_invitation");
  gboolean after_update = unknown_update || !strcmp (phase, "updated_invitation") ||
    !strcmp (phase, "update_verified_invitation") || !strcmp (phase, "deleting_unknown_invitation");
  if ((after_update && !already_updated) || (!already_updated && !invitation_matches (before, resource->join_uri, FALSE))) return FALSE;
  /* Full server JSON preserves actual organizer and participant metadata. The
   * normalized attendee/RRULE projection is never accepted from the journal. */
  json_object_set_object_member (journal, already_updated ? "updatedEvent" : "createdEvent", json_object_ref (actual));
  GcalConferenceCalendarReceipt restored = { resource, (char *) str (journal, "eventUid") };
  store_receipt (&restored);
  g_autofree char *before_ics = e_cal_component_get_as_string (before);
  json_object_set_string_member (journal, "beforeIcs", before_ics);
  if (!strcmp (step, "create"))
    {
      if (already_updated || !save ("inspected_invitation")) return FALSE;
      g_print ("create_inspected=true\npaused_for_recipient_create_inspection=true\n");
      return TRUE;
    }
  if (!already_updated)
    {
      if (!save ("inspected_invitation")) return FALSE;
      g_autoptr (ECalComponent) updated = e_cal_component_clone (before);
      icalcomponent *ical = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (updated)));
      icalcomponent_set_summary (ical, invitation_updated_title);
      icalcomponent_set_dtstart (ical, icaltime_from_string ("20261116T123000Z"));
      icalcomponent_set_dtend (ical, icaltime_from_string ("20261116T124500Z"));
      g_autofree char *description = g_strdup_printf ("%s\nMeet: %s", invitation_description, resource->join_uri);
      icalcomponent_set_description (ical, description);
      g_autofree char *updated_ics = e_cal_component_get_as_string (updated);
      json_object_set_string_member (journal, "updatedIcs", updated_ics);
      if (!save ("updating_unknown_invitation")) return FALSE;
      gcal_conference_calendar_service_save_async (service, connection, str (journal, "accountKey"), source,
        updated, before, resource, operation, NULL, done, &pending);
      g_autoptr (GAsyncResult) result = await (&pending);
      g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (service, result, &failure);
      if (!receipt || g_strcmp0 (receipt->resource->remote_id, resource->remote_id) ||
          g_strcmp0 (receipt->resource->join_uri, resource->join_uri) ||
          g_strcmp0 (receipt->event_uid, str (journal, "eventUid"))) return FALSE;
      store_receipt (receipt);
      if (!save ("updated_invitation")) return FALSE;
      g_clear_pointer (&actual, json_object_unref);
      actual = get (uri);
      g_clear_object (&before);
      before = actual ? snapshot (actual) : NULL;
      g_autoptr (GcalConferenceResource) checked = actual ? invitation_resource (actual) : NULL;
      if (!checked || !before || g_strcmp0 (checked->join_uri, resource->join_uri) ||
          !invitation_matches (before, resource->join_uri, TRUE)) return FALSE;
      json_object_set_object_member (journal, "updatedEvent", json_object_ref (actual));
    }
  if (!save ("update_verified_invitation")) return FALSE;
  g_print ("exact_event_inspected=true\nupdate_verified=true\n");
  if (strcmp (step, "cancel"))
    { g_print ("paused_for_recipient_update_inspection=true\n"); return TRUE; }
  if (!save ("deleting_unknown_invitation")) return FALSE;
  gcal_conference_calendar_service_remove_async (service, connection, str (journal, "accountKey"), source,
    resource, NULL, done, &pending);
  g_autoptr (GAsyncResult) removed = await (&pending);
  if (!gcal_conference_calendar_service_remove_finish (service, removed, &failure)) return FALSE;
  if (!save ("deleted_invitation")) return FALSE;
  g_print ("delete_verified=true\nrecipient_delivery_requires_recipient_confirmation=true\n");
  return TRUE;
}
static gboolean invitation_plan (void)
{
  int fd = open (path, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return FALSE;
  close (fd);
  journal = json_object_new ();
  json_object_set_string_member (journal, "provider", "meet");
  g_autofree char *operation = g_uuid_string_random ();
  json_object_set_string_member (journal, "operation", operation);
  GString *id = g_string_new ("gcal");
  for (const char *p = operation; *p; p++) if (*p != '-') g_string_append_c (id, *p);
  json_object_set_string_member (journal, "expectedRemoteId", id->str);
  g_string_free (id, TRUE);
  set_invitation_fixture ();
  if (!save ("plan_only")) return FALSE;
  g_print ("prepared_plan=true\nnetwork_mutations=false\nidentity_not_yet_verified=true\n");
  return TRUE;
}
static gboolean self_test (void)
{
  const char *providers[] = { "meet", "teams" };
  const char *events[] = {
    "{\"id\":\"fixture-id\",\"summary\":\"Fixture\",\"start\":{\"dateTime\":\"2026-11-09T12:00:00+00:00\"},\"end\":{\"dateTime\":\"2026-11-09T12:15:00+00:00\"},\"organizer\":{\"self\":true},\"status\":\"confirmed\",\"reminders\":{\"useDefault\":false}}",
    "{\"id\":\"fixture-id\",\"subject\":\"Fixture\",\"start\":{\"dateTime\":\"2026-11-09T12:00:00.0000000\",\"timeZone\":\"UTC\"},\"end\":{\"dateTime\":\"2026-11-09T12:15:00.0000000\",\"timeZone\":\"UTC\"},\"body\":{\"contentType\":\"html\",\"content\":\"Generated meeting body\"},\"sensitivity\":\"normal\",\"showAs\":\"busy\",\"isReminderOn\":false}"
  };
  for (guint i = 0; i < G_N_ELEMENTS (providers); i++)
    {
      journal = json_object_new ();
      json_object_set_string_member (journal, "provider", providers[i]);
      json_object_set_string_member (journal, "eventUid", "fixture-uid");
      g_autoptr (JsonParser) parser = json_parser_new ();
      if (!json_parser_load_from_data (parser, events[i], -1, NULL)) return FALSE;
      g_autoptr (ECalComponent) normalized = snapshot (json_node_get_object (json_parser_get_root (parser)));
      if (!normalized) return FALSE;
      icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (normalized)));
      if (icalcomponent_count_properties (native, ICAL_ORGANIZER_PROPERTY) || icalcomponent_count_properties (native, ICAL_STATUS_PROPERTY) ||
          (!i && g_strcmp0 (icalcomponent_get_uid (native), "fixture-uid")) ||
          (i && icalcomponent_count_properties (native, ICAL_DESCRIPTION_PROPERTY))) return FALSE;
      g_autoptr (GBytes) payload = gcal_conference_calendar_payload_new (providers[i], normalized, "887a2fba-60a5-4f88-91ce-c1a113f2732b", FALSE, NULL);
      if (!payload) return FALSE;
      gsize size;
      const char *data = g_bytes_get_data (payload, &size);
      if (!json_parser_load_from_data (parser, data, size, NULL)) return FALSE;
      JsonObject *projection = json_node_get_object (json_parser_get_root (parser));
      if (g_strcmp0 (str (projection, i ? "subject" : "summary"), "Fixture") ||
          (i && json_object_has_member (projection, "body"))) return FALSE;
      g_autoptr (GcalConferenceResource) resource = gcal_conference_resource_new (providers[i], "887a2fba-60a5-4f88-91ce-c1a113f2732b", "fixture-subject", "fixture-issuer", "fixture-id", "fixture-join", NULL);
      resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT | GCAL_CONFERENCE_CAPABILITY_DELETE;
      GcalConferenceCalendarReceipt receipt = { resource, "fixture-uid" };
      store_receipt (&receipt);
      g_autoptr (GcalConferenceResource) restored = read_resource ();
      if (!restored || restored->capabilities != resource->capabilities || g_strcmp0 (restored->remote_id, resource->remote_id)) return FALSE;
      g_clear_pointer (&journal, json_object_unref);
    }
  g_print ("snapshot_normalization_verified=true\nresource_variant_roundtrip_verified=true\nnetwork_mutations=false\n");
  return TRUE;
}
static gboolean self_test_invitation (void)
{
  journal = json_object_new ();
  const char *operation = "887a2fba-60a5-4f88-91ce-c1a113f2732b";
  json_object_set_string_member (journal, "provider", "meet");
  json_object_set_string_member (journal, "operation", operation);
  json_object_set_string_member (journal, "expectedRemoteId", "gcal887a2fba60a54f8891cec1a113f2732b");
  json_object_set_string_member (journal, "eventUid", "fixture-uid");
  set_invitation_fixture ();
  if (!valid_invitation_fixture ()) return FALSE;
  g_autoptr (ECalComponent) desired = e_cal_component_new_from_string (str (journal, "desiredIcs"));
  g_autoptr (GBytes) payload = gcal_conference_calendar_payload_new ("meet", desired, operation, TRUE, &failure);
  if (!payload) return FALSE;
  gsize length;
  const char *data = g_bytes_get_data (payload, &length);
  g_autoptr (JsonParser) parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, data, length, NULL)) return FALSE;
  JsonObject *projection = json_node_get_object (json_parser_get_root (parser));
  if (g_strcmp0 (str (projection, "summary"), invitation_title) ||
      g_strcmp0 (str (projection, "description"), invitation_description) ||
      !arr (projection, "attendees") || json_array_get_length (arr (projection, "attendees")) != 1 ||
      g_strcmp0 (str (json_array_get_object_element (arr (projection, "attendees"), 0), "email"), invitation_recipient) ||
      !arr (projection, "recurrence") || json_array_get_length (arr (projection, "recurrence")) != 1) return FALSE;
  /* A complete server response fixture includes actual attendee response/name,
   * organizer, raw recurrence, and a genuine-shape managed join URI. */
  json_object_set_string_member (projection, "id", str (journal, "expectedRemoteId"));
  json_object_set_string_member (projection, "iCalUID", "fixture-uid");
  json_object_set_string_member (projection, "status", "confirmed");
  json_object_set_string_member (projection, "hangoutLink", "https://meet.google.com/abc-defg-hij");
  JsonObject *owner = json_object_new ();
  json_object_set_string_member (owner, "email", invitation_account);
  json_object_set_boolean_member (owner, "self", TRUE);
  json_object_set_object_member (projection, "organizer", owner);
  JsonObject *person = json_array_get_object_element (arr (projection, "attendees"), 0);
  json_object_set_string_member (person, "responseStatus", "accepted");
  json_object_set_string_member (person, "displayName", "Recipient, café");
  g_autoptr (ECalComponent) normalized = snapshot (projection);
  if (!normalized || !invitation_matches (normalized, "https://meet.google.com/abc-defg-hij", FALSE)) return FALSE;
  icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (normalized)));
  icalproperty *attendee = icalcomponent_get_first_property (native, ICAL_ATTENDEE_PROPERTY);
  if (!attendee || icalparameter_get_partstat (icalproperty_get_first_parameter (attendee, ICAL_PARTSTAT_PARAMETER)) != ICAL_PARTSTAT_ACCEPTED ||
      icalcomponent_count_properties (native, ICAL_RRULE_PROPERTY) != 1 ||
      icalcomponent_count_properties (native, ICAL_ORGANIZER_PROPERTY)) return FALSE;
  g_autoptr (GBytes) update = gcal_conference_calendar_payload_new ("meet", normalized, operation, FALSE, &failure);
  if (!update) return FALSE;
  json_object_set_string_member (person, "email", "unapproved@example.com");
  g_autoptr (ECalComponent) rejected_recipient = snapshot (projection);
  if (rejected_recipient) return FALSE;
  json_object_set_string_member (person, "email", invitation_recipient);
  json_object_set_string_member (owner, "email", "different-organizer@example.com");
  g_autoptr (ECalComponent) rejected_owner = snapshot (projection);
  if (rejected_owner) return FALSE;
  json_object_set_string_member (journal, "recipient", "unapproved@example.com");
  if (valid_invitation_fixture () || invitation_phase ("plan_only") || invitation_phase ("deleted_invitation") ||
      !invitation_phase ("creating_unknown_invitation") || !invitation_phase ("updating_unknown_invitation") ||
      !invitation_phase ("deleting_unknown_invitation")) return FALSE;
  if (invitation_step_allowed ("creating_unknown_invitation", "update") ||
      invitation_step_allowed ("updating_unknown_invitation", "create") ||
      invitation_step_allowed ("prepared_invitation", "cancel") ||
      invitation_step_allowed ("deleted_invitation", "cancel") ||
      !invitation_step_allowed ("creating_unknown_invitation", "create") ||
      !invitation_step_allowed ("updating_unknown_invitation", "update") ||
      !invitation_step_allowed ("deleting_unknown_invitation", "cancel")) return FALSE;
  g_print ("invitation_serialization_verified=true\ninvitation_boundaries_verified=true\nnetwork_mutations=false\n");
  g_clear_pointer (&journal, json_object_unref);
  return TRUE;
}
int main (int argc, char **argv)
{
  umask (077);
  if (g_getenv ("CALENDAR_INVITATION_ACCOUNT") && *g_getenv ("CALENDAR_INVITATION_ACCOUNT"))
    invitation_account = g_getenv ("CALENDAR_INVITATION_ACCOUNT");
  if (g_getenv ("CALENDAR_INVITATION_RECIPIENT") && *g_getenv ("CALENDAR_INVITATION_RECIPIENT"))
    invitation_recipient = g_getenv ("CALENDAR_INVITATION_RECIPIENT");
  if (argc == 2 && !strcmp (argv[1], "--self-test-invitation")) return self_test_invitation () ? 0 : 1;
  if (argc == 2 && !strcmp (argv[1], "--self-test")) return self_test () ? 0 : 1;
  if ((!g_file_test ("/run/.containerenv", G_FILE_TEST_EXISTS) && !g_file_test ("/.dockerenv", G_FILE_TEST_EXISTS)) || argc < 3) return 2;
  if (argc == 3 && !strcmp (argv[1], "--invitation-plan"))
    { path = argv[2]; return invitation_plan () ? 0 : 1; }
  gboolean preparing_invitation = !strcmp (argv[1], "--prepare-invitation");
  gboolean stepping = !strcmp (argv[1], "--invitation-step");
  gboolean preparing = !strcmp (argv[1], "--prepare") || preparing_invitation, cleanup = !strcmp (argv[1], "--cleanup");
  if (stepping)
    {
      if (argc != 4 || (strcmp (argv[2], "create") && strcmp (argv[2], "update") && strcmp (argv[2], "cancel"))) return 2;
    }
  else
  if ((preparing && (argc < 5 || argc > 6 || (strcmp (argv[2], "meet") && strcmp (argv[2], "teams")))) || (!preparing && (!cleanup && strcmp (argv[1], "--run"))) || (!preparing && argc != 3)) return 2;
  if (preparing_invitation && strcmp (argv[2], "meet")) return 2;
  path = argv[stepping ? 3 : preparing ? 3 : 2];
  g_autofree char *lock_path = g_strconcat (path, ".lock", NULL);
  int lock = open (lock_path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
  struct stat st;
  if (lock < 0 || fstat (lock, &st) < 0 || st.st_uid != getuid () || !S_ISREG (st.st_mode) || (st.st_mode & 077) || flock (lock, LOCK_EX | LOCK_NB) < 0) return 1;
  if (stepping)
    {
      g_autoptr (JsonNode) node = load (path);
      if (!node || !JSON_NODE_HOLDS_OBJECT (node)) { close (lock); return 1; }
      journal = json_object_ref (json_node_get_object (node));
      if (!valid_invitation_fixture () || !invitation_step_allowed (str (journal, "phase"), argv[2])) { close (lock); return 1; }
    }
  g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &failure);
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  if (!bus) { g_print ("private_bus_ready=false\nerror_code=%d\n", failure ? failure->code : -1); g_clear_error (&failure); close (lock); return 1; }
  auth = gcal_conference_workstation_new (http, bus);
  gboolean success = FALSE;
  if (preparing)
    {
      gint selection = -1;
      if (argc == 6)
        {
          errno = 0;
          char *end; gint64 v = g_ascii_strtoll (argv[5], &end, 10);
          if (end == argv[5] || *end || errno == ERANGE || v < 0 || v > G_MAXINT) { close (lock); return 2; }
          selection = v;
        }
      success = prepare (argv[2], argv[4], selection);
      if (success && preparing_invitation)
        {
          success = !g_ascii_strcasecmp (gcal_conference_connection_get_email (connection), invitation_account) &&
                    !g_strcmp0 (str (journal, "calendarId"), invitation_account);
          if (success) { set_invitation_fixture (); success = save ("prepared_invitation"); }
          else save ("invitation_account_rejected");
        }
    }
  else if (stepping) success = run_invitation (argv[2]);
  else
    {
      g_autoptr (JsonNode) node = load (path);
      if (node && JSON_NODE_HOLDS_OBJECT (node)) { journal = json_object_ref (json_node_get_object (node)); success = !invitation () && run (cleanup); }
    }
  if (!success) g_print ("completed=false\nerror_code=%d\nhttp_status=%u\n", failure ? failure->code : -1, last_status);
  g_clear_error (&failure);
  g_clear_object (&connection); g_clear_object (&auth);
  g_clear_pointer (&journal, json_object_unref);
  close (lock);
  return success ? 0 : 1;
}
