/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-calendar-payload.h"
#include <json-glib/json-glib.h>
#include <libical/ical.h>

/* Provider contracts:
 * https://developers.google.com/workspace/calendar/api/v3/reference/events
 * https://learn.microsoft.com/en-us/graph/api/resources/event?view=graph-rest-1.0
 * https://learn.microsoft.com/en-us/graph/api/event-update?view=graph-rest-1.0
 */

/* Every check below fails with one of these messages; the editor names the
 * check by its refusal, never by this text (#77). A message missing here
 * reads as UNSPECIFIED, and the editor says the generic sentence: so does
 * "Invalid conferencing calendar request", a caller's mistake, not the
 * event's. */
static const struct
{
  const char *message;
  GcalConferenceRefusal refusal;
} checks[] = {
  { "Only calendar events can be saved with conferencing", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "Event property parameters cannot be preserved", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "This event contains properties the calendar API cannot preserve", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "This event is too large for the calendar API", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "Multiple values cannot be preserved by the calendar API", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "Unsupported event privacy", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "Unsupported availability", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
  { "Both start and end times are required", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES },
  { "Invalid event time", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES },
  { "Event end must follow its start", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES },
  { "All-day events are not supported for conferencing", GCAL_CONFERENCE_REFUSAL_CALENDAR_ALL_DAY },
  { "Floating or custom event timezones cannot be preserved", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMEZONE },
  { "Recurring Teams events cannot be preserved", GCAL_CONFERENCE_REFUSAL_CALENDAR_REPEAT },
  { "This recurrence cannot be preserved by Google Calendar", GCAL_CONFERENCE_REFUSAL_CALENDAR_REPEAT },
  { "Attendee settings cannot be preserved by the calendar API", GCAL_CONFERENCE_REFUSAL_CALENDAR_GUESTS },
  { "Only display reminders before the event start can be preserved", GCAL_CONFERENCE_REFUSAL_CALENDAR_REMINDERS },
  { "Editing Teams meeting notes requires preserving the server meeting body", GCAL_CONFERENCE_REFUSAL_CALENDAR_TEAMS_NOTES },
  { "The selected calendar cannot be mapped safely to the calendar API", GCAL_CONFERENCE_REFUSAL_CALENDAR_SELECTED },
};

static gboolean
unsupported (GError **error, const char *message)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, message);
  return FALSE;
}

GcalConferenceRefusal
gcal_conference_calendar_payload_get_refusal (const GError *error)
{
  if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
    return GCAL_CONFERENCE_REFUSAL_NONE;
  for (guint i = 0; i < G_N_ELEMENTS (checks); i++)
    if (g_str_equal (error->message, checks[i].message))
      return checks[i].refusal;
  return GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
}

static void
string_member (JsonObject *object, const char *key, const char *value)
{
  json_object_set_string_member (object, key, value ? value : "");
}

static const char *
value (icalcomponent *ical, icalproperty_kind kind)
{
  icalproperty *p = icalcomponent_get_first_property (ical, kind);
  return p ? icalproperty_get_value_as_string (p) : NULL;
}

