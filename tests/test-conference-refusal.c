/* SPDX-License-Identifier: GPL-3.0-or-later */
/* #59: which check a confirmed Zoom refusal came from. Diagnostics only. These
 * tests pin the allowlist at the page-script boundary, the event checks, the
 * fixed editor messages and the journal field's compatibility. Nothing here
 * opens a web page or reaches Zoom. */
#include "config.h"
#include "gcal-conference-operation.h"
#include "gcal-conference-store.h"
#include "gcal-conference-zoom-web.h"
#include <glib/gstdio.h>
#include <sqlite3.h>

#define UUID "10bc6867-1da5-4615-8e60-aedc29c94c98"
#define REPLY_MESSAGE "Zoom's scheduling page or meeting defaults are not supported"
#define REQUEST_MESSAGE "This meeting time or timezone is not supported by Zoom"

/* Every detail the page scripts send, and the only values Calendar keeps. */
static const struct
{
  const char *detail;
  GcalConferenceRefusal refusal;
} allowed[] = {
  { "scheduler_page", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_PAGE },
  { "scheduler_module_missing", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING },
  { "scheduler_module_duplicate", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE },
  { "scheduler_module_classic", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC },
  { "scheduler_import", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_IMPORT },
  { "provider_client", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_CLIENT },
  { "calendar_policy", GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_POLICY },
  { "draft_schema", GCAL_CONFERENCE_REFUSAL_ZOOM_DRAFT_SCHEMA },
  { "date_format", GCAL_CONFERENCE_REFUSAL_ZOOM_DATE_FORMAT },
  { "request_title", GCAL_CONFERENCE_REFUSAL_ZOOM_TITLE },
  { "request_fields", GCAL_CONFERENCE_REFUSAL_ZOOM_REQUEST_FIELDS },
  { "timezone", GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE },
  { "personal_meeting_policy", GCAL_CONFERENCE_REFUSAL_ZOOM_PERSONAL_MEETING_ID },
  { "recurring_policy", GCAL_CONFERENCE_REFUSAL_ZOOM_RECURRING_POLICY },
  { "unexpected_invitees", GCAL_CONFERENCE_REFUSAL_ZOOM_INVITEES },
  { "channel_invitees", GCAL_CONFERENCE_REFUSAL_ZOOM_CHANNEL },
  { "alternative_hosts", GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS },
  { "registration", GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION },
  { "missing_topic", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TOPIC },
  { "missing_startDate", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_DATE },
  { "missing_startTime", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_TIME },
  { "missing_startTime2", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MERIDIEM },
  { "missing_duration", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_DURATION },
  { "missing_timezone", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TIMEZONE },
  { "missing_meetingId", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MEETING_ID },
  { "missing_recurring", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_RECURRING },
  { "locked_topic", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TOPIC },
  { "locked_startDate", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_DATE },
  { "locked_startTime", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_TIME },
  { "locked_startTime2", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_MERIDIEM },
  { "locked_duration", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_DURATION },
  { "locked_timezone", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TIMEZONE },
};
/* The codes Calendar sets itself, without a page detail. */
static const GcalConferenceRefusal native[] = {
  GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS, GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_TIMEZONE,
  GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION, GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_START,
  GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE, GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC,
};
/* The Meet and Teams calendar service's codes, one per kind of check its
 * event payload makes (#77): test-conference-calendar-payload.c ties each
 * check to its code. */
static const GcalConferenceRefusal calendar[] = {
  GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS, GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES,
  GCAL_CONFERENCE_REFUSAL_CALENDAR_ALL_DAY, GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMEZONE,
  GCAL_CONFERENCE_REFUSAL_CALENDAR_REPEAT, GCAL_CONFERENCE_REFUSAL_CALENDAR_GUESTS,
  GCAL_CONFERENCE_REFUSAL_CALENDAR_REMINDERS, GCAL_CONFERENCE_REFUSAL_CALENDAR_TEAMS_NOTES,
  GCAL_CONFERENCE_REFUSAL_CALENDAR_SELECTED,
};
/* Codes nothing writes any more. Journals from older builds may still hold
 * them, and they read and show as before. */
