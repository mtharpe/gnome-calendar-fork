/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-test-calendar.h"
#include "gcal-event-invitees.h"
#include "gcal-event-reply.h"
#include "gcal-series-test-backend.h"

/* Invitation replies: the user's PARTSTAT is saved through the calendar
 * write backend, and nothing else in the stored event changes. */

static gboolean read_only;
static gboolean creates_messages;

gboolean
__wrap_gcal_calendar_is_read_only (GcalCalendar *calendar)
{
  return read_only;
}

gboolean
__wrap_e_client_check_capability (EClient *client, const gchar *capability)
{
  return creates_messages && !g_strcmp0 (capability, E_CAL_STATIC_CAPABILITY_CREATE_MESSAGES);
}

static const gchar * const me[] = { "me@work.example", NULL };
static const gchar * const stranger[] = { "nobody@work.example", NULL };

#define INVITE(extra) \
  "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n" \
  "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\nSUMMARY:Planning\r\nSEQUENCE:3\r\n" \
  extra \
  "ORGANIZER;CN=Boss:mailto:boss@work.example\r\n" \
  "ATTENDEE;PARTSTAT=ACCEPTED:mailto:boss@work.example\r\n" \
  "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:MAILTO:Me@Work.Example\r\n" \
  "ATTENDEE;PARTSTAT=TENTATIVE;RSVP=TRUE:mailto:other@work.example\r\n" \
  "END:VEVENT\r\n"

/* The future half of a series split from INVITE(): its own UID, starting where
 * the past series ended, with the same organizer and attendees. */
#define FUTURE_INVITE(extra) \
  "BEGIN:VEVENT\r\nUID:invite-future@example.org\r\nDTSTAMP:20261101T000000Z\r\n" \
  "DTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nSUMMARY:Planning\r\nSEQUENCE:0\r\n" \
  extra \
  "ORGANIZER;CN=Boss:mailto:boss@work.example\r\n" \
  "ATTENDEE;PARTSTAT=ACCEPTED:mailto:boss@work.example\r\n" \
  "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:MAILTO:Me@Work.Example\r\n" \
  "END:VEVENT\r\n"

typedef struct
{
  GcalManager *manager;
  GListStore *calendars;
  GcalCalendar *calendar;
  SeriesBackend *backend;
} Fixture;

static void
setup (Fixture *f, gconstpointer data)
{
  read_only = FALSE;
  creates_messages = TRUE;
  f->calendars = gcal_test_calendar_model_new ();
  f->calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  f->backend = series_backend_new ();
  f->manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", f->backend, NULL);
}

static void
teardown (Fixture *f, gconstpointer data)
{
  g_clear_object (&f->manager); g_clear_object (&f->backend);
  g_clear_object (&f->calendar); g_clear_object (&f->calendars);
  gcal_test_calendar_transport_clear ();
}

static void
done (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}

static gboolean
reply (Fixture *f, GcalEvent *occurrence, const gchar * const *addresses,
       GcalEventAttendeePartStat value, GcalReplyScope scope, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_event_reply_async (f->manager, occurrence, addresses, value, scope, NULL, done, &pending);
  while (!pending)
    g_main_context_iteration (NULL, TRUE);
  g_autoptr (GAsyncResult) result = pending;
  return gcal_event_reply_finish (f->manager, result, error);
}

/* Stores @ics and returns it as an event of the fixture calendar. */
static GcalEvent *
stored_event (Fixture *f, const char *ics)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (component);
  series_backend_put (f->backend, component);
  return gcal_event_new (f->calendar, component, NULL);
}

/* A generated occurrence of @master, exactly as the calendar projects it. */
static GcalEvent *
occurrence_of (Fixture *f, GcalEvent *master, const char *start, const char *end)
{
  g_autoptr (ECalComponent) occurrence = e_cal_component_clone (gcal_event_get_component (master));
  ICalComponent *ical = e_cal_component_get_icalcomponent (occurrence);
  ICalTime *rid = i_cal_time_new_from_string (start);
  i_cal_component_add_property (ical, i_cal_property_new_recurrenceid (rid));
  i_cal_component_set_dtstart (ical, rid); g_object_unref (rid);
  ICalTime *until = i_cal_time_new_from_string (end);
  i_cal_component_set_dtend (ical, until); g_object_unref (until);
  return gcal_event_new (f->calendar, occurrence, NULL);
}