/* Explicit allowlist: unsupported semantics must never silently disappear. */
static gboolean
validate (icalcomponent *ical, gboolean google, gboolean creating, GError **error)
{
  icalproperty *p;
  if (icalcomponent_isa (ical) != ICAL_VEVENT_COMPONENT)
    return unsupported (error, "Only calendar events can be saved with conferencing");
  for (p = icalcomponent_get_first_property (ical, ICAL_ANY_PROPERTY); p;
       p = icalcomponent_get_next_property (ical, ICAL_ANY_PROPERTY))
    {
      if (icalproperty_isa (p) != ICAL_ATTENDEE_PROPERTY)
        for (icalparameter *param = icalproperty_get_first_parameter (p, ICAL_ANY_PARAMETER);
             param; param = icalproperty_get_next_parameter (p, ICAL_ANY_PARAMETER))
          {
            gboolean time = icalproperty_isa (p) == ICAL_DTSTART_PROPERTY ||
                            icalproperty_isa (p) == ICAL_DTEND_PROPERTY ||
                            (google && (icalproperty_isa (p) == ICAL_RDATE_PROPERTY ||
                                        icalproperty_isa (p) == ICAL_EXDATE_PROPERTY));
            /* A date start or end is an all-day event: say so (#77). */
            if ((icalproperty_isa (p) == ICAL_DTSTART_PROPERTY || icalproperty_isa (p) == ICAL_DTEND_PROPERTY) &&
                icalparameter_isa (param) == ICAL_VALUE_PARAMETER && icalparameter_get_value (param) == ICAL_VALUE_DATE)
              return unsupported (error, "All-day events are not supported for conferencing");
            if (!(time && (icalparameter_isa (param) == ICAL_TZID_PARAMETER ||
                           (icalparameter_isa (param) == ICAL_VALUE_PARAMETER &&
                            icalparameter_get_value (param) == ICAL_VALUE_DATETIME))))
              return unsupported (error, "Event property parameters cannot be preserved");
          }
      switch (icalproperty_isa (p))
        {
        case ICAL_RRULE_PROPERTY:
        case ICAL_RDATE_PROPERTY:
        case ICAL_EXDATE_PROPERTY:
          if (!google)
            return unsupported (error, "Recurring Teams events cannot be preserved");
          break;
        case ICAL_UID_PROPERTY:
        case ICAL_DTSTAMP_PROPERTY:
        case ICAL_CREATED_PROPERTY:
        case ICAL_LASTMODIFIED_PROPERTY:
        case ICAL_SEQUENCE_PROPERTY:
        case ICAL_SUMMARY_PROPERTY:
        case ICAL_DESCRIPTION_PROPERTY:
        case ICAL_LOCATION_PROPERTY:
        case ICAL_DTSTART_PROPERTY:
        case ICAL_DTEND_PROPERTY:
        case ICAL_TRANSP_PROPERTY:
        case ICAL_CLASS_PROPERTY:
        case ICAL_ATTENDEE_PROPERTY:
          break;
        default:
          return unsupported (error, "This event contains properties the calendar API cannot preserve");
        }
    }
  const icalproperty_kind single[] = { ICAL_DTSTART_PROPERTY, ICAL_DTEND_PROPERTY,
                                       ICAL_SUMMARY_PROPERTY, ICAL_DESCRIPTION_PROPERTY, ICAL_LOCATION_PROPERTY,
                                       ICAL_TRANSP_PROPERTY, ICAL_CLASS_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (single); i++)
    if (icalcomponent_count_properties (ical, single[i]) > 1)
      return unsupported (error, "Multiple values cannot be preserved by the calendar API");
  if (!google && !creating && value (ical, ICAL_DESCRIPTION_PROPERTY) &&
      *value (ical, ICAL_DESCRIPTION_PROPERTY))
    return unsupported (error, "Editing Teams meeting notes requires preserving the server meeting body");
  return TRUE;
}

static gboolean
add_time (JsonObject *root, icalcomponent *ical, icalproperty_kind kind, const char *member, gboolean google, struct icaltimetype *out_time, GError **error)
{
  icalproperty *p = icalcomponent_get_first_property (ical, kind);
  if (!p)
    return unsupported (error, "Both start and end times are required");
  struct icaltimetype t = icalproperty_get_datetime_with_component (p, ical);
  if (icaltime_is_null_time (t) || !icaltime_is_valid_time (t))
    return unsupported (error, "Invalid event time");
  icalparameter *tz = icalproperty_get_first_parameter (p, ICAL_TZID_PARAMETER);
  const char *zone = tz ? icalparameter_get_tzid (tz) : NULL;
  gboolean utc = icaltime_is_utc (t);
  icaltimezone *builtin = (!utc && zone) ? icaltimezone_get_builtin_timezone (zone) : NULL;
  if (!t.is_date && !utc && !builtin)
    return unsupported (error, "Floating or custom event timezones cannot be preserved");
  if (t.is_date)
    return unsupported (error, "All-day events are not supported for conferencing");
  t.zone = utc ? icaltimezone_get_utc_timezone () : builtin;
  if (out_time)
    *out_time = t;
  g_autofree char *stamp = g_strdup_printf ("%04d-%02d-%02dT%02d:%02d:%02d%s",
                                            t.year, t.month, t.day, t.hour, t.minute, t.second, google && utc ? "Z" : "");
  JsonObject *out = json_object_new ();
  string_member (out, "dateTime", stamp);
  string_member (out, "timeZone", utc ? "UTC" : zone);
  json_object_set_object_member (root, member, out);
  return TRUE;
}

