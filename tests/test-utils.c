/* test-utils.c
 *
 * Copyright © 2018 Georges Basile Stavracas Neto <georges.stavracas@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <adwaita.h>
#include <glib.h>
#include <locale.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "gcal-utils.h"

#define EVENT_STRING_FOR_DATE(dtstart,dtend) \
  "BEGIN:VEVENT\n"                           \
  "SUMMARY:Stub event\n"                     \
  "UID:example@uid\n"                        \
  "DTSTAMP:19970114T170000Z\n"               \
  "DTSTART"dtstart"\n"                       \
  "DTEND"dtend"\n"                           \
  "END:VEVENT\n"

#define STUB_CALENDAR_VTZ(dtstart,dtend)               \
  "BEGIN:VCALENDAR\n"                                  \
  "VERSION:2.0\n"                                      \
  "METHOD:PUBLISH\n"                                   \
  "BEGIN:VTIMEZONE\n"                                  \
  "TZID:StubTz\n"                                      \
  "BEGIN:STANDARD\n"                                   \
  "DTSTART:16011028T030000\n"                          \
  "RRULE:FREQ=YEARLY;BYDAY=-1SU;BYMONTH=10\n"          \
  "TZOFFSETFROM:+0200\n"                               \
  "TZOFFSETTO:+0100\n"                                 \
  "END:STANDARD\n"                                     \
  "BEGIN:DAYLIGHT\n"                                   \
  "DTSTART:16010325T020000\n"                          \
  "RRULE:FREQ=YEARLY;BYDAY=-1SU;BYMONTH=3\n"           \
  "TZOFFSETFROM:+0100\n"                               \
  "TZOFFSETTO:+0200\n"                                 \
  "END:DAYLIGHT\n"                                     \
  "END:VTIMEZONE\n"                                    \
  "BEGIN:VEVENT\n"                                     \
  "DTSTART;TZID=StubTz"dtstart"\n"                     \
  "DTEND;TZID=StubTz"dtend"\n"                         \
  "LOCATION:somewhere\n"                               \
  "SEQUENCE:0\n"                                       \
  "UID:389584207457478\n"                              \
  "DTSTAMP:20240608T184316Z\n"                         \
  "SUMMARY:Test time zone\n"                           \
  "CATEGORIES:\n"                                      \
  "END:VEVENT\n"                                       \
  "END:VCALENDAR\n"

/*********************************************************************************************************************/

static void
date_time_from_icaltime (void)
{
  struct
    {
      const gchar *string;
      const gchar *start;
      const gchar *end;
    }
  events[] = {
    {
      .string = EVENT_STRING_FOR_DATE (";TZID=America/New_York:20241209T170000",
                                       ";TZID=America/New_York:20241209T180000"),
      .start = "2024-12-09T17:00:00-05",
      .end = "2024-12-09T18:00:00-05",
    },
    {
      .string = EVENT_STRING_FOR_DATE (":20240709T170000Z", ":20240709T180000Z"),
      .start = "2024-07-09T17:00:00Z",
      .end = "2024-07-09T18:00:00Z",
    },
    {
      // Virtual time zone in standard time
      .string = STUB_CALENDAR_VTZ (":20241103T103000", ":20241103T114500"),
      .start = "2024-11-03T10:30:00+01",
      .end = "2024-11-03T11:45:00+01",
    },
    {
      // Virtual time zone with Daylight Saving Time
      .string = STUB_CALENDAR_VTZ (":20240603T103000", ":20240603T114500"),
      .start = "2024-06-03T10:30:00+02",
      .end = "2024-06-03T11:45:00+02",
    },
  };

  for (gsize i = 0; i < G_N_ELEMENTS (events); i++)
    {

      g_autoptr (GDateTime) gdt_start = NULL;
      g_autoptr (GDateTime) gdt_end = NULL;
      g_autoptr (ICalTime) dt_start = NULL;
      g_autoptr (ICalTime) dt_end = NULL;
      g_autofree gchar *start_str = NULL;
      g_autofree gchar *end_str = NULL;
      ICalComponent *comp = NULL;

      comp = i_cal_component_new_from_string (events[i].string);
      g_assert_nonnull (comp);

      dt_start = i_cal_component_get_dtstart (comp);
      g_assert_nonnull (dt_start);
      gdt_start = gcal_date_time_from_icaltime (dt_start);
      g_assert_nonnull (gdt_start);

      dt_end = i_cal_component_get_dtend (comp);
      g_assert_nonnull (dt_end);
      gdt_end = gcal_date_time_from_icaltime (dt_end);
      g_assert_nonnull (gdt_end);

      start_str = g_date_time_format_iso8601 (gdt_start);
      end_str = g_date_time_format_iso8601 (gdt_end);

      g_assert_cmpstr (start_str, ==, events[i].start);
      g_assert_cmpstr (end_str, ==, events[i].end);

      g_clear_object (&comp);
    }
}

