#include "conferencing/gcal-conference-calendar-payload.h"
#include <json-glib/json-glib.h>
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)
static ECalComponent *
event (const char *extra)
{
  g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:test\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nSUMMARY:Planning\r\nDESCRIPTION:Agenda\r\n%sEND:VEVENT\r\n", extra);
  return e_cal_component_new_from_string (ics);
}
static JsonObject *
payload (const char *provider, gboolean creating)
{
  g_autoptr (ECalComponent) c = event ("");
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new (provider, c, "12345678-1234-4234-8234-123456789abc", creating, &error);
  g_assert_no_error (error);
  g_assert_nonnull (bytes);
  g_autoptr (JsonParser) p = json_parser_new ();
  gsize n;
  const char *s = g_bytes_get_data (bytes, &n);
  g_assert_true (json_parser_load_from_data (p, s, n, &error));
  return json_object_ref (json_node_get_object (json_parser_get_root (p)));
}
static void
google (void)
{
  JsonObject *o = payload ("meet", TRUE);
  g_assert_cmpstr (json_object_get_string_member (o, "id"), ==, "gcal12345678123442348234123456789abc");
  g_assert_false (json_object_has_member (o, "iCalUID"));
  g_assert_cmpstr (json_object_get_string_member (o, "summary"), ==, "Planning");
  JsonObject *s = json_object_get_object_member (o, "start");
  g_assert_cmpstr (json_object_get_string_member (s, "dateTime"), ==, "2026-11-08T10:00:00Z");
  g_assert_true (json_object_has_member (o, "conferenceData"));
  json_object_unref (o);
  o = payload ("meet", FALSE);
  g_assert_false (json_object_has_member (o, "conferenceData"));
  json_object_unref (o);
}
static void
graph (void)
{
  JsonObject *o = payload ("teams", TRUE);
  g_assert_true (json_object_get_boolean_member (o, "isOnlineMeeting"));
  g_assert_cmpstr (json_object_get_string_member (o, "onlineMeetingProvider"), ==, "teamsForBusiness");
  g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (o, "body"), "content"), ==, "Agenda");
  json_object_unref (o);
}
static void
rejected (void)
{
  const char *extras[] = { "EXRULE:FREQ=DAILY\r\n", "ATTACH:https://example.com/a\r\n", "LOCATION;LANGUAGE=fr:Salle\r\n", "BEGIN:VALARM\r\nACTION:EMAIL\r\nTRIGGER:-PT15M\r\nEND:VALARM\r\n" };
  for (guint i = 0; i < G_N_ELEMENTS (extras); i++)
    {
      g_autoptr (ECalComponent) c = event (extras[i]);
      g_autoptr (GError) e = NULL;
      g_autoptr (GBytes) b = gcal_conference_calendar_payload_new ("meet", c, "12345678-1234-4234-8234-123456789abc", TRUE, &e);
      g_assert_null (b);
      g_assert_error (e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    }
}
/* #77: each check names its kind beside the error, so the editor can say
 * what to change; the error itself stays as it was. */
static void
refusals_name_their_check (void)
{
  static const struct { const char *provider; gboolean creating; const char *ics; GcalConferenceRefusal refusal; } cases[] = {
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nATTACH:https://example.com/a\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nLOCATION;LANGUAGE=fr:Salle\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T110000Z\r\nDTEND:20261108T100000Z\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART;VALUE=DATE:20261108\r\nDTEND;VALUE=DATE:20261109\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_ALL_DAY },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000\r\nDTEND:20261108T110000\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMEZONE },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nEXRULE:FREQ=DAILY\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS },
    { "teams", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nRRULE:FREQ=DAILY;COUNT=2\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_REPEAT },
    { "meet", TRUE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nBEGIN:VALARM\r\nACTION:EMAIL\r\nTRIGGER:-PT15M\r\nEND:VALARM\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_REMINDERS },
    { "teams", FALSE, "BEGIN:VEVENT\r\nUID:t\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nDESCRIPTION:Changed notes\r\nEND:VEVENT\r\n", GCAL_CONFERENCE_REFUSAL_CALENDAR_TEAMS_NOTES },
  };
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      g_autoptr (ECalComponent) c = e_cal_component_new_from_string (cases[i].ics);
      g_autoptr (GError) e = NULL;
      g_assert_nonnull (c);
      g_autoptr (GBytes) b = gcal_conference_calendar_payload_new (cases[i].provider, c, "12345678-1234-4234-8234-123456789abc", cases[i].creating, &e);
      g_test_message ("case %u: %s", i, e ? e->message : "accepted");
      g_assert_null (b);
      g_assert_error (e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
      g_assert_cmpint (gcal_conference_calendar_payload_get_refusal (e), ==, cases[i].refusal);
    }
  /* A caller's mistake is not the event's: the generic sentence (#77). */
  {
    g_autoptr (ECalComponent) c = event ("");
    g_autoptr (GError) e = NULL;
    g_autoptr (GBytes) b = gcal_conference_calendar_payload_new ("zoom", c, "12345678-1234-4234-8234-123456789abc", TRUE, &e);
    g_assert_null (b);
    g_assert_error (e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    g_assert_cmpint (gcal_conference_calendar_payload_get_refusal (e), ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
  }
  /* Any other error names nothing; an unnamed refusal is UNSPECIFIED. */
  g_autoptr (GError) other = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Invalid event time");
  g_assert_cmpint (gcal_conference_calendar_payload_get_refusal (other), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_autoptr (GError) unnamed = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "refused");
  g_assert_cmpint (gcal_conference_calendar_payload_get_refusal (unnamed), ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
  g_assert_cmpint (gcal_conference_calendar_payload_get_refusal (NULL), ==, GCAL_CONFERENCE_REFUSAL_NONE);
}
static void
fields (void)
{
  ECalComponent *c = event ("LOCATION:Room 42\r\nCLASS:PRIVATE\r\nTRANSP:TRANSPARENT\r\nATTENDEE;CN=Alex;ROLE=OPT-PARTICIPANT;RSVP=TRUE:mailto:alex@example.org\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER:-PT15M\r\nEND:VALARM\r\n");
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("meet", c, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
  g_object_unref (c);
  g_assert_no_error (error);
  gsize n;
  const char *data = g_bytes_get_data (bytes, &n);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, data, n, &error));
  JsonObject *o = json_node_get_object (json_parser_get_root (parser));
  g_assert_cmpstr (json_object_get_string_member (o, "location"), ==, "Room 42");
  g_assert_cmpstr (json_object_get_string_member (o, "visibility"), ==, "private");
  g_assert_cmpstr (json_object_get_string_member (o, "transparency"), ==, "transparent");
  JsonObject *attendee = json_array_get_object_element (json_object_get_array_member (o, "attendees"), 0);
  g_assert_cmpstr (json_object_get_string_member (attendee, "email"), ==, "alex@example.org");
  g_assert_true (json_object_get_boolean_member (attendee, "optional"));
  JsonObject *reminders = json_object_get_object_member (o, "reminders");
  g_assert_false (json_object_get_boolean_member (reminders, "useDefault"));
  g_assert_cmpint (json_object_get_int_member (json_array_get_object_element (json_object_get_array_member (reminders, "overrides"), 0), "minutes"), ==, 15);
}

static void
graph_update_notes (void)
{
  ECalComponent *c = event ("");
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("teams", c, "12345678-1234-4234-8234-123456789abc", FALSE, &error);
  g_assert_null (bytes);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_clear_error (&error);
  GSList *empty = NULL;
  e_cal_component_set_descriptions (c, empty);
  bytes = gcal_conference_calendar_payload_new ("teams", c, "12345678-1234-4234-8234-123456789abc", FALSE, &error);
  g_assert_no_error (error);
  g_assert_nonnull (bytes);
  gsize n;
  const char *data = g_bytes_get_data (bytes, &n);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, data, n, &error));
  JsonObject *o = json_node_get_object (json_parser_get_root (parser));
  g_assert_false (json_object_has_member (o, "body"));
  g_assert_false (json_object_has_member (o, "isOnlineMeeting"));
  g_assert_false (json_object_has_member (o, "transactionId"));
  g_object_unref (c);
}

static void
calendar_mapping (void)
{
  ESource *source = e_source_new_with_uid ("selected", NULL, NULL);
  ESourceWebdav *webdav = e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);
  e_source_webdav_set_resource_path (webdav, "/caldav/v2/team%40group.calendar.google.com/events");
  g_autoptr (GError) error = NULL;
  g_autofree char *id = gcal_conference_calendar_payload_dup_calendar_id ("meet", source, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (id, ==, "team@group.calendar.google.com");
  e_source_webdav_set_resource_path (webdav, "/caldav/v2/bad%2Fpath/events");
  g_clear_pointer (&id, g_free);
  id = gcal_conference_calendar_payload_dup_calendar_id ("meet", source, &error);
  g_assert_null (id);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_clear_error (&error);
  const char *bad_paths[] = {
    "/caldav/v2/events",
    "/caldav/v2/./events",
    "/caldav/v2/../events",
    "/caldav/v2/a%3Fb/events",
    "/caldav/v2/a%23b/events",
    "/caldav/v2/a%20b/events",
    "/caldav/v2/a%0Ab/events",
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad_paths); i++)
    {
      e_source_webdav_set_resource_path (webdav, bad_paths[i]);
      id = gcal_conference_calendar_payload_dup_calendar_id ("meet", source, &error);
      g_assert_null (id);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
      g_clear_error (&error);
    }
  id = gcal_conference_calendar_payload_dup_calendar_id ("teams", source, &error);
  g_assert_null (id);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_object_unref (source);
}