/* Google accepts RFC5545 content lines, excluding DTSTART/DTEND. Keep local
 * wall times and TZIDs: expanding to UTC dates would change DST recurrence. */
static gboolean
add_recurrence (JsonObject *root, icalcomponent *ical, gboolean creating, GError **error)
{
  JsonArray *rules = json_array_new ();
  if (icalcomponent_count_properties (ical, ICAL_RRULE_PROPERTY) > 1 ||
      (icalcomponent_count_properties (ical, ICAL_EXDATE_PROPERTY) &&
       !icalcomponent_count_properties (ical, ICAL_RRULE_PROPERTY) &&
       !icalcomponent_count_properties (ical, ICAL_RDATE_PROPERTY)))
    goto fail;
  for (icalproperty *p = icalcomponent_get_first_property (ical, ICAL_ANY_PROPERTY); p;
       p = icalcomponent_get_next_property (ical, ICAL_ANY_PROPERTY))
    {
      icalproperty_kind kind = icalproperty_isa (p);
      if (kind != ICAL_RRULE_PROPERTY && kind != ICAL_RDATE_PROPERTY && kind != ICAL_EXDATE_PROPERTY)
        continue;
      if (kind == ICAL_RRULE_PROPERTY)
        {
          struct icalrecurrencetype rule = icalproperty_get_rrule (p);
          const char *v = icalproperty_get_value_as_string (p);
          if (rule.freq == ICAL_NO_RECURRENCE || rule.interval < 1 || rule.count < 0 ||
              (rule.count && !icaltime_is_null_time (rule.until)) ||
              (!icaltime_is_null_time (rule.until) && (!icaltime_is_valid_time (rule.until) || !icaltime_is_utc (rule.until))) ||
              strstr (v, "RSCALE=") || strstr (v, "SKIP="))
            goto fail;
        }
      else
        {
          struct icaltimetype t;
          if (kind == ICAL_RDATE_PROPERTY)
            {
              struct icaldatetimeperiodtype date = icalproperty_get_rdate (p);
              if (!icalperiodtype_is_null_period (date.period)) goto fail;
              t = date.time;
            }
          else
            t = icalproperty_get_exdate (p);
          icalparameter *tz = icalproperty_get_first_parameter (p, ICAL_TZID_PARAMETER);
          const char *zone = tz ? icalparameter_get_tzid (tz) : NULL;
          if (t.is_date || !icaltime_is_valid_time (t) || icaltime_is_null_time (t) ||
              (zone && (!icaltimezone_get_builtin_timezone (zone) || icaltime_is_utc (t))) ||
              (!icaltime_is_utc (t) && !zone))
            goto fail;
        }
      g_autofree char *line = icalproperty_as_ical_string_r (p);
      /* libical folds long properties; JSON recurrence elements are unfolded. */
      GString *unfolded = g_string_new (NULL);
      for (const char *r = line; *r; r++)
        {
          if (r[0] == '\r' && r[1] == '\n')
            { r++; if (r[1] == ' ' || r[1] == '\t') r++; continue; }
          if (*r != '\n') g_string_append_c (unfolded, *r);
        }
      json_array_add_string_element (rules, unfolded->str);
      g_string_free (unfolded, TRUE);
    }
  /* Google PATCH clears a previous series only with an explicit empty array. */
  if (json_array_get_length (rules) || !creating)
    json_object_set_array_member (root, "recurrence", rules);
  else
    json_array_unref (rules);
  return TRUE;
fail:
  json_array_unref (rules);
  return unsupported (error, "This recurrence cannot be preserved by Google Calendar");
}