static ECalComponent *
stored (Fixture *f, const char *key)
{
  ECalComponent *component = g_hash_table_lookup (f->backend->events, key);
  g_assert_nonnull (component);
  return component;
}

/* The PARTSTAT and RSVP of the attendee whose value contains @who. */
static ICalParameterPartstat
partstat_of (ECalComponent *component, const char *who, gboolean *rsvp)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  for (ICalProperty *prop = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY); prop;
       g_object_unref (prop), prop = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY))
    {
      g_autofree char *value = g_ascii_strdown (i_cal_property_get_attendee (prop), -1);
      if (!strstr (value, who)) continue;
      ICalParameter *param = i_cal_property_get_first_parameter (prop, I_CAL_PARTSTAT_PARAMETER);
      ICalParameterPartstat partstat = param ? i_cal_parameter_get_partstat (param) : I_CAL_PARTSTAT_NEEDSACTION;
      g_clear_object (&param);
      if (rsvp)
        {
          param = i_cal_property_get_first_parameter (prop, I_CAL_RSVP_PARAMETER);
          *rsvp = param && i_cal_parameter_get_rsvp (param) == I_CAL_RSVP_TRUE;
          g_clear_object (&param);
        }
      g_object_unref (prop);
      return partstat;
    }
  g_assert_not_reached ();
}

static void
single_accept (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) event = stored_event (f, INVITE (""));
  g_assert_cmpint (gcal_event_get_my_reply (event, me), ==, GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION);
  g_autoptr (GError) error = NULL;
  g_assert_true (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_kind, ==, GCAL_CALENDAR_WRITE_UPDATE);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_ALL);
  ECalComponent *saved = stored (f, "invite@example.org|");
  gboolean rsvp = TRUE;
  g_assert_cmpint (partstat_of (saved, "me@work.example", &rsvp), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_false (rsvp);
  g_assert_cmpint (partstat_of (saved, "boss@work.example", NULL), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpint (partstat_of (saved, "other@work.example", &rsvp), ==, I_CAL_PARTSTAT_TENTATIVE);
  g_assert_true (rsvp);
  g_assert_cmpint (e_cal_component_get_sequence (saved), ==, 3);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (saved)), ==, "Planning");
  /* The shown event is not changed by the save. */
  g_assert_cmpint (gcal_event_get_my_reply (event, me), ==, GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION);
}