static const GcalConferenceRefusal retired[] = {
  /* "scheduler_module", now named by its form: missing, duplicate or classic. */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE,
};
#define MODULE_MESSAGE "Zoom’s scheduling component could not be loaded or used. Your changes are still here."

static void
numbers_never_move (void)
{
  /* Journaled numbers: a change here makes older journals mean other checks. */
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_NONE, ==, 0);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_UNSPECIFIED, ==, 1);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS, ==, 2);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE, ==, 6);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_PAGE, ==, 7);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE, ==, 8);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC, ==, 12);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE, ==, 17);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION, ==, 23);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TOPIC, ==, 24);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TOPIC, ==, 32);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TIMEZONE, ==, 37);
  /* The module check's forms come after every older code. */
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING, ==, 38);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE, ==, 39);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC, ==, 40);
  /* Meet and Teams (#77) come after every Zoom code. */
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS, ==, 41);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_CALENDAR_SELECTED, ==, 49);
  g_assert_cmpint (GCAL_CONFERENCE_REFUSAL_LAST, >=, 49);
}

static void
every_code_has_one_source (void)
{
  guint sources[GCAL_CONFERENCE_REFUSAL_LAST + 1] = { 0 };
  for (gsize i = 0; i < G_N_ELEMENTS (allowed); i++)
    sources[allowed[i].refusal]++;
  for (gsize i = 0; i < G_N_ELEMENTS (native); i++)
    sources[native[i]]++;
  for (gsize i = 0; i < G_N_ELEMENTS (calendar); i++)
    sources[calendar[i]]++;
  g_assert_cmpuint (sources[GCAL_CONFERENCE_REFUSAL_NONE], ==, 0);
  g_assert_cmpuint (sources[GCAL_CONFERENCE_REFUSAL_UNSPECIFIED], ==, 0);
  /* A retired code has no source left: nothing can write it again. */
  for (gsize i = 0; i < G_N_ELEMENTS (retired); i++)
    {
      g_assert_cmpuint (sources[retired[i]], ==, 0);
      sources[retired[i]] = 1;
    }
  for (guint refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS; refusal <= GCAL_CONFERENCE_REFUSAL_LAST; refusal++)
    g_assert_cmpuint (sources[refusal], ==, 1);
}

static void
reply_maps_allowlisted_details (void)
{
  for (gsize i = 0; i < G_N_ELEMENTS (allowed); i++)
    {
      g_autofree char *json = g_strdup_printf ("{\"error\":\"unsupported\",\"detail\":\"%s\"}", allowed[i].detail);
      GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_NONE;
      g_autoptr (GError) error = gcal_conference_zoom_web_reply_error (json, &refusal);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpstr (error->message, ==, REPLY_MESSAGE);
      g_assert_cmpint (refusal, ==, allowed[i].refusal);
    }
}