static gboolean
add_attendees (JsonObject *root, icalcomponent *ical, gboolean google, gboolean creating, GError **error)
{
  JsonArray *array = json_array_new ();
  int graph_rsvp = -1;
  icalproperty *p;
  for (p = icalcomponent_get_first_property (ical, ICAL_ATTENDEE_PROPERTY); p;
       p = icalcomponent_get_next_property (ical, ICAL_ATTENDEE_PROPERTY))
    {
      const char *address = icalproperty_get_attendee (p);
      if (!address || g_ascii_strncasecmp (address, "mailto:", 7) || !strchr (address + 7, '@'))
        goto fail;
      const char *name = NULL;
      gboolean optional = FALSE, resource = FALSE, rsvp = FALSE;
      const char *response = google ? "needsAction" : "none";
      icalparameter *param;
      for (param = icalproperty_get_first_parameter (p, ICAL_ANY_PARAMETER); param;
           param = icalproperty_get_next_parameter (p, ICAL_ANY_PARAMETER))
        {
          switch (icalparameter_isa (param))
            {
            case ICAL_CN_PARAMETER:
              name = icalparameter_get_cn (param);
              break;
            case ICAL_ROLE_PARAMETER:
              if (icalparameter_get_role (param) == ICAL_ROLE_OPTPARTICIPANT)
                optional = TRUE;
              else if (icalparameter_get_role (param) != ICAL_ROLE_REQPARTICIPANT)
                goto fail;
              break;
            case ICAL_CUTYPE_PARAMETER:
              if (icalparameter_get_cutype (param) == ICAL_CUTYPE_RESOURCE ||
                  icalparameter_get_cutype (param) == ICAL_CUTYPE_ROOM)
                resource = TRUE;
              else if (icalparameter_get_cutype (param) != ICAL_CUTYPE_INDIVIDUAL)
                goto fail;
              break;
            case ICAL_PARTSTAT_PARAMETER:
              switch (icalparameter_get_partstat (param))
                {
                case ICAL_PARTSTAT_ACCEPTED:
                  response = "accepted";
                  break;
                case ICAL_PARTSTAT_DECLINED:
                  response = "declined";
                  break;
                case ICAL_PARTSTAT_TENTATIVE:
                  response = "tentative";
                  break;
                case ICAL_PARTSTAT_NEEDSACTION:
                  break;
                default:
                  goto fail;
                }
              break;
            case ICAL_RSVP_PARAMETER:
              rsvp = icalparameter_get_rsvp (param) == ICAL_RSVP_TRUE;
              if (google && !rsvp)
                goto fail;
              break;
            default:
              goto fail;
            }
        }
      if (!google)
        {
          if (graph_rsvp != -1 && graph_rsvp != rsvp)
            goto fail;
          graph_rsvp = rsvp;
        }
      JsonObject *a = json_object_new ();
      if (google)
        {
          string_member (a, "email", address + 7);
          if (name)
            string_member (a, "displayName", name);
          json_object_set_boolean_member (a, "optional", optional);
          json_object_set_boolean_member (a, "resource", resource);
          string_member (a, "responseStatus", response);
        }
      else
        {
          /* Graph status is read-only. Existing response states are omitted; the
           * service verifies that the editor did not change them. */
          if (creating && strcmp (response, "none"))
            {
              json_object_unref (a);
              goto fail;
            }
          JsonObject *email = json_object_new ();
          string_member (email, "address", address + 7);
          if (name)
            string_member (email, "name", name);
          json_object_set_object_member (a, "emailAddress", email);
          string_member (a, "type", resource ? "resource" : optional ? "optional"
                                                                     : "required");
        }
      json_array_add_object_element (array, a);
    }
  if (!google && graph_rsvp != -1)
    json_object_set_boolean_member (root, "responseRequested", graph_rsvp);
  json_object_set_array_member (root, "attendees", array);
  return TRUE;
fail:
  json_array_unref (array);
  return unsupported (error, "Attendee settings cannot be preserved by the calendar API");
}