static void
graph_rsvp (void)
{
  ECalComponent *c = event ("ATTENDEE;ROLE=OPT-PARTICIPANT;RSVP=FALSE:mailto:alex@example.org\r\n");
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("teams", c, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
  g_assert_no_error (error);
  g_assert_nonnull (bytes);
  gsize n;
  const char *data = g_bytes_get_data (bytes, &n);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, data, n, &error));
  JsonObject *o = json_node_get_object (json_parser_get_root (parser));
  g_assert_false (json_object_get_boolean_member (o, "responseRequested"));
  g_assert_cmpstr (json_object_get_string_member (json_array_get_object_element (json_object_get_array_member (o, "attendees"), 0), "type"), ==, "optional");
  g_object_unref (c);
}

static void
graph_existing_responses (void)
{
  ECalComponent *c = event ("ATTENDEE;PARTSTAT=ACCEPTED:mailto:alex@example.org\r\n");
  e_cal_component_set_descriptions (c, NULL);
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("teams", c, "12345678-1234-4234-8234-123456789abc", FALSE, &error);
  g_assert_no_error (error);
  g_assert_nonnull (bytes);
  gsize n;
  const char *data = g_bytes_get_data (bytes, &n);
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_assert_true (json_parser_load_from_data (parser, data, n, &error));
  JsonObject *o = json_node_get_object (json_parser_get_root (parser));
  JsonObject *a = json_array_get_object_element (json_object_get_array_member (o, "attendees"), 0);
  g_assert_false (json_object_has_member (a, "status"));
  g_clear_pointer (&bytes, g_bytes_unref);
  bytes = gcal_conference_calendar_payload_new ("teams", c, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
  g_assert_null (bytes);
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_object_unref (c);
}

static void
google_recurrence (void)
{
  const char *rules[] = {
    "RRULE:FREQ=WEEKLY;COUNT=6;BYDAY=SU\r\nRDATE;TZID=America/New_York:20261116T100000\r\nEXDATE;TZID=America/New_York:20261115T100000\r\n",
    "RRULE:FREQ=WEEKLY;UNTIL=20261201T150000Z\r\nEXDATE:20261115T150000Z\r\n"
  };
  for (guint i = 0; i < G_N_ELEMENTS (rules); i++)
    {
      g_autofree char *ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:series\r\nDTSTART;TZID=America/New_York:20261101T100000\r\nDTEND;TZID=America/New_York:20261101T110000\r\n%sEND:VEVENT\r\n", rules[i]);
      g_autoptr (ECalComponent) c = e_cal_component_new_from_string (ics);
      g_autoptr (GError) error = NULL;
      g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("meet", c, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
      g_assert_no_error (error);
      g_assert_nonnull (bytes);
      g_autoptr (JsonParser) parser = json_parser_new ();
      gsize n;
      const char *body = g_bytes_get_data (bytes, &n);
      g_assert_true (json_parser_load_from_data (parser, body, n, NULL));
      JsonObject *root = json_node_get_object (json_parser_get_root (parser));
      g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (root, "start"), "timeZone"), ==, "America/New_York");
      g_assert_cmpstr (json_object_get_string_member (json_object_get_object_member (root, "start"), "dateTime"), ==, "2026-11-01T10:00:00");
      JsonArray *array = json_object_get_array_member (root, "recurrence");
      g_assert_cmpuint (json_array_get_length (array), ==, i == 0 ? 3 : 2);
      if (i == 0)
        g_assert_cmpstr (json_array_get_string_element (array, 1), ==, "RDATE;TZID=America/New_York:20261116T100000");
      g_assert_nonnull (strstr (json_array_get_string_element (array, 0), i == 0 ? "COUNT=6" : "UNTIL=20261201T150000Z"));
      g_assert_cmpstr (json_array_get_string_element (array, i == 0 ? 2 : 1), ==, i == 0 ? "EXDATE;TZID=America/New_York:20261115T100000" : "EXDATE:20261115T150000Z");
      g_clear_pointer (&bytes, g_bytes_unref);
      bytes = gcal_conference_calendar_payload_new ("teams", c, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
      g_assert_null (bytes);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    }
}

static void
google_recurrence_rejects_loss (void)
{
  const char *extras[] = {
    "EXDATE:20261115T100000Z\r\n", "RRULE:FREQ=DAILY\r\nRRULE:FREQ=WEEKLY\r\n",
    "RECURRENCE-ID:20261108T100000Z\r\n", "EXRULE:FREQ=DAILY\r\n",
    "RRULE:FREQ=DAILY;UNTIL=20261201T100000\r\n",
    "RRULE:FREQ=DAILY;COUNT=3;UNTIL=20261201T100000Z\r\n",
    "RDATE;VALUE=PERIOD:20261109T100000Z/20261109T110000Z\r\n",
    "EXDATE;VALUE=DATE:20261109\r\n", "EXDATE:20261109T100000\r\n",
    "EXDATE;TZID=Custom/Zone:20261109T100000\r\n"
  };
  for (guint i = 0; i < G_N_ELEMENTS (extras); i++)
    {
      g_autoptr (ECalComponent) c = event (extras[i]);
      g_autoptr (GError) error = NULL;
      g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("meet", c, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
      g_assert_null (bytes);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
    }
}

static void
google_never_update_clears_recurrence (void)
{
  g_autoptr (ECalComponent) c = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:event\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nEND:VEVENT\r\n");
  g_autoptr (GBytes) bytes = gcal_conference_calendar_payload_new ("meet", c, "12345678-1234-4234-8234-123456789abc", FALSE, NULL);
  g_assert_nonnull (bytes);
  g_autoptr (JsonParser) parser = json_parser_new ();
  gsize length;
  const char *body = g_bytes_get_data (bytes, &length);
  g_assert_true (json_parser_load_from_data (parser, body, length, NULL));
  JsonArray *rules = json_object_get_array_member (json_node_get_object (json_parser_get_root (parser)), "recurrence");
  g_assert_nonnull (rules);
  g_assert_cmpuint (json_array_get_length (rules), ==, 0);
}

static void
google_default_reminders (void)
{
  /* An event without VALARM uses the calendar's default reminders. */
  JsonObject *o = payload ("meet", TRUE);
  JsonObject *reminders = json_object_get_object_member (o, "reminders");

  g_assert_nonnull (reminders);
  g_assert_true (json_object_get_boolean_member (reminders, "useDefault"));
  g_assert_false (json_object_has_member (reminders, "overrides"));
  json_object_unref (o);

  /* On update, no VALARM is no information: leave the server's reminders alone. */
  o = payload ("meet", FALSE);
  g_assert_false (json_object_has_member (o, "reminders"));
  json_object_unref (o);
}

static void
cross_timezone_order_and_size_limit (void)
{
  /* 10:00 America/New_York (15:00Z) to 14:30 UTC: raw wall-clock looks later,
   * but the resolved instant is earlier and must be rejected. */
  g_autoptr (ECalComponent) backwards = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:tz-order\r\n"
      "DTSTART;TZID=America/New_York:20261108T100000\r\n"
      "DTEND:20261108T143000Z\r\nEND:VEVENT\r\n");
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_calendar_payload_new ("meet", backwards, "12345678-1234-4234-8234-123456789abc", TRUE, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_assert_cmpint (gcal_conference_calendar_payload_get_refusal (error), ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES);
  g_clear_error (&error);

  /* 16:00 UTC to 12:00 America/New_York (17:00Z): valid forward duration despite
   * smaller wall-clock hour in New York. */
  g_autoptr (ECalComponent) forwards = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:tz-order-ok\r\n"
      "DTSTART:20261108T160000Z\r\n"
      "DTEND;TZID=America/New_York:20261108T120000\r\nEND:VEVENT\r\n");
  g_autoptr (GBytes) ok = gcal_conference_calendar_payload_new ("meet", forwards, "12345678-1234-4234-8234-123456789abc", TRUE, &error);
  g_assert_no_error (error);
  g_assert_nonnull (ok);

  /* Payloads exceeding 1 MiB are rejected cleanly. */
  g_autoptr (GString) big = g_string_new ("BEGIN:VEVENT\r\nUID:huge\r\nDTSTART:20261108T100000Z\r\nDTEND:20261108T110000Z\r\nDESCRIPTION:");
  for (guint i = 0; i < 1024 * 1024 + 64; i++)
    g_string_append_c (big, 'A');
  g_string_append (big, "\r\nEND:VEVENT\r\n");
  g_autoptr (ECalComponent) oversized = e_cal_component_new_from_string (big->str);
  g_assert_nonnull (oversized);
  g_assert_null (gcal_conference_calendar_payload_new ("meet", oversized, "12345678-1234-4234-8234-123456789abc", TRUE, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/calendar-payload/cross-timezone-and-size-limit", cross_timezone_order_and_size_limit);
  g_test_add_func ("/calendar-payload/google-recurrence", google_recurrence);
  g_test_add_func ("/calendar-payload/recurrence-rejects-loss", google_recurrence_rejects_loss);
  g_test_add_func ("/calendar-payload/graph-rsvp", graph_rsvp);
  g_test_add_func ("/calendar-payload/fields", fields);
  g_test_add_func ("/calendar-payload/refusals-name-their-check", refusals_name_their_check);
  g_test_add_func ("/calendar-payload/google-default-reminders", google_default_reminders);
  g_test_add_func ("/calendar-payload/graph-update-notes", graph_update_notes);
  g_test_add_func ("/calendar-payload/calendar-mapping", calendar_mapping);
  g_test_add_func ("/calendar-payload/google", google);
  g_test_add_func ("/calendar-payload/graph", graph);
  g_test_add_func ("/calendar-payload/rejected", rejected);
  g_test_add_func ("/calendar-payload/graph-existing-responses", graph_existing_responses);
  g_test_add_func ("/calendar-payload/never-update-clears-recurrence", google_never_update_clears_recurrence);
  return g_test_run ();
}