static void
reply_unknown_details_are_unspecified (void)
{
  static const char *details[] = {
    "null", "7", "true", "[\"timezone\"]", "{\"timezone\":true}", "\"\"", "\"Timezone\"", "\"timezone \"",
    "\"timezones\"", "\"missing_\"", "\"missing_email\"", "\"missing_startTime3\"", "\"locked_meetingId\"",
    "\"locked_recurring\"", "\"host@example.org\"", "\"https://zoom.us/j/81234567890?pwd=secret\"",
    "\"81234567890\"", "\"Bearer eyJhbGciOiJIUzI1NiJ9\"", "\"identity_mismatch\"",
    /* The retired module detail, and forms the page script never sends. */
    "\"scheduler_module\"", "\"scheduler_module_\"", "\"scheduler_module_renamed\"", "\"Scheduler_module_missing\"",
  };
  g_autoptr (GPtrArray) replies = g_ptr_array_new_with_free_func (g_free);
  g_autofree char *oversized = g_strnfill (4096, 'x');
  g_ptr_array_add (replies, g_strdup ("{\"error\":\"unsupported\"}"));
  for (gsize i = 0; i < G_N_ELEMENTS (details); i++)
    g_ptr_array_add (replies, g_strdup_printf ("{\"error\":\"unsupported\",\"detail\":%s}", details[i]));
  g_ptr_array_add (replies, g_strdup_printf ("{\"error\":\"unsupported\",\"detail\":\"timezone%s\"}", oversized));
  g_ptr_array_add (replies, g_strdup_printf ("{\"error\":\"unsupported\",\"detail\":\"%s\"}", oversized));
  for (guint i = 0; i < replies->len; i++)
    {
      GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_NONE;
      g_autoptr (GError) error = gcal_conference_zoom_web_reply_error (g_ptr_array_index (replies, i), &refusal);
      /* Still a refusal, with its fixed message: only the named check is lost. */
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpstr (error->message, ==, REPLY_MESSAGE);
      g_assert_cmpint (refusal, ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
    }
}

static void
reply_classes_keep_their_codes (void)
{
  static const struct
  {
    const char *json;
    GcalConferenceError code;
    GcalConferenceRefusal refusal;
  } cases[] = {
    /* A detail never names the check of another class. */
    { "{\"error\":\"auth_required\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"identity_mismatch\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"calendar_sync_enabled\",\"locked\":true}", GCAL_CONFERENCE_ERROR_INELIGIBLE, GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC },
    { "{\"error\":\"calendar_sync_enabled\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_INELIGIBLE, GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC },
    { "{\"error\":\"remote_failure\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, GCAL_CONFERENCE_REFUSAL_NONE },
    /* After a save, nothing is a refusal, whatever the reply says. */
    { "{\"error\":\"unknown_outcome\"}", GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"unknown_outcome\",\"detail\":\"draft_schema\"}", GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"surprise\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":5,\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"Unsupported\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_REFUSAL_NONE },
  };
  for (gsize i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
      g_autoptr (GError) error = gcal_conference_zoom_web_reply_error (cases[i].json, &refusal);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, cases[i].code);
      g_assert_null (strstr (error->message, "timezone"));
      g_assert_null (strstr (error->message, "draft_schema"));
      g_assert_cmpint (refusal, ==, cases[i].refusal);
    }
  /* Replies without an error are no refusal at all. */
  static const char *others[] = { "{\"remoteId\":\"81234567890\",\"detail\":\"timezone\"}", "[]", "not json", "" };
  for (gsize i = 0; i < G_N_ELEMENTS (others); i++)
    {
      GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
      g_autoptr (GError) error = gcal_conference_zoom_web_reply_error (others[i], &refusal);
      g_assert_no_error (error);
      g_assert_cmpint (refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
    }
}

static void
identity_names_the_profile_check (void)
{
  static const struct
  {
    const char *json;
    GcalConferenceError code;
    GcalConferenceRefusal refusal;
  } cases[] = {
    { "{\"error\":\"auth_required\"}", GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"identity_mismatch\"}", GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, GCAL_CONFERENCE_REFUSAL_NONE },
    { "{\"error\":\"unsupported\"}", GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
    { "{\"error\":\"unsupported\",\"detail\":\"timezone\"}", GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
    { "{\"error\":\"surprise\"}", GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
    { "not json", GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
    { "[]", GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
    { "{\"subject\":\"host-1\",\"organization\":\"org 1\",\"email\":\"host@example.org\",\"name\":\"Host\"}",
      GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
    { "{\"subject\":\"host-1\",\"organization\":\"org-1\",\"name\":\"Host\"}", GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE },
  };
  static const char *valid = "{\"subject\":\"host-1\",\"organization\":\"org-1\",\"email\":\"host@example.org\",\"name\":\"Host\"}";
  for (gsize i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalConferenceConnection) connection = gcal_conference_zoom_web_read_identity (UUID, NULL, cases[i].json, &refusal, &error);
      g_assert_null (connection);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, cases[i].code);
      g_assert_null (strstr (error->message, "host@example.org"));
      g_assert_cmpint (refusal, ==, cases[i].refusal);
    }
  {
    GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
    g_autoptr (GError) error = NULL;
    g_autoptr (GcalConferenceConnection) connection = gcal_conference_zoom_web_read_identity (UUID, NULL, valid, &refusal, &error);
    g_assert_no_error (error);
    g_assert_nonnull (connection);
    g_assert_cmpint (refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  }
  {
    GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
    g_autoptr (GError) error = NULL;
    g_autoptr (GcalConferenceConnection) existing = gcal_conference_connection_new (UUID, "zoom", "host-2", "https://zoom.us/accounts/org-1",
                                                                                    "other@example.org", "Other", &error);
    g_assert_no_error (error);
    g_autoptr (GcalConferenceConnection) connection = gcal_conference_zoom_web_read_identity (UUID, existing, valid, &refusal, &error);
    g_assert_null (connection);
    g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
    g_assert_cmpint (refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  }
}

static void
wire_request_names_event_checks (void)
{
  g_autoptr (GTimeZone) utc = g_time_zone_new_utc ();
  g_autoptr (GDateTime) start = g_date_time_new (utc, 2026, 12, 7, 15, 0, 0);
  g_autoptr (GDateTime) end = g_date_time_add_minutes (start, 30);
  g_autoptr (GDateTime) day = g_date_time_add_minutes (start, 1440);
  g_autoptr (GDateTime) too_long = g_date_time_add_minutes (start, 1441);
  g_autoptr (GDateTime) seconds = g_date_time_new (utc, 2026, 12, 7, 15, 0, 30);
  g_autoptr (GDateTime) seconds_end = g_date_time_add_minutes (seconds, 30);
  static const char bad_utf8[] = { 'A', (char) 0xff, 0 };
  const struct
  {
    const char *title;
    GDateTime *start, *end;
    const char *timezone;
    GcalConferenceRefusal refusal;
  } cases[] = {
    { NULL, start, end, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS },
    { bad_utf8, start, end, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS },
    { "Planning", NULL, end, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS },
    { "Planning", start, NULL, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS },
    { "Planning", start, end, NULL, GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS },
    { "Planning", seconds, seconds_end, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_START },
    { "Planning", start, end, "Not/A_Zone", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_TIMEZONE },
    { "Planning", start, start, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION },
    { "Planning", end, start, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION },
    { "Planning", start, too_long, "UTC", GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION },
  };
  for (gsize i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (UUID, cases[i].title, cases[i].start, cases[i].end,
                                                                               cases[i].timezone, FALSE);
      g_autofree char *wire_date = NULL;
      g_autofree char *wire_time = NULL;
      g_autofree char *wire_zone = NULL;
      gint64 minutes = 0;
      GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
      g_autoptr (GError) error = NULL;
      g_assert_false (gcal_conference_zoom_web_wire_request (request, &wire_date, &wire_time, &wire_zone, &minutes, &refusal, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpstr (error->message, ==, REQUEST_MESSAGE);
      g_assert_cmpint (refusal, ==, cases[i].refusal);
      g_assert_null (wire_date);
      g_assert_null (wire_time);
      g_assert_null (wire_zone);
    }
  {
    g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (UUID, "Planning", start, day, "America/New_York", FALSE);
    g_autofree char *wire_date = NULL;
    g_autofree char *wire_time = NULL;
    g_autofree char *wire_zone = NULL;
    gint64 minutes = 0;
    GcalConferenceRefusal refusal = GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
    g_autoptr (GError) error = NULL;
    g_assert_true (gcal_conference_zoom_web_wire_request (request, &wire_date, &wire_time, &wire_zone, &minutes, &refusal, &error));
    g_assert_no_error (error);
    g_assert_cmpstr (wire_date, ==, "2026-12-07");
    g_assert_cmpstr (wire_time, ==, "10:00");
    g_assert_cmpstr (wire_zone, ==, "America/New_York");
    g_assert_cmpint (minutes, ==, 1440);
    g_assert_cmpint (refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  }
}

static void
messages_are_fixed (void)
{
  g_assert_null (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_NONE));
  g_assert_null (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_UNSPECIFIED));
  g_assert_null (gcal_conference_refusal_get_message ((GcalConferenceRefusal) (GCAL_CONFERENCE_REFUSAL_LAST + 1)));
  g_assert_null (gcal_conference_refusal_get_message ((GcalConferenceRefusal) 4000));
  /* A component that failed to load or run says only that: never that Zoom
   * changed, which Calendar cannot know. */
  g_assert_cmpstr (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE), ==, MODULE_MESSAGE);
  g_assert_cmpstr (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_CLIENT), ==, MODULE_MESSAGE);
  /* Each form of the module check keeps the check's one sentence. */
  g_assert_cmpstr (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING), ==, MODULE_MESSAGE);
  g_assert_cmpstr (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE), ==, MODULE_MESSAGE);
  g_assert_cmpstr (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC), ==, MODULE_MESSAGE);
  g_assert_cmpstr (gcal_conference_refusal_get_message (GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_PAGE), ==,
                   "Calendar could not use Zoom’s scheduling page. Your changes are still here.");
  for (guint refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS; refusal <= GCAL_CONFERENCE_REFUSAL_LAST; refusal++)
    {
      const char *message = gcal_conference_refusal_get_message (refusal);
      g_autofree char *folded = NULL;
      g_assert_nonnull (message);
      g_assert_true (g_str_has_suffix (message, " Your changes are still here."));
      folded = g_utf8_strdown (message, -1);
      /* What refused, never what exists at Zoom. */
      g_assert_null (strstr (folded, "created"));
      g_assert_null (strstr (folded, "nothing was"));
      g_assert_null (strstr (folded, "no meeting"));
      g_assert_null (strstr (folded, "deleted"));
      g_assert_null (strstr (folded, "%"));
      /* Nor why it refused beyond the check itself. */
      g_assert_null (strstr (folded, "version"));
      g_assert_null (strstr (folded, "has changed"));
    }
}

static void
result_refusal_is_bound_to_its_error (void)
{
  g_autoptr (GTask) task = g_task_new (NULL, NULL, NULL, NULL);
  g_autoptr (GError) unsupported = g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "refused");
  g_autoptr (GError) ineligible = g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "refused");
  g_autoptr (GError) io = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "refused");
  GAsyncResult *result = G_ASYNC_RESULT (task);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, unsupported), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  gcal_conference_task_set_refusal (task, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, unsupported), ==, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, ineligible), ==, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE);
  for (guint code = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED; code <= GCAL_CONFERENCE_ERROR_CONFLICT; code++)
    if (code != GCAL_CONFERENCE_ERROR_UNSUPPORTED && code != GCAL_CONFERENCE_ERROR_INELIGIBLE)
      {
        g_autoptr (GError) other = g_error_new_literal (GCAL_CONFERENCE_ERROR, code, "refused");
        g_assert_cmpint (gcal_conference_result_get_refusal (result, other), ==, GCAL_CONFERENCE_REFUSAL_NONE);
      }
  g_assert_cmpint (gcal_conference_result_get_refusal (result, io), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, NULL), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_assert_cmpint (gcal_conference_result_get_refusal (NULL, unsupported), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  gcal_conference_task_set_refusal (task, (GcalConferenceRefusal) 4000);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, unsupported), ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
  g_task_return_boolean (task, TRUE);
}