static gboolean
add_alarms (JsonObject *root, icalcomponent *ical, gboolean google, gboolean creating, GError **error)
{
  JsonArray *overrides = json_array_new ();
  int count = 0, graph_minutes = 0;
  icalcomponent *alarm;
  for (alarm = icalcomponent_get_first_component (ical, ICAL_ANY_COMPONENT); alarm;
       alarm = icalcomponent_get_next_component (ical, ICAL_ANY_COMPONENT))
    {
      if (icalcomponent_isa (alarm) != ICAL_VALARM_COMPONENT)
        goto fail;
      icalproperty *p;
      for (p = icalcomponent_get_first_property (alarm, ICAL_ANY_PROPERTY); p;
           p = icalcomponent_get_next_property (alarm, ICAL_ANY_PROPERTY))
        if (icalproperty_isa (p) != ICAL_ACTION_PROPERTY &&
            icalproperty_isa (p) != ICAL_TRIGGER_PROPERTY &&
            icalproperty_isa (p) != ICAL_DESCRIPTION_PROPERTY &&
            !(icalproperty_isa (p) == ICAL_X_PROPERTY &&
              g_strcmp0 (icalproperty_get_x_name (p), "X-EVOLUTION-ALARM-UID") == 0))
          goto fail;
      p = icalcomponent_get_first_property (alarm, ICAL_ACTION_PROPERTY);
      if (!p || icalproperty_get_action (p) != ICAL_ACTION_DISPLAY)
        goto fail;
      p = icalcomponent_get_first_property (alarm, ICAL_TRIGGER_PROPERTY);
      if (!p || icalcomponent_count_properties (alarm, ICAL_TRIGGER_PROPERTY) != 1)
        goto fail;
      icalparameter *related = icalproperty_get_first_parameter (p, ICAL_RELATED_PARAMETER);
      if (related && icalparameter_get_related (related) != ICAL_RELATED_START)
        goto fail;
      struct icaltriggertype trigger = icalproperty_get_trigger (p);
      if (!icaltime_is_null_time (trigger.time))
        goto fail;
      int seconds = icaldurationtype_as_int (trigger.duration);
      if (seconds > 0 || seconds % 60 || seconds < -40320 * 60)
        goto fail;
      count++;
      if (count > (google ? 5 : 1))
        goto fail;
      graph_minutes = -seconds / 60;
      JsonObject *a = json_object_new ();
      string_member (a, "method", "popup");
      json_object_set_int_member (a, "minutes", graph_minutes);
      json_array_add_object_element (overrides, a);
    }
  if (google)
    {
      if (count == 0 && !creating)
        {
          /* No VALARM is no information about the server's reminders; an
           * update must preserve calendar-default or disabled reminders. */
          json_array_unref (overrides);
        }
      else
        {
          JsonObject *reminders = json_object_new ();
          json_object_set_boolean_member (reminders, "useDefault", count == 0);
          if (count)
            json_object_set_array_member (reminders, "overrides", overrides);
          else
            json_array_unref (overrides);
          json_object_set_object_member (root, "reminders", reminders);
        }
    }
  else
    {
      json_array_unref (overrides);
      json_object_set_boolean_member (root, "isReminderOn", count > 0);
      if (count)
        json_object_set_int_member (root, "reminderMinutesBeforeStart", graph_minutes);
    }
  return TRUE;
fail:
  json_array_unref (overrides);
  return unsupported (error, "Only display reminders before the event start can be preserved");
}