/*********************************************************************************************************************/

#define GOOGLE_SAMPLE_DESCRIPTION \
"-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-\n" \
"Entrar com o Google Meet: https://meet.google.com/abc-defg-hij\n"                          \
"\n"                                                                                        \
"Saiba mais sobre o Meet em: https://support.google.com/a/users/answer/9282720\n"           \
"\n"                                                                                        \
"Não edite esta seção.\n"                                                                   \
"-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-"

#define GOOGLE_SAMPLE_DESCRIPTION_WITH_COMMENT \
"TROLOLO\n"                                                                                 \
"-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-\n" \
"Entrar com o Google Meet: https://meet.google.com/abc-defg-hij\n"                          \
"\n"                                                                                        \
"Saiba mais sobre o Meet em: https://support.google.com/a/users/answer/9282720\n"           \
"\n"                                                                                        \
"Não edite esta seção.\n"                                                                   \
"-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-"

#define TEAMS_SAMPLE_DESCRIPTION \
"________________________________________________________________________________\n" \
"Réunion Microsoft Teams\n" \
"Joindre : https://teams.microsoft.com/meet/12345678912345?p=0AbCdEfGjKLm1nOjTj\n" \
"Numéro de réunion : 123 456 789 123 45\n" \
"Code secret : abcdefgh\n" \
"________________________________\n" \
"Besoin d’aide?<https://aka.ms/JoinTeamsMeeting?omkt=fr-CA> | Référence système<https://teams.microsoft.com/l/meetup-join/19%3ameeting_KLMNTABC02UJKL5OC00ZWJhLThhNDgtYmJlYTI2ZTE5YzM0%40abc.v2/0?context=%7b%22Tid%22%3a%3f5f042f-920a-4035-8dc7-477b5dce3c73%22%2c%22Oid%22%3a%aa4dd47c-47a1-4a00-b766-6e5f83e7d367%22%7d>\n" \
"Pour les organisateurs : Options de réunion<https://teams.microsoft.com/meetingOptions/?organizerId=690add55-d0e3-4605-ac28-a3a08193c212&tenantId=43743467-968a-4ded-8250-afd003a4a407&threadId=19_meeting_Yjk5NTI0M2UtNjA5OC00ZWJhLThhNDgtYmJlYTI2ZTE5YzM0&messageId=100&language=fr-CA>\n" \
"________________________________________________________________________________"