static GcalConferenceOperation *
refused_operation (GcalConferenceOperationState state, GcalConferenceRefusal refusal)
{
  GcalConferenceOperation *op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup_printf ("event-%u@example.org", state);
  op->recurrence_id = g_strdup ("");
  op->account_key = g_strdup ("source:source");
  op->connection_uuid = g_strdup (UUID);
  op->choice_kind = GCAL_CONFERENCE_CHOICE_CONNECTION;
  op->state = state;
  if (state == GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION)
    {
      op->resume_state = GCAL_CONFERENCE_OPERATION_PREPARED;
      op->has_resume_state = TRUE;
    }
  op->reason = GCAL_CONFERENCE_ERROR_UNSUPPORTED;
  op->refusal = refusal;
  return op;
}

/* @value without its "refusal", then with @extra's entries. */
static GVariant *
rewritten (GVariant *value, const char *extra)
{
  GVariantBuilder builder;
  GVariantIter iter;
  const char *key;
  GVariant *entry;
  g_variant_builder_init (&builder, G_VARIANT_TYPE_VARDICT);
  g_variant_iter_init (&iter, value);
  while (g_variant_iter_next (&iter, "{&sv}", &key, &entry))
    {
      if (!g_str_equal (key, "refusal"))
        g_variant_builder_add (&builder, "{sv}", key, entry);
      g_variant_unref (entry);
    }
  if (extra)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) entries = g_variant_parse (G_VARIANT_TYPE_VARDICT, extra, NULL, NULL, &error);
      g_assert_no_error (error);
      g_variant_iter_init (&iter, entries);
      while (g_variant_iter_next (&iter, "{&sv}", &key, &entry))
        {
          g_variant_builder_add (&builder, "{sv}", key, entry);
          g_variant_unref (entry);
        }
    }
  return g_variant_ref_sink (g_variant_builder_end (&builder));
}