GBytes *
gcal_conference_calendar_payload_new (const char *provider_id, ECalComponent *snapshot, const char *operation_uuid, gboolean creating, GError **error)
{
  gboolean google = g_strcmp0 (provider_id, "meet") == 0;
  if ((!google && g_strcmp0 (provider_id, "teams")) || !E_IS_CAL_COMPONENT (snapshot) ||
      !operation_uuid || !g_uuid_string_is_valid (operation_uuid))
    {
      unsupported (error, "Invalid conferencing calendar request");
      return NULL;
    }
  icalcomponent *ical = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (snapshot)));
  if (!validate (ical, google, creating, error))
    return NULL;
  g_autoptr (JsonObject) root = json_object_new ();
  struct icaltimetype start, end;
  if (!add_time (root, ical, ICAL_DTSTART_PROPERTY, "start", google, &start, error) ||
      !add_time (root, ical, ICAL_DTEND_PROPERTY, "end", google, &end, error) ||
      !add_attendees (root, ical, google, creating, error) || !add_alarms (root, ical, google, creating, error))
    return NULL;
  if (google && !add_recurrence (root, ical, creating, error))
    return NULL;
  if (icaltime_compare (end, start) <= 0)
    {
      unsupported (error, "Event end must follow its start");
      return NULL;
    }
  string_member (root, google ? "summary" : "subject", icalcomponent_get_summary (ical));
  if (google)
    {
      string_member (root, "description", icalcomponent_get_description (ical));
      string_member (root, "location", icalcomponent_get_location (ical));
    }
  else
    {
      JsonObject *location = json_object_new ();
      string_member (location, "displayName", icalcomponent_get_location (ical));
      json_object_set_object_member (root, "location", location);
      if (creating)
        {
          JsonObject *body = json_object_new ();
          string_member (body, "contentType", "text");
          string_member (body, "content", icalcomponent_get_description (ical));
          json_object_set_object_member (root, "body", body);
        }
    }
  icalproperty *p = icalcomponent_get_first_property (ical, ICAL_CLASS_PROPERTY);
  enum icalproperty_class privacy = p ? icalproperty_get_class (p) : ICAL_CLASS_PUBLIC;
  if (privacy != ICAL_CLASS_PUBLIC && privacy != ICAL_CLASS_PRIVATE && privacy != ICAL_CLASS_CONFIDENTIAL)
    {
      unsupported (error, "Unsupported event privacy");
      return NULL;
    }
  string_member (root, google ? "visibility" : "sensitivity",
                 privacy == ICAL_CLASS_PRIVATE ? "private" : privacy == ICAL_CLASS_CONFIDENTIAL ? "confidential"
                                                         : google                               ? "default"
                                                                                                : "normal");
  p = icalcomponent_get_first_property (ical, ICAL_TRANSP_PROPERTY);
  enum icalproperty_transp busy = p ? icalproperty_get_transp (p) : ICAL_TRANSP_OPAQUE;
  if (busy != ICAL_TRANSP_OPAQUE && busy != ICAL_TRANSP_TRANSPARENT)
    {
      unsupported (error, "Unsupported availability");
      return NULL;
    }
  string_member (root, google ? "transparency" : "showAs", busy == ICAL_TRANSP_TRANSPARENT ? google ? "transparent" : "free" : google ? "opaque"
                                                                                                                                      : "busy");
  if (creating && google)
    {
      g_autofree char *id = g_strconcat ("gcal", operation_uuid, NULL);
      g_strdelimit (id, "-", ' ');
      char *write = id;
      for (char *read = id; *read; read++)
        if (*read != ' ')
          *write++ = g_ascii_tolower (*read);
      *write = 0;
      string_member (root, "id", id);
      JsonObject *solution = json_object_new (), *request = json_object_new (), *conference = json_object_new ();
      string_member (solution, "type", "hangoutsMeet");
      string_member (request, "requestId", operation_uuid);
      json_object_set_object_member (request, "conferenceSolutionKey", solution);
      json_object_set_object_member (conference, "createRequest", request);
      json_object_set_object_member (root, "conferenceData", conference);
      JsonObject *private = json_object_new (), *extensions = json_object_new ();
      string_member (private, "gcalOperation", operation_uuid);
      json_object_set_object_member (extensions, "private", private);
      json_object_set_object_member (root, "extendedProperties", extensions);
    }
  else if (creating)
    {
      string_member (root, "transactionId", operation_uuid);
      json_object_set_boolean_member (root, "isOnlineMeeting", TRUE);
      string_member (root, "onlineMeetingProvider", "teamsForBusiness");
    }
  g_autoptr (JsonNode) node = json_node_new (JSON_NODE_OBJECT);
  json_node_set_object (node, root);
  g_autofree char *json = json_to_string (node, FALSE);
  gsize length = strlen (json);
  if (length > 1024 * 1024)
    {
      unsupported (error, "This event is too large for the calendar API");
      return NULL;
    }
  return g_bytes_new_take (g_steal_pointer (&json), length);
}