/* An EDS offline-cache acknowledgement must not complete an attendee reply. */
static void
offline_reply_not_saved (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) event = stored_event (f, INVITE (""));
  g_autoptr (GError) error = NULL;
  gboolean rsvp = FALSE;

  f->backend->offline = TRUE;
  g_assert_false (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_error (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|"), "me@work.example", &rsvp), ==, I_CAL_PARTSTAT_NEEDSACTION);
  g_assert_true (rsvp);
}

static void
unchanged_no_write (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) pending = stored_event (f, INVITE (""));
  g_autoptr (GError) error = NULL;
  g_assert_true (reply (f, pending, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_autoptr (GcalEvent) accepted = gcal_event_new (f->calendar, stored (f, "invite@example.org|"), NULL);
  g_assert_cmpint (gcal_event_get_my_reply (accepted, me), ==, GCAL_EVENT_ATTENDEE_PART_ACCEPTED);
  g_assert_false (gcal_event_reply_is_pending (accepted, me));
  f->backend->writes = 0;
  g_assert_true (reply (f, accepted, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}

static void
recurring_this (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) master = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;COUNT=4\r\nEXDATE:20261123T120000Z\r\n"));
  g_autoptr (GcalEvent) second = occurrence_of (f, master, "20261109T120000Z", "20261109T130000Z");
  g_autoptr (GError) error = NULL;
  g_assert_true (reply (f, second, me, GCAL_EVENT_ATTENDEE_PART_TENTATIVE, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_ONLY);
  ECalComponent *exception = stored (f, "invite@example.org|20261109T120000Z");
  g_assert_true (e_cal_component_is_instance (exception));
  g_assert_cmpint (partstat_of (exception, "me@work.example", NULL), ==, I_CAL_PARTSTAT_TENTATIVE);
  g_assert_cmpint (e_cal_component_get_sequence (exception), ==, 3);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
  g_assert_cmpuint (g_hash_table_size (f->backend->events), ==, 2);
  /* The override is written without the series' recurrence rules. */
  ICalComponent *override = e_cal_component_get_icalcomponent (exception);
  g_assert_cmpint (i_cal_component_count_properties (override, I_CAL_RRULE_PROPERTY), ==, 0);
  g_assert_cmpint (i_cal_component_count_properties (override, I_CAL_EXDATE_PROPERTY), ==, 0);
  g_assert_true (e_cal_component_has_recurrences (stored (f, "invite@example.org|")));
}

static void
recurring_all (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) master = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;COUNT=4\r\n"));
  /* A stored exception, moved an hour later, still pending the user's reply. */
  g_autoptr (ECalComponent) moved = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "RECURRENCE-ID:20261116T120000Z\r\nDTSTART:20261116T130000Z\r\nDTEND:20261116T140000Z\r\n"
    "SUMMARY:Planning (moved)\r\nSEQUENCE:4\r\nORGANIZER:mailto:boss@work.example\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, moved);
  g_autoptr (GcalEvent) second = occurrence_of (f, master, "20261109T120000Z", "20261109T130000Z");
  g_autoptr (GError) error = NULL;
  g_assert_true (reply (f, second, me, GCAL_EVENT_ATTENDEE_PART_DECLINED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 2);
  /* The exception is written last, alone. */
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_ONLY);
  ECalComponent *series = stored (f, "invite@example.org|");
  ECalComponent *exception = stored (f, "invite@example.org|20261116T120000Z");
  g_assert_cmpint (partstat_of (series, "me@work.example", NULL), ==, I_CAL_PARTSTAT_DECLINED);
  g_assert_cmpint (partstat_of (exception, "me@work.example", NULL), ==, I_CAL_PARTSTAT_DECLINED);
  g_assert_cmpint (e_cal_component_get_sequence (series), ==, 3);
  g_assert_cmpint (e_cal_component_get_sequence (exception), ==, 4);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (exception)), ==, "Planning (moved)");
  g_assert_false (g_hash_table_contains (f->backend->events, "invite@example.org|20261109T120000Z"));
}

static void
unconfirmed_is_failure (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) event = stored_event (f, INVITE (""));
  f->backend->fail_at = 1;
  g_autoptr (GError) error = NULL;
  g_assert_false (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_error (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}

/* With ALL, a failed master write stops before the exceptions. */
static void
all_stops_at_first_failure (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) master = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;COUNT=4\r\n"));
  g_autoptr (ECalComponent) moved = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "RECURRENCE-ID:20261116T120000Z\r\nDTSTART:20261116T130000Z\r\nDTEND:20261116T140000Z\r\n"
    "ORGANIZER:mailto:boss@work.example\r\nATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, moved);
  f->backend->fail_at = 1;
  g_autoptr (GError) error = NULL;
  g_assert_false (reply (f, master, me, GCAL_EVENT_ATTENDEE_PART_DECLINED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_error (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|20261116T120000Z"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
}

/* The master was saved but a later exception wasn't: the error says so,
 * instead of claiming the organizer wasn't told. */
static void
all_partially_saved (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) master = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;COUNT=4\r\n"));
  g_autoptr (ECalComponent) moved = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "RECURRENCE-ID:20261116T120000Z\r\nDTSTART:20261116T130000Z\r\nDTEND:20261116T140000Z\r\n"
    "ORGANIZER:mailto:boss@work.example\r\nATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, moved);
  f->backend->fail_at = 2;
  g_autoptr (GError) error = NULL;
  g_assert_false (reply (f, master, me, GCAL_EVENT_ATTENDEE_PART_DECLINED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_error (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_PARTIALLY_SAVED);
  g_assert_cmpstr (error->message, ==, "Your reply was saved for some of these events, but not all. Try again to finish.");
  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_DECLINED);
}

/* After a "this and future" split the two halves are separate series. A reply
 * to every meeting of one half writes that half only. */
static void
split_series_reply_all_stays_in_its_half (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) past = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;UNTIL=20261109T120000Z\r\nEXDATE:20261102T120000Z\r\n"));
  g_autoptr (GcalEvent) future = stored_event (f, FUTURE_INVITE ("RRULE:FREQ=WEEKLY;COUNT=3\r\nRDATE:20261201T120000Z\r\n"));
  g_autoptr (GcalEvent) occurrence = occurrence_of (f, past, "20261109T120000Z", "20261109T130000Z");
  g_autoptr (GError) error = NULL;

  g_assert_true (reply (f, occurrence, me, GCAL_EVENT_ATTENDEE_PART_DECLINED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (g_hash_table_size (f->backend->events), ==, 2);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_DECLINED);
  g_assert_cmpint (partstat_of (stored (f, "invite-future@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
  /* Neither half's recurrence data is touched by a reply. */
  ICalComponent *past_ical = e_cal_component_get_icalcomponent (stored (f, "invite@example.org|"));
  g_assert_cmpint (i_cal_component_count_properties (past_ical, I_CAL_EXDATE_PROPERTY), ==, 1);
  g_assert_cmpint (i_cal_component_count_properties (past_ical, I_CAL_RRULE_PROPERTY), ==, 1);
  ICalComponent *future_ical = e_cal_component_get_icalcomponent (stored (f, "invite-future@example.org|"));
  g_assert_cmpint (i_cal_component_count_properties (future_ical, I_CAL_RDATE_PROPERTY), ==, 1);
  g_assert_cmpint (e_cal_component_get_sequence (stored (f, "invite-future@example.org|")), ==, 0);
}

/* One meeting of the future half, then every meeting of it: the override made
 * by the first reply follows the second, and the past half never changes. */
static void
split_series_reply_one_then_all (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) past = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;UNTIL=20261109T120000Z\r\n"));
  g_autoptr (GcalEvent) future = stored_event (f, FUTURE_INVITE ("RRULE:FREQ=WEEKLY;COUNT=4\r\nEXDATE:20261130T120000Z\r\n"));
  g_autoptr (GcalEvent) second = occurrence_of (f, future, "20261123T120000Z", "20261123T130000Z");
  g_autoptr (GError) error = NULL;

  g_assert_true (reply (f, second, me, GCAL_EVENT_ATTENDEE_PART_TENTATIVE, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_assert_cmpint (partstat_of (stored (f, "invite-future@example.org|20261123T120000Z"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_TENTATIVE);
  g_assert_cmpint (partstat_of (stored (f, "invite-future@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);

  f->backend->writes = 0;
  g_assert_true (reply (f, future, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_assert_cmpuint (g_hash_table_size (f->backend->events), ==, 3);
  g_assert_cmpint (partstat_of (stored (f, "invite-future@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpint (partstat_of (stored (f, "invite-future@example.org|20261123T120000Z"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpint (i_cal_component_count_properties (e_cal_component_get_icalcomponent (stored (f, "invite-future@example.org|")),
                                                     I_CAL_EXDATE_PROPERTY), ==, 1);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
}

/* A very long attendee list: only the user's own entry changes, and the reply
 * is still one write. */
static void
oversized_attendee_list_changes_only_the_user (Fixture *f, gconstpointer data)
{
  g_autoptr (GString) ics = g_string_new ("BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
                                          "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\nSUMMARY:Planning\r\n"
                                          "ORGANIZER;CN=Boss:mailto:boss@work.example\r\n"
                                          "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\r\n");
  const guint guests = 3000;
  for (guint i = 0; i < guests; i++)
    g_string_append_printf (ics, "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:bulk%u@example.org\r\n", i);
  g_string_append (ics, "END:VEVENT\r\n");
  g_autoptr (GcalEvent) event = stored_event (f, ics->str);
  g_autoptr (GError) error = NULL;

  g_assert_true (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  ECalComponent *saved = stored (f, "invite@example.org|");
  g_assert_cmpint (i_cal_component_count_properties (e_cal_component_get_icalcomponent (saved), I_CAL_ATTENDEE_PROPERTY), ==, guests + 1);
  g_assert_cmpint (partstat_of (saved, "me@work.example", NULL), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpint (partstat_of (saved, "bulk0@example.org", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
  g_assert_cmpint (partstat_of (saved, "bulk2999@example.org", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
}

/* An invitation whose attendee lines are damaged is not one the user can
 * reply to: nothing is written. */
static void
damaged_attendee_lines_are_not_a_reply_target (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) event = stored_event (f,
    "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\nSUMMARY:Planning\r\n"
    "ORGANIZER:mailto:boss@work.example\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:@work.example\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:someone-else@work.example\r\n"
    "END:VEVENT\r\n");
  g_autoptr (GError) error = NULL;

  g_assert_cmpint (gcal_event_get_my_reply (event, me), ==, GCAL_EVENT_ATTENDEE_PART_NONE);
  g_assert_false (gcal_event_can_reply (event, me));
  g_assert_false (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_error (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}

static void
not_attendee_refused (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) event = stored_event (f, INVITE (""));
  g_autoptr (GError) error = NULL;
  g_assert_cmpint (gcal_event_get_my_reply (event, stranger), ==, GCAL_EVENT_ATTENDEE_PART_NONE);
  g_assert_false (reply (f, event, stranger, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_error (error, GCAL_EVENT_REPLY_ERROR, GCAL_EVENT_REPLY_ERROR_NOT_SAVED);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}

static void
can_reply_rules (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) event = stored_event (f, INVITE (""));
  /* Attendee on a writable calendar that delivers replies. */
  g_assert_true (gcal_calendar_can_deliver_replies (f->calendar));
  g_assert_true (gcal_event_can_reply (event, me));
  /* Not an attendee at all. */
  g_assert_false (gcal_event_can_reply (event, stranger));
  g_assert_false (gcal_event_can_reply (event, NULL));
  /* The organizer is you (also listed as an attendee). */
  const gchar * const boss[] = { "boss@work.example", NULL };
  g_assert_false (gcal_event_can_reply (event, boss));
  /* No organizer: not an invitation. */
  g_autoptr (ECalComponent) personal = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:personal@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) no_organizer = gcal_event_new (f->calendar, personal, NULL);
  g_assert_false (gcal_event_can_reply (no_organizer, me));
  /* Read-only calendar. */
  read_only = TRUE;
  g_assert_false (gcal_event_can_reply (event, me));
  read_only = FALSE;
  /* The backend can't deliver a reply. */
  creates_messages = FALSE;
  g_assert_false (gcal_calendar_can_deliver_replies (f->calendar));
  g_assert_false (gcal_event_can_reply (event, me));
}

/* A Google calendar (stub) with @uid, under a collection of @backend, whose
 * WebDAV resource is @path and whose CalendarAutoSchedule is @auto_schedule. */
static GcalCalendar *
webdav_calendar (const char *uid, const char *backend, const char *path, gboolean auto_schedule)
{
  g_autoptr (ESource) collection = e_source_new_with_uid ("collection", NULL, NULL);
  e_source_backend_set_backend_name (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), backend);
  g_autoptr (ESource) source = e_source_new_with_uid (uid, NULL, NULL);
  e_source_set_parent (source, "collection");
  ESourceWebdav *webdav = e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);
  e_source_webdav_set_resource_path (webdav, path);
  e_source_webdav_set_calendar_auto_schedule (webdav, auto_schedule);
  return g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL, "source", source, "parent-source", collection, NULL);
}

#define PRIMARY "/caldav/v2/me%40work.example/events"

/* A Google calendar delivers replies by saving whatever its
 * CalendarAutoSchedule setting: EDS marks SCHEDULE-AGENT=CLIENT only when
 * creating, never on the modify a reply is. Any other collection doesn't
 * deliver without the create-messages capability. */
static void
google_collection_delivers (Fixture *f, gconstpointer data)
{
  creates_messages = FALSE;
  const char *backends[] = { "google", "webdav" };
  for (guint i = 0; i < G_N_ELEMENTS (backends); i++)
    for (guint auto_schedule = 0; auto_schedule < 2; auto_schedule++)
      {
        g_autoptr (GcalCalendar) calendar = webdav_calendar ("collection-calendar", backends[i], PRIMARY, auto_schedule);
        g_autofree char *name = gcal_calendar_dup_collection_backend (calendar, NULL);
        g_assert_cmpstr (name, ==, backends[i]);
        g_assert_cmpint (gcal_calendar_can_deliver_replies (calendar), ==, i == 0);
      }
}

/* The user's own Google calendar with the EDS default (auto-schedule off). */
static void
google_auto_schedule_off (Fixture *f, gconstpointer data)
{
  creates_messages = FALSE;
  g_autoptr (GcalCalendar) calendar = webdav_calendar ("collection-calendar", "google", PRIMARY, FALSE);
  g_assert_true (gcal_calendar_can_deliver_replies (calendar));
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (INVITE (""));
  g_autoptr (GcalEvent) event = gcal_event_new (calendar, component, NULL);
  g_assert_true (gcal_event_can_reply (event, me));
}

/* On Google, replies go only from the user's own calendar, whose CalDAV id is
 * the user's address; never from a shared or delegated calendar's copy. */
static void
google_own_calendar_only (Fixture *f, gconstpointer data)
{
  creates_messages = FALSE;
  const struct { const char *path; gboolean own; } cases[] = {
    { PRIMARY, TRUE },
    { "/caldav/v2/Me%40Work.Example/events/", TRUE },
    { "/calendar/dav/me@work.example/events/", TRUE },
    { "/calendars/me%40work.example/", TRUE },
    { "/caldav/v2/team%40group.calendar.google.com/events", FALSE },
    { "/caldav/v2/boss%40work.example/events", FALSE },
    { "/calendars/boss%40work.example/default/", FALSE },
    { "", FALSE },
  };
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      g_autoptr (GcalCalendar) calendar = webdav_calendar ("collection-calendar", "google", cases[i].path, TRUE);
      g_autoptr (ECalComponent) component = e_cal_component_new_from_string (INVITE (""));
      g_autoptr (GcalEvent) event = gcal_event_new (calendar, component, NULL);
      g_test_message ("%s", cases[i].path);
      g_assert_cmpint (gcal_event_can_reply (event, me), ==, cases[i].own);
    }
}

/* "You" and the reply row match addresses the same way. */
static void
shared_address_matcher (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:spaced@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\n"
    "ORGANIZER:mailto:boss@work.example\r\nEND:VEVENT\r\n");
  ICalProperty *attendee = i_cal_property_new_attendee (" MAILTO: Me@Work.Example ");
  i_cal_property_take_parameter (attendee, i_cal_parameter_new_partstat (I_CAL_PARTSTAT_TENTATIVE));
  i_cal_component_take_property (e_cal_component_get_icalcomponent (component), attendee);
  series_backend_put (f->backend, component);
  g_autoptr (GcalEvent) event = gcal_event_new (f->calendar, component, NULL);

  g_autoptr (GPtrArray) invitees = gcal_event_dup_invitees (event, me);
  gboolean you = FALSE;
  for (guint i = 0; i < invitees->len; i++)
    you |= ((GcalInvitee *) g_ptr_array_index (invitees, i))->is_you;
  g_assert_true (you);
  g_assert_true (gcal_event_can_reply (event, me));
  g_assert_cmpint (gcal_event_get_my_reply (event, me), ==, GCAL_EVENT_ATTENDEE_PART_TENTATIVE);
  g_assert_true (gcal_address_is_mine ("mailto:me@work.example", me));
  g_assert_false (gcal_address_is_mine ("mailto:other@work.example", me));
  g_assert_false (gcal_address_is_mine ("mailto:", me));
}

/* EWS and Microsoft 365 deliver meeting responses via receive_objects
 * (METHOD:REPLY), while CalDAV schedules on save (modify_object); all three
 * require E_CAL_STATIC_CAPABILITY_CREATE_MESSAGES. Mode 0: backend is the
 * calendar source's own; mode 1: the collection's. */
static void
create_messages_backends (Fixture *f, gconstpointer data)
{
  gboolean in_collection = GPOINTER_TO_INT (data);
  const char *backends[] = { "ews", "microsoft365", "caldav" };
  for (guint i = 0; i < G_N_ELEMENTS (backends); i++)
    {
      g_autoptr (ESource) collection = e_source_new_with_uid ("collection", NULL, NULL);
      /* "source" is the UID the wrapped gcal_calendar_get_client answers for. */
      g_autoptr (ESource) source = e_source_new_with_uid ("source", NULL, NULL);
      if (in_collection)
        {
          e_source_backend_set_backend_name (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), backends[i]);
          e_source_backend_set_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), "caldav");
          e_source_set_parent (source, "collection");
        }
      else
        e_source_backend_set_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), backends[i]);
      g_autoptr (GcalCalendar) calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL,
        "source", source, "parent-source", in_collection ? collection : NULL, NULL);
      g_assert_nonnull (gcal_calendar_get_client (calendar));
      creates_messages = TRUE;
      g_assert_true (gcal_calendar_can_deliver_replies (calendar));
      creates_messages = FALSE;
      g_assert_false (gcal_calendar_can_deliver_replies (calendar));
    }
}

static void
ews_and_m365_use_receive_reply (Fixture *f, gconstpointer data)
{
  const char *backends[] = { "ews", "microsoft365", "caldav" };
  for (guint i = 0; i < G_N_ELEMENTS (backends); i++)
    {
      g_autoptr (ESource) collection = e_source_new_with_uid ("collection", NULL, NULL);
      g_autoptr (ESource) source = e_source_new_with_uid ("source", NULL, NULL);
      g_autoptr (ECalComponent) component = e_cal_component_new_from_string (INVITE (""));
      g_autoptr (GError) error = NULL;

      e_source_backend_set_backend_name (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), backends[i]);
      e_source_set_parent (source, "collection");
      g_autoptr (GcalCalendar) calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL,
        "source", source, "parent-source", collection, NULL);
      g_autoptr (GcalEvent) event = gcal_event_new (calendar, component, NULL);

      series_backend_put (f->backend, component);
      g_assert_true (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
      g_assert_no_error (error);
      g_assert_cmpint (f->backend->last_kind, ==,
                       i < 2 ? GCAL_CALENDAR_WRITE_RECEIVE_REPLY : GCAL_CALENDAR_WRITE_UPDATE);
    }
}

static void
pending_rsvp_is_answered (Fixture *f, gconstpointer data)
{
  /* The PARTSTAT already matches, but the organizer asked for an answer. */
  const char *pending =
    "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\nSUMMARY:Planning\r\nSEQUENCE:3\r\n"
    "ORGANIZER;CN=Boss:mailto:boss@work.example\r\n"
    "ATTENDEE;PARTSTAT=ACCEPTED;RSVP=TRUE:mailto:me@work.example\r\n"
    "END:VEVENT\r\n";
  g_autoptr (GcalEvent) event = stored_event (f, pending);
  g_autoptr (GError) error = NULL;

  g_assert_true (gcal_event_reply_is_pending (event, me));
  g_assert_true (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);

  ECalComponent *saved = stored (f, "invite@example.org|");
  gboolean rsvp = TRUE;
  g_assert_cmpint (partstat_of (saved, "me@work.example", &rsvp), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_false (rsvp);
}

static void
recurring_all_skips_cancelled_exception (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) master = stored_event (f, INVITE ("RRULE:FREQ=WEEKLY;COUNT=4\r\n"));
  g_autoptr (ECalComponent) cancelled = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:invite@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "RECURRENCE-ID:20261109T120000Z\r\nDTSTART:20261109T120000Z\r\nDTEND:20261109T130000Z\r\n"
    "SUMMARY:Planning\r\nSTATUS:CANCELLED\r\n"
    "ORGANIZER;CN=Boss:mailto:boss@work.example\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\r\n"
    "END:VEVENT\r\n");
  g_autoptr (GcalEvent) occurrence = occurrence_of (f, master, "20261116T120000Z", "20261116T130000Z");
  g_autoptr (GError) error = NULL;

  series_backend_put (f->backend, cancelled);
  g_assert_true (reply (f, occurrence, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_no_error (error);
  /* Only the master is written; the cancelled detached exception is skipped. */
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_ACCEPTED);
  g_assert_cmpint (partstat_of (stored (f, "invite@example.org|20261109T120000Z"), "me@work.example", NULL), ==, I_CAL_PARTSTAT_NEEDSACTION);
}

/* An organizer's single-occurrence invitation: the calendar stores only the
 * detached occurrence, with no master to write. "All events" answers every
 * occurrence the calendar holds, which is the one stored. */
static void
series_all_without_master (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) detached = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:office-hours@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "RECURRENCE-ID:20261102T120000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\n"
    "SUMMARY:Office hours\r\n"
    "ORGANIZER;CN=Host:mailto:host@work.example\r\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\r\n"
    "END:VEVENT\r\n");
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->calendar, detached, NULL);
  g_autoptr (GError) error = NULL;

  series_backend_put (f->backend, detached);

  g_assert_true (reply (f, occurrence, me, GCAL_EVENT_ATTENDEE_PART_DECLINED, GCAL_REPLY_SCOPE_ALL, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_assert_cmpint (partstat_of (stored (f, "office-hours@example.org|20261102T120000Z"), "me@work.example", NULL),
                   ==, I_CAL_PARTSTAT_DECLINED);
}

static void
reply_holds_default_application (Fixture *f, gconstpointer data)
{
  g_autoptr (GApplication) app = g_application_new (NULL, G_APPLICATION_NON_UNIQUE);
  g_autoptr (GcalEvent) event = stored_event (f, INVITE (""));
  g_autoptr (GError) error = NULL;
  gpointer weak_app = app;

  g_object_add_weak_pointer (G_OBJECT (app), &weak_app);
  g_application_set_default (app);

  g_assert_true (reply (f, event, me, GCAL_EVENT_ATTENDEE_PART_ACCEPTED, GCAL_REPLY_SCOPE_THIS, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_nonnull (g_object_get_data (G_OBJECT (app), "gcal-operation-lifetime"));

  g_application_set_default (NULL);
  g_clear_object (&app);
  g_assert_null (weak_app);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/event-reply/single-accept", Fixture, NULL, setup, single_accept, teardown);
  g_test_add ("/event-reply/offline-reply-not-saved", Fixture, NULL, setup, offline_reply_not_saved, teardown);
  g_test_add ("/event-reply/unchanged-no-write", Fixture, NULL, setup, unchanged_no_write, teardown);
  g_test_add ("/event-reply/pending-rsvp-is-answered", Fixture, NULL, setup, pending_rsvp_is_answered, teardown);
  g_test_add ("/event-reply/recurring-this", Fixture, NULL, setup, recurring_this, teardown);
  g_test_add ("/event-reply/recurring-all", Fixture, NULL, setup, recurring_all, teardown);
  g_test_add ("/event-reply/recurring-all-skips-cancelled-exception", Fixture, NULL, setup, recurring_all_skips_cancelled_exception, teardown);
  g_test_add ("/event-reply/series-all-without-master", Fixture, NULL, setup, series_all_without_master, teardown);
  g_test_add ("/event-reply/holds-default-application", Fixture, NULL, setup, reply_holds_default_application, teardown);
  g_test_add ("/event-reply/split-series-all-stays-in-its-half", Fixture, NULL, setup, split_series_reply_all_stays_in_its_half, teardown);
  g_test_add ("/event-reply/split-series-one-then-all", Fixture, NULL, setup, split_series_reply_one_then_all, teardown);
  g_test_add ("/event-reply/oversized-attendee-list", Fixture, NULL, setup, oversized_attendee_list_changes_only_the_user, teardown);
  g_test_add ("/event-reply/damaged-attendee-lines", Fixture, NULL, setup, damaged_attendee_lines_are_not_a_reply_target, teardown);
  g_test_add ("/event-reply/unconfirmed-is-failure", Fixture, NULL, setup, unconfirmed_is_failure, teardown);
  g_test_add ("/event-reply/all-stops-at-first-failure", Fixture, NULL, setup, all_stops_at_first_failure, teardown);
  g_test_add ("/event-reply/not-attendee-refused", Fixture, NULL, setup, not_attendee_refused, teardown);
  g_test_add ("/event-reply/can-reply-rules", Fixture, NULL, setup, can_reply_rules, teardown);
  g_test_add ("/event-reply/all-partially-saved", Fixture, NULL, setup, all_partially_saved, teardown);
  g_test_add ("/event-reply/create-messages-backends", Fixture, GINT_TO_POINTER (FALSE), setup, create_messages_backends, teardown);
  g_test_add ("/event-reply/create-messages-collection-backends", Fixture, GINT_TO_POINTER (TRUE), setup, create_messages_backends, teardown);
  g_test_add ("/event-reply/ews-and-m365-use-receive-reply", Fixture, NULL, setup, ews_and_m365_use_receive_reply, teardown);
  g_test_add ("/event-reply/google-collection-delivers", Fixture, NULL, setup, google_collection_delivers, teardown);
  g_test_add ("/event-reply/google-auto-schedule-off", Fixture, NULL, setup, google_auto_schedule_off, teardown);
  g_test_add ("/event-reply/google-own-calendar-only", Fixture, NULL, setup, google_own_calendar_only, teardown);
  g_test_add ("/event-reply/shared-address-matcher", Fixture, NULL, setup, shared_address_matcher, teardown);
  return g_test_run ();
}