static void
journal_keeps_known_refusals (void)
{
  for (guint refusal = GCAL_CONFERENCE_REFUSAL_NONE; refusal <= GCAL_CONFERENCE_REFUSAL_LAST; refusal++)
    {
      g_autoptr (GcalConferenceOperation) op = refused_operation (GCAL_CONFERENCE_OPERATION_DONE, refusal);
      g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
      g_autoptr (GcalConferenceOperation) read = NULL;
      g_autoptr (GError) error = NULL;
      guint32 stored = 0;
      /* NONE writes no field: the payload a build from before #59 writes. */
      g_assert_cmpint (g_variant_lookup (value, "refusal", "u", &stored), ==, refusal != GCAL_CONFERENCE_REFUSAL_NONE);
      g_assert_cmpuint (stored, ==, refusal);
      read = gcal_conference_operation_deserialize (value, &error);
      g_assert_no_error (error);
      g_assert_cmpint (read->refusal, ==, refusal);
      g_assert_cmpint (read->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpint (read->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
    }
}

/* A journal line as builds from before #59 wrote it (no "refusal"). */
#define OLD_PAYLOAD                                                                                                      \
  "{'uuid': <'6f1c2a8e-3b4d-4e5f-8a9b-0c1d2e3f4a5b'>, 'source_uid': <'source'>, 'event_uid': <'event@example.org'>, " \
  "'recurrence_id': <''>, 'account_key': <'source:source'>, 'connection_uuid': <'" UUID "'>, "                         \
  "'state': <uint32 9>, 'resume_state': <uint32 0>, 'mod': <uint32 0>, 'write_kind': <uint32 0>, "                    \
  "'choice_kind': <uint32 2>, 'reason': <uint32 3>, 'removing': <false>, 'cancel_requested': <false>, "               \
  "'retained_space': <false>, 'calendar_committed': <false>, 'preserve_ownership': <false>, "                         \
  "'remote_update_attempted': <false>, 'remote_updated': <false>}"

static void
journal_reads_old_payload (void)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT, OLD_PAYLOAD, NULL, NULL, &error);
  g_assert_no_error (error);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_deserialize (value, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (op->uuid, ==, "6f1c2a8e-3b4d-4e5f-8a9b-0c1d2e3f4a5b");
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->resume_state, ==, GCAL_CONFERENCE_OPERATION_PREPARED);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpint (op->refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  /* Saved again unchanged, it is still a line older builds read. */
  g_autoptr (GVariant) again = gcal_conference_operation_serialize (op);
  g_assert_null (g_variant_lookup_value (again, "refusal", NULL));
}

static void
journal_unreadable_refusal_reads_unspecified (void)
{
  static const char *entries[] = {
    "{'refusal': <uint32 4000>}", "{'refusal': <uint32 4294967295>}",
    "{'refusal': <'timezone'>}", "{'refusal': <int32 17>}", "{'refusal': <uint64 17>}", "{'refusal': <true>}",
    "{'refusal': <@mu nothing>}", "{'refusal': <(uint32 17, 'detail')>}",
  };
  g_autoptr (GPtrArray) values = g_ptr_array_new_with_free_func (g_free);
  /* The first value a later build may add. */
  g_ptr_array_add (values, g_strdup_printf ("{'refusal': <uint32 %u>}", GCAL_CONFERENCE_REFUSAL_LAST + 1));
  for (gsize i = 0; i < G_N_ELEMENTS (entries); i++)
    g_ptr_array_add (values, g_strdup (entries[i]));
  for (guint i = 0; i < values->len; i++)
    {
      g_autoptr (GcalConferenceOperation) op = refused_operation (GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION, GCAL_CONFERENCE_REFUSAL_NONE);
      g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
      g_autoptr (GVariant) future = rewritten (value, g_ptr_array_index (values, i));
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalConferenceOperation) read = gcal_conference_operation_deserialize (future, &error);
      /* Never unreadable for a diagnostic, and nothing else changes. */
      g_assert_no_error (error);
      g_assert_cmpint (read->refusal, ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
      g_assert_cmpint (read->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (read->resume_state, ==, GCAL_CONFERENCE_OPERATION_PREPARED);
      g_assert_cmpint (read->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpstr (read->uuid, ==, op->uuid);
    }
}

static void
journal_ignores_unknown_fields (void)
{
  /* Readers look fields up by name and ignore the rest: so does every build
   * from before #59 with "refusal", which it drops when it saves again. */
  g_autoptr (GcalConferenceOperation) op = refused_operation (GCAL_CONFERENCE_OPERATION_DONE, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
  g_autoptr (GVariant) future = rewritten (value, "{'refusal': <uint32 23>, 'refusal_detail': <'registration'>, 'diagnostics': <{'stage': <uint32 3>}>}");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) read = gcal_conference_operation_deserialize (future, &error);
  g_assert_no_error (error);
  g_assert_cmpint (read->refusal, ==, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  g_autoptr (GVariant) again = gcal_conference_operation_serialize (read);
  g_assert_null (g_variant_lookup_value (again, "refusal_detail", NULL));
  g_assert_null (g_variant_lookup_value (again, "diagnostics", NULL));
}

static void
store_reopens_refusals (void)
{
  g_autofree char *directory = g_dir_make_tmp ("calendar-refusal-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceOperation) refused = refused_operation (GCAL_CONFERENCE_OPERATION_DONE, GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS);
  g_autoptr (GcalConferenceOperation) plain = refused_operation (GCAL_CONFERENCE_OPERATION_DONE, GCAL_CONFERENCE_REFUSAL_NONE);
  g_autoptr (GcalConferenceOperation) pending = refused_operation (GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  g_autoptr (GError) error = NULL;
  g_free (plain->event_uid);
  plain->event_uid = g_strdup ("plain@example.org");
  g_assert_true (gcal_conference_store_save_operation (store, refused, &error));
  g_assert_true (gcal_conference_store_save_operation (store, plain, &error));
  g_assert_true (gcal_conference_store_save_operation (store, pending, &error));
  g_assert_no_error (error);
  g_clear_object (&store);

  /* A later build's value in a pending line. */
  {
    g_autoptr (GVariant) value = gcal_conference_operation_serialize (pending);
    g_autoptr (GVariant) future = rewritten (value, "{'refusal': <'registration'>}");
    g_autofree char *text = g_variant_print (future, TRUE);
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    g_assert_cmpint (sqlite3_open (path, &db), ==, SQLITE_OK);
    g_assert_cmpint (sqlite3_prepare_v2 (db, "UPDATE operations SET payload=?1 WHERE uuid=?2", -1, &stmt, NULL), ==, SQLITE_OK);
    sqlite3_bind_text (stmt, 1, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text (stmt, 2, pending->uuid, -1, SQLITE_TRANSIENT);
    g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_DONE);
    g_assert_cmpint (sqlite3_changes (db), ==, 1);
    sqlite3_finalize (stmt);
    sqlite3_close (db);
  }

  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  {
    g_autoptr (GcalConferenceOperation) read = gcal_conference_store_load_operation (store, refused->uuid, &error);
    g_assert_no_error (error);
    g_assert_cmpint (read->refusal, ==, GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS);
    g_assert_cmpint (read->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  }
  {
    g_autoptr (GcalConferenceOperation) read = gcal_conference_store_load_operation (store, plain->uuid, &error);
    g_assert_no_error (error);
    g_assert_cmpint (read->refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  }
  {
    g_autoptr (GListModel) list = gcal_conference_store_list_pending (store, &error);
    g_assert_no_error (error);
    g_assert_cmpuint (g_list_model_get_n_items (list), ==, 1);
    g_autoptr (GcalConferenceOperation) read = g_list_model_get_item (list, 0);
    g_assert_cmpstr (read->uuid, ==, pending->uuid);
    g_assert_cmpint (read->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
    g_assert_cmpint (read->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
    g_assert_cmpint (read->refusal, ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
    /* Saved again, the value it could not read becomes UNSPECIFIED. */
    g_assert_true (gcal_conference_store_save_operation (store, read, &error));
    g_assert_no_error (error);
  }
  g_clear_object (&store);
  store = gcal_conference_store_new (file, &error);
  {
    g_autoptr (GcalConferenceOperation) read = gcal_conference_store_load_operation (store, pending->uuid, &error);
    g_assert_no_error (error);
    g_assert_cmpint (read->refusal, ==, GCAL_CONFERENCE_REFUSAL_UNSPECIFIED);
  }
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (directory);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conference/refusal/numbers-never-move", numbers_never_move);
  g_test_add_func ("/conference/refusal/every-code-has-one-source", every_code_has_one_source);
  g_test_add_func ("/conference/refusal/reply-maps-allowlisted-details", reply_maps_allowlisted_details);
  g_test_add_func ("/conference/refusal/reply-unknown-details-are-unspecified", reply_unknown_details_are_unspecified);
  g_test_add_func ("/conference/refusal/reply-classes-keep-their-codes", reply_classes_keep_their_codes);
  g_test_add_func ("/conference/refusal/identity-names-the-profile-check", identity_names_the_profile_check);
  g_test_add_func ("/conference/refusal/wire-request-names-event-checks", wire_request_names_event_checks);
  g_test_add_func ("/conference/refusal/messages-are-fixed", messages_are_fixed);
  g_test_add_func ("/conference/refusal/result-refusal-is-bound-to-its-error", result_refusal_is_bound_to_its_error);
  g_test_add_func ("/conference/refusal/journal-keeps-known-refusals", journal_keeps_known_refusals);
  g_test_add_func ("/conference/refusal/journal-reads-old-payload", journal_reads_old_payload);
  g_test_add_func ("/conference/refusal/journal-unreadable-refusal-reads-unspecified", journal_unreadable_refusal_reads_unspecified);
  g_test_add_func ("/conference/refusal/journal-ignores-unknown-fields", journal_ignores_unknown_fields);
  g_test_add_func ("/conference/refusal/store-reopens-refusals", store_reopens_refusals);
  return g_test_run ();
}