static gboolean
valid_calendar_id (const char *id)
{
  if (!id || !*id || g_str_equal (id, ".") || g_str_equal (id, ".."))
    return FALSE;
  for (const unsigned char *p = (const unsigned char *) id; *p; p++)
    if (*p <= 0x20 || *p == 0x7f || *p == '/' || *p == '?' || *p == '#')
      return FALSE;
  return TRUE;
}

char *
gcal_conference_calendar_payload_dup_calendar_id (const char *provider_id, ESource *source, GError **error)
{
  if (!E_IS_SOURCE (source))
    goto fail;
  if (g_strcmp0 (provider_id, "meet") == 0)
    {
      /* CalDAV v2 embeds the exact selected calendar ID, including secondary IDs. */
      if (e_source_has_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND))
        {
          ESourceWebdav *webdav = e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);
          const char *path = e_source_webdav_get_resource_path (webdav);
          if (path && g_str_has_prefix (path, "/caldav/v2/") && g_str_has_suffix (path, "/events"))
            {
              gsize path_len = strlen (path);
              if (path_len <= 18)
                goto fail;
              g_autofree char *encoded = g_strndup (path + 11, path_len - 11 - 7);
              if (!*encoded || strchr (encoded, '/'))
                goto fail;
              char *id = g_uri_unescape_string (encoded, "/");
              if (valid_calendar_id (id))
                return id;
              g_free (id);
              goto fail;
            }
        }
      if (e_source_has_extension (source, E_SOURCE_EXTENSION_RESOURCE))
        {
          ESourceResource *resource = e_source_get_extension (source, E_SOURCE_EXTENSION_RESOURCE);
          const char *id = e_source_resource_get_identity (resource);
          if (valid_calendar_id (id))
            return g_strdup (id);
        }
    }
  else if (g_strcmp0 (provider_id, "teams") == 0)
    {
      if (!e_source_has_extension (source, E_SOURCE_EXTENSION_CALENDAR))
        goto fail;
      ESourceBackend *backend = e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR);
      if (g_strcmp0 (e_source_backend_get_backend_name (backend), "microsoft365"))
        goto fail;
      g_autofree char *data = e_source_to_string (source, NULL);
      g_autoptr (GKeyFile) keyfile = g_key_file_new ();
      if (!g_key_file_load_from_data (keyfile, data, -1, G_KEY_FILE_NONE, NULL))
        goto fail;
      g_autofree char *group = g_key_file_get_string (keyfile, "Microsoft365 Folder", "GroupId", NULL);
      if (group && *group)
        goto fail;
      char *id = g_key_file_get_string (keyfile, "Microsoft365 Folder", "Id", NULL);
      if (valid_calendar_id (id))
        return id;
      g_free (id);
    }
fail:
  unsupported (error, "The selected calendar cannot be mapped safely to the calendar API");
  return NULL;
}