static void
extract_human_conference (void)
{
  const char *headings[] = { "Join Zoom meeting", "Join Google Meet", "Join Microsoft Teams meeting" };
  const char *urls[] = { "https://zoom.us/j/123456789?pwd=a%2Bb&omn=fixture", "https://meet.google.com/abc-defg-hij", "https://teams.microsoft.com/l/meetup-join/fixture?context=%7b%7d" };
  for (guint i = 0; i < G_N_ELEMENTS (headings); i++)
    for (guint crlf = 0; crlf < 2; crlf++)
      {
        const char *newline = crlf ? "\r\n" : "\n";
        g_autofree char *text = g_strdup_printf ("Résumé & <notes>%s%s%s%s%s%sAfter notes", newline, newline, headings[i], newline, urls[i], newline);
        g_autofree char *description = NULL, *uri = NULL;
        gcal_util_extract_meeting_url (text, &description, &uri);
        g_assert_cmpstr (uri, ==, urls[i]);
        g_autofree char *expected = g_strdup_printf ("Résumé & <notes>%s%s%sAfter notes", newline, newline, newline);
        g_assert_cmpstr (description, ==, expected);
      }
  const char *foreign = "Join Zoom meeting\nhttps://example.org/meeting";
  g_autofree char *description = NULL, *uri = NULL;
  gcal_util_extract_meeting_url (foreign, &description, &uri);
  g_assert_null (uri);
  g_assert_cmpstr (description, ==, foreign);
}

static void
extract_calendar_conference (void)
{
  const char *names[] = { "Zoom", "Google Meet", "Microsoft Teams" };
  const char *urls[] = { "https://zoom.us/j/123456789", "https://meet.google.com/abc-defg-hij", "https://teams.microsoft.com/l/meetup-join/fixture" };
  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    {
      g_autofree char *text = g_strdup_printf ("Agenda\n\n[Calendar video conference]\n%s\n%s\n[/Calendar video conference]\nNotes", names[i], urls[i]);
      g_autofree char *description = NULL;
      g_autofree char *uri = NULL;
      gcal_util_extract_meeting_url (text, &description, &uri);
      g_assert_cmpstr (uri, ==, urls[i]);
      g_assert_cmpstr (description, ==, "Agenda\n\n\nNotes");
    }
  const char *invalid = "[Calendar video conference]\nZoom\nhttps://example.org/j/123\n[/Calendar video conference]";
  g_autofree char *description = NULL;
  g_autofree char *uri = NULL;
  gcal_util_extract_meeting_url (invalid, &description, &uri);
  g_assert_null (uri);
  g_assert_cmpstr (description, ==, invalid);
}

static void
extract_meeting_url (void)
{
  g_autofree char *description = NULL;
  g_autofree char *meeting_url = NULL;

  gcal_util_extract_meeting_url (GOOGLE_SAMPLE_DESCRIPTION, &description, &meeting_url);
  g_assert_cmpstr (description, ==, "");
  g_assert_cmpstr (meeting_url, ==, "https://meet.google.com/abc-defg-hij");

  g_clear_pointer (&description, g_free);
  g_clear_pointer (&meeting_url, g_free);

  gcal_util_extract_meeting_url (GOOGLE_SAMPLE_DESCRIPTION_WITH_COMMENT, &description, &meeting_url);
  g_assert_cmpstr (description, ==, "TROLOLO\n");
  g_assert_cmpstr (meeting_url, ==, "https://meet.google.com/abc-defg-hij");

  g_clear_pointer (&description, g_free);
  g_clear_pointer (&meeting_url, g_free);

  gcal_util_extract_meeting_url (TEAMS_SAMPLE_DESCRIPTION, &description, &meeting_url);
  g_assert_cmpstr (description, ==, "");
  g_assert_cmpstr (meeting_url, ==, "https://teams.microsoft.com/meet/12345678912345?p=0AbCdEfGjKLm1nOjTj");

  g_clear_pointer (&description, g_free);
  g_clear_pointer (&meeting_url, g_free);

  /* Multibyte UTF-8 before Google delimiter and a short URL abutting closing delimiter. */
  const char *utf8_google =
    "Café ☕ reunión\n"
    "-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-\n"
    "Join: https://meet.google.com/a-b"
    "-::~:~::~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~:~::~:~::-";
  gcal_util_extract_meeting_url (utf8_google, &description, &meeting_url);
  g_assert_cmpstr (description, ==, "Café ☕ reunión\n");
  g_assert_cmpstr (meeting_url, ==, "https://meet.google.com/a-b");

  g_clear_pointer (&description, g_free);
  g_clear_pointer (&meeting_url, g_free);

  /* Multibyte UTF-8 before Teams delimiter and a Teams URL with no trailing newline. */
  const char *utf8_teams =
    "Résumé — équipe\n"
    "________________________________________________________________________________"
    "Join: https://teams.microsoft.com/meet/123456"
    "________________________________________________________________________________";
  gcal_util_extract_meeting_url (utf8_teams, &description, &meeting_url);
  g_assert_cmpstr (description, ==, "Résumé — équipe\n");
  g_assert_cmpstr (meeting_url, ==, "https://teams.microsoft.com/meet/123456");
}

static void
get_month_name_bounds (void)
{
  g_assert_nonnull (gcal_util_get_month_name (0));
  g_assert_nonnull (gcal_util_get_month_name (11));

#ifndef G_DISABLE_CHECKS
  g_test_expect_message ("Utils", G_LOG_LEVEL_CRITICAL, "*i >= 0 && i < 12*");
  g_assert_null (gcal_util_get_month_name (-1));
  g_test_assert_expected_messages ();

  g_test_expect_message ("Utils", G_LOG_LEVEL_CRITICAL, "*i >= 0 && i < 12*");
  g_assert_null (gcal_util_get_month_name (12));
  g_test_assert_expected_messages ();
#endif
}

static void
build_component_null_final_date (void)
{
  g_autoptr (GDateTime) start = g_date_time_new_utc (2026, 11, 5, 0, 0, 0);
  g_autoptr (ECalComponent) comp = gcal_util_build_component_from_details ("All Day", start, NULL);
  ECalComponentDateTime *dtend;

  g_assert_nonnull (comp);
  dtend = e_cal_component_get_dtend (comp);
  g_assert_nonnull (dtend);
  g_assert_cmpint (i_cal_time_get_day (e_cal_component_datetime_get_value (dtend)), ==, 6);
  e_cal_component_datetime_free (dtend);
}

/*********************************************************************************************************************/

typedef struct {
  const char *locale_name;
  int         week_start_index;
} LocaleIsoWeekDay;

static void
test_first_weekday (void)
{
  LocaleIsoWeekDay test_cases[] = {
    { "C",           7 }, // Baseline standard (Sunday)
    { "en_US.UTF-8", 7 }, // US Standard (Sunday)
    { "de_DE.UTF-8", 1 }, // Euro Standard (Monday)
    { "en_GB.UTF-8", 1 }, // UK Standard (Monday)
    { "fa_IR.UTF-8", 6 }  // Iran, Somalia, Afghanistan (Saturday)
  };

  const char* initial_locale = setlocale (LC_ALL, NULL);

  for (size_t i = 0; i < G_N_ELEMENTS (test_cases); ++i)
  {
    LocaleIsoWeekDay testcase = test_cases[i];
    char *current_locale = setlocale (LC_ALL, testcase.locale_name);

    if (!current_locale)
      {
        g_message ("Locale %s not installed. Skipping", testcase.locale_name);
        continue;
      }
    else
      {
        g_message ("Testing locale %s", testcase.locale_name);
        g_assert_cmpint (testcase.week_start_index, ==, gcal_util_get_first_weekday_iso ());
      }
  }

  /* restore locale */
  setlocale (LC_ALL, initial_locale);
}

/*********************************************************************************************************************/

static void
check_recurrence_dialog (gboolean    deleting,
                         const char *this_label,
                         const char *future_label)
{
  AdwDialog *dialog = gcal_util_new_recurrence_dialog (deleting);
  AdwAlertDialog *alert = ADW_ALERT_DIALOG (g_object_ref_sink (dialog));

  g_assert_true (adw_alert_dialog_has_response (alert, "cancel"));
  g_assert_true (adw_alert_dialog_has_response (alert, "this-only"));
  g_assert_true (adw_alert_dialog_has_response (alert, "all-future"));
  g_assert_false (adw_alert_dialog_has_response (alert, "all-events"));
  g_assert_false (adw_alert_dialog_has_response (alert, "subsequent-events"));
  g_assert_false (adw_alert_dialog_has_response (alert, "close"));
  g_assert_cmpstr (adw_alert_dialog_get_response_label (alert, "cancel"), ==, "_Cancel");
  g_assert_cmpstr (adw_alert_dialog_get_response_label (alert, "this-only"), ==, this_label);
  g_assert_cmpstr (adw_alert_dialog_get_response_label (alert, "all-future"), ==, future_label);
  g_assert_cmpstr (adw_alert_dialog_get_close_response (alert), ==, "cancel");
  g_assert_cmpstr (adw_alert_dialog_get_default_response (alert), ==, "cancel");

  /* Body is a sentence, not a lead-in to the buttons, and explains "future". */
  g_assert_false (g_str_has_suffix (adw_alert_dialog_get_body (alert), ":"));
  g_assert_nonnull (strstr (adw_alert_dialog_get_body (alert), "every later one"));

  /* One policy: all responses destructive when deleting, none when modifying. */
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (alert, "this-only"), ==,
                   deleting ? ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_DEFAULT);
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (alert, "all-future"), ==,
                   deleting ? ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_DEFAULT);
  g_assert_cmpint (adw_alert_dialog_get_response_appearance (alert, "cancel"), ==, ADW_RESPONSE_DEFAULT);

  g_object_unref (alert);
}

static void
recurrence_dialog_two_choices (void)
{
  check_recurrence_dialog (FALSE, "_Only This Event", "_All Future Events");
  check_recurrence_dialog (TRUE, "_Delete Only This Event", "_Delete All Future Events");
}

/*********************************************************************************************************************/

static gchar *
notes_text (const gchar *description,
            gchar      **out_markup)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GRegex) anchors = g_regex_new ("</?a[^>]*>", 0, 0, NULL);
  g_autofree gchar *no_anchors = NULL;
  gchar *markup, *text = NULL;

  markup = gcal_util_notes_to_markup (description);
  g_assert_nonnull (markup);

  /* pango_parse_markup() doesn't know <a>, which GtkLabel handles itself */
  no_anchors = g_regex_replace_literal (anchors, markup, -1, 0, "", 0, NULL);
  pango_parse_markup (no_anchors, -1, 0, NULL, &text, NULL, &error);
  g_assert_no_error (error);

  if (out_markup)
    *out_markup = markup;
  else
    g_free (markup);

  return text;
}

static void
notes_plain_ampersand (void)
{
  g_autofree gchar *text = notes_text ("Q&A <prep> 1 < 2", NULL);

  g_assert_cmpstr (text, ==, "Q&A <prep> 1 < 2");
}

static void
notes_html (void)
{
  g_autofree gchar *text = notes_text ("Hi<br>Agenda:<p>One &amp; two</p>", NULL);

  g_assert_cmpstr (text, ==, "Hi\nAgenda:\nOne & two");
}

static void
notes_link (void)
{
  g_autofree gchar *markup = NULL;
  g_autofree gchar *text = notes_text ("See https://example.com/a?b=1&c=2 now", &markup);

  g_assert_nonnull (strstr (markup, "<a href=\"https://example.com/a?b=1&amp;c=2\">"));
  g_assert_cmpstr (text, ==, "See https://example.com/a?b=1&c=2 now");
}

static void
notes_only_meeting_url (void)
{
  g_assert_null (gcal_util_notes_to_markup (NULL));
  g_assert_null (gcal_util_notes_to_markup (""));
  g_assert_null (gcal_util_notes_to_markup ("  <br> "));
}

static void
notes_teams_boilerplate (void)
{
  g_autofree gchar *markup = NULL;
  g_autofree gchar *text = notes_text ("Agenda for Q&A\n\n\n\n"
                                       "________________________________________________________________________________\n"
                                       "Microsoft Teams meeting\n"
                                       "Join: <https://teams.example.com/l/meetup-join/abc?x=1&y=2>\n"
                                       "Meeting ID: 123 456 789\n"
                                       "________________________________________________________________________________\n",
                                       &markup);

  g_assert_nonnull (strstr (text, "Microsoft Teams"));
  g_assert_nonnull (strstr (text, "<https://teams.example.com/l/meetup-join/abc?x=1&y=2>"));
  g_assert_null (strstr (text, "\n\n\n"));
  g_assert_true (g_str_has_prefix (text, "Agenda for Q&A\n\n___"));
}

static void
notes_office_and_small_tags (void)
{
  g_autofree gchar *text = notes_text ("Agenda<o:p></o:p><br><small>x</small>", NULL);

  g_assert_cmpstr (text, ==, "Agenda\nx");
}

static void
notes_list_items (void)
{
  g_autofree gchar *text = notes_text ("<ul><li>One</li><li>Two</li></ul>", NULL);

  g_assert_cmpstr (text, ==, "\xE2\x80\xA2 One\n\xE2\x80\xA2 Two");
}

static void
notes_style_dropped (void)
{
  g_autofree gchar *text = notes_text ("<style>p{margin:0}</style>Hi", NULL);
  g_autofree gchar *self_closing = notes_text ("<script src=\"x\"/>After", NULL);
  g_autofree gchar *head_with_header = notes_text ("<head><title>T</title></header>skip</head>Body", NULL);
  g_autofree gchar *case_href = notes_text ("<a title=\"href=https://wrong.example\" HREF=\"https://right.example/p\">Link</a>", NULL);

  g_assert_cmpstr (text, ==, "Hi");
  g_assert_cmpstr (self_closing, ==, "After");
  g_assert_cmpstr (head_with_header, ==, "Body");
  g_assert_cmpstr (case_href, ==, "Link (https://right.example/p)");
  g_assert_null (gcal_util_notes_to_markup ("<style>body { color: red; }"));
}

static void
notes_quoted_gt_attribute (void)
{
  g_autofree gchar *text = notes_text ("<a title=\"a>b\" href=\"https://x.example\">link</a>", NULL);

  g_assert_cmpstr (text, ==, "link (https://x.example)");
}

/* A link whose text differs keeps its target, which is then clickable. */
static void
notes_anchor_target (void)
{
  g_autofree gchar *markup = NULL;
  g_autofree gchar *text = notes_text ("<p>See the <a href=\"https://x.example/agenda?a=1&amp;b=2\">Agenda</a> and "
                                       "<a href='https://x.example/same'>https://x.example/same</a>.</p>"
                                       "<a href=\"mailto:al@x.example\">Al</a>", &markup);

  g_assert_cmpstr (text, ==, "See the Agenda (https://x.example/agenda?a=1&b=2) and https://x.example/same.\nAl");
  g_assert_nonnull (strstr (markup, "<a href=\"https://x.example/agenda?a=1&amp;b=2\">"));
}

static void
notes_named_entities (void)
{
  g_autofree gchar *text = notes_text ("<p>It&rsquo;s &lsquo;a&rsquo; &ldquo;b&rdquo; 1&ndash;2 &mdash; more&hellip; "
                                       "&copy; &reg; &trade; &bull; &middot; &amp;</p>", NULL);

  g_assert_cmpstr (text, ==, "It’s ‘a’ “b” 1–2 — more… © ® ™ • · &");
}

static void
notes_comments_dropped (void)
{
  g_autofree gchar *text = notes_text ("<!-- converted from rtf --><p>Hi<!--[if gte mso 9]><xml>x</xml><![endif]--> there</p>", NULL);

  g_assert_cmpstr (text, ==, "Hi there");
}

static void
notes_invalid_utf8 (void)
{
  g_autofree gchar *text = notes_text ("bad \xff byte", NULL);

  g_assert_true (g_utf8_validate (text, -1, NULL));
  g_assert_true (g_str_has_prefix (text, "bad "));
}

static void
notes_tag_scan_stops_at_nul (void)
{
  if (g_test_subprocess ())
    {
      gsize page_size = sysconf (_SC_PAGESIZE);
      gchar *memory = mmap (NULL, 2 * page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      g_assert_true (memory != MAP_FAILED);
      g_assert_cmpint (mprotect (memory + page_size, page_size, PROT_NONE), ==, 0);

      /* "<b" and its NUL are the last three readable bytes. The name scan must
       * stop at the NUL instead of reading into the protected page. */
      gchar *text = memory + page_size - 3;
      memcpy (text, "<b", 3);
      g_assert_false (gcal_util_notes_has_html (text));

      munmap (memory, 2 * page_size);
      return;
    }

  /* An out-of-bounds read crosses into the protected page and kills the child. */
  g_test_trap_subprocess (NULL, 10 * G_TIME_SPAN_SECOND, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
}

/*********************************************************************************************************************/

/* #29 R15: a recurrence question always answers, exactly once. Closed, or
 * with its window destroyed, it answers "none", so the caller's pending state
 * is released. @data: 0, the window is destroyed; 1, the question is closed
 * first (the control); 2, it is answered first. */
typedef struct
{
  guint answers;
  GcalRecurrenceModType mod;
} RecurrenceAnswers;
static void
recurrence_answer (GcalEvent *event, GcalRecurrenceModType mod, gpointer data)
{
  RecurrenceAnswers *answers = data;
  answers->answers++;
  answers->mod = mod;
}
static void
recurrence_question_answers_when_closed (gconstpointer data)
{
  guint how = GPOINTER_TO_UINT (data);
  RecurrenceAnswers answers = { 0, GCAL_RECURRENCE_MOD_ALL };
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  gtk_window_present (window);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:question@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261120T100000Z\r\n"
    "DTEND:20261120T110000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) event = gcal_event_new (NULL, component, NULL);
  g_assert_nonnull (event);
  gcal_util_ask_recurrence_modification_type (GTK_WIDGET (window), event, FALSE, recurrence_answer, &answers);
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_true (ADW_IS_ALERT_DIALOG (dialog));
  if (how == 1)
    adw_dialog_force_close (dialog);
  else if (how == 2)
    g_signal_emit_by_name (dialog, "response", "this-only");
  gtk_window_destroy (window);
  for (gint64 end = g_get_monotonic_time () + 500 * G_TIME_SPAN_MILLISECOND; g_get_monotonic_time () < end;)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpuint (answers.answers, ==, 1);
  g_assert_cmpint (answers.mod, ==, how == 2 ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_NONE);
}

typedef struct
{
  guint answers;
  GcalReplyScope scope;
  gboolean cancelled;
} ReplyScopeAnswers;

static void
reply_scope_answer (GcalReplyScope scope, gboolean cancelled, gpointer data)
{
  ReplyScopeAnswers *answers = data;
  answers->answers++;
  answers->scope = scope;
  answers->cancelled = cancelled;
}

static void
reply_scope_question_answers_when_closed (gconstpointer data)
{
  guint how = GPOINTER_TO_UINT (data);
  ReplyScopeAnswers answers = { 0, GCAL_REPLY_SCOPE_THIS, FALSE };
  GtkWindow *window = GTK_WINDOW (adw_window_new ());
  g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
  gtk_window_present (window);
  while (g_main_context_iteration (NULL, FALSE))
    ;
  gcal_util_ask_reply_scope (GTK_WIDGET (window), reply_scope_answer, &answers);
  AdwDialog *dialog = adw_window_get_visible_dialog (ADW_WINDOW (window));
  g_assert_true (ADW_IS_ALERT_DIALOG (dialog));
  if (how == 1)
    adw_dialog_force_close (dialog);
  else if (how == 2)
    g_signal_emit_by_name (dialog, "response", "all");
  gtk_window_destroy (window);
  for (gint64 end = g_get_monotonic_time () + 500 * G_TIME_SPAN_MILLISECOND; g_get_monotonic_time () < end;)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  g_assert_cmpuint (answers.answers, ==, 1);
  g_assert_cmpint (answers.cancelled, ==, how != 2);
  if (how == 2)
    g_assert_cmpint (answers.scope, ==, GCAL_REPLY_SCOPE_ALL);
}

gint
main (gint   argc,
      gchar *argv[])
{
  g_setenv ("TZ", "UTC", TRUE);

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();
  g_test_bug_base ("https://gitlab.gnome.org/GNOME/gnome-calendar/-/issues/");

  g_test_add_func ("/utils/extract-human-conference", extract_human_conference);
  g_test_add_func ("/utils/date-time/date_time_from_icaltime", date_time_from_icaltime);
  g_test_add_func ("/utils/misc/extract_meeting_url", extract_meeting_url);
  g_test_add_func ("/utils/misc/get_month_name_bounds", get_month_name_bounds);
  g_test_add_func ("/utils/misc/build_component_null_final_date", build_component_null_final_date);
  g_test_add_func ("/utils/misc/calendar-conference", extract_calendar_conference);
  g_test_add_func ("/utils/misc/get_first_weekday", test_first_weekday);
  g_test_add_func ("/utils/recurrence-dialog/two-choices", recurrence_dialog_two_choices);
  g_test_add_data_func ("/utils/recurrence-dialog/answers-when-window-destroyed", GUINT_TO_POINTER (0), recurrence_question_answers_when_closed);
  g_test_add_data_func ("/utils/recurrence-dialog/answers-when-closed", GUINT_TO_POINTER (1), recurrence_question_answers_when_closed);
  g_test_add_data_func ("/utils/recurrence-dialog/answers-once-when-answered", GUINT_TO_POINTER (2), recurrence_question_answers_when_closed);
  g_test_add_data_func ("/utils/reply-scope-dialog/answers-when-window-destroyed", GUINT_TO_POINTER (0), reply_scope_question_answers_when_closed);
  g_test_add_data_func ("/utils/reply-scope-dialog/answers-when-closed", GUINT_TO_POINTER (1), reply_scope_question_answers_when_closed);
  g_test_add_data_func ("/utils/reply-scope-dialog/answers-once-when-answered", GUINT_TO_POINTER (2), reply_scope_question_answers_when_closed);

  g_test_add_func ("/utils/notes/plain-ampersand", notes_plain_ampersand);
  g_test_add_func ("/utils/notes/html", notes_html);
  g_test_add_func ("/utils/notes/link", notes_link);
  g_test_add_func ("/utils/notes/only-meeting-url", notes_only_meeting_url);
  g_test_add_func ("/utils/notes/teams-boilerplate", notes_teams_boilerplate);
  g_test_add_func ("/utils/notes/office-and-small-tags", notes_office_and_small_tags);
  g_test_add_func ("/utils/notes/list-items", notes_list_items);
  g_test_add_func ("/utils/notes/style-dropped", notes_style_dropped);
  g_test_add_func ("/utils/notes/quoted-gt-attribute", notes_quoted_gt_attribute);
  g_test_add_func ("/utils/notes/invalid-utf8", notes_invalid_utf8);
  g_test_add_func ("/utils/notes/anchor-target", notes_anchor_target);
  g_test_add_func ("/utils/notes/named-entities", notes_named_entities);
  g_test_add_func ("/utils/notes/comments-dropped", notes_comments_dropped);
  g_test_add_func ("/utils/notes/tag-scan-stops-at-nul", notes_tag_scan_stops_at_nul);

  return g_test_run ();
}
