/* test-declined.c
 *
 * Which event belongs to the user, which one the user has declined (including
 * when a server like Google CalDAV leaves RSVP=TRUE alongside PARTSTAT=DECLINED),
 * which invitations are unanswered, and unified optimistic reply tracking.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <libecal/libecal.h>
#include <libedataserver/libedataserver.h>

#include "gcal-event-reply.h"
#include "gcal-stub-calendar.h"
#include "gcal-timeline.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

#define HEAD "BEGIN:VEVENT\nUID:declined@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\n"
#define TAIL "END:VEVENT\n"

static const gchar * const me[] = { "me@work.example", NULL };

static GcalEvent *
make_event_on (GcalCalendar *calendar,
               const gchar  *body)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autofree gchar *ics = g_strconcat (HEAD, body, TAIL, NULL);
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (component);
  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  return event;
}

static GcalEvent *
make_event (const gchar *body)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);

  return make_event_on (calendar, body);
}

/* How many criticals and warnings were logged while the count was installed. */
static guint logged;
static GLogFunc previous_handler;

static void
count_logged (const gchar   *domain,
              GLogLevelFlags level,
              const gchar   *message,
              gpointer       user_data)
{
  if (level & (G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING))
    logged++;
}

static void
begin_counting_criticals (void)
{
  logged = 0;
  previous_handler = g_log_set_default_handler (count_logged, NULL);
}

static guint
end_counting_criticals (void)
{
  g_log_set_default_handler (previous_handler, NULL);
  return logged;
}

static void
declined (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_true (gcal_event_is_declined (event, me));
}

static void
accepted (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_false (gcal_event_is_declined (event, me));
}

static void
no_attendee (void)
{
  g_autoptr (GcalEvent) organizer_only = make_event (
    "ORGANIZER:mailto:boss@work.example\n");
  g_autoptr (GcalEvent) nobody = make_event ("");

  g_assert_false (gcal_event_has_my_attendee (organizer_only, me));
  g_assert_false (gcal_event_is_declined (organizer_only, me));
  g_assert_false (gcal_event_has_my_attendee (nobody, me));
  g_assert_false (gcal_event_is_declined (nobody, me));
}

static void
other_attendee (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:other@work.example\n");

  g_assert_false (gcal_event_has_my_attendee (event, me));
  g_assert_false (gcal_event_is_declined (event, me));
}

static void
declined_with_rsvp (void)
{
  /* Google CalDAV routinely preserves RSVP=TRUE even after PARTSTAT=DECLINED. */
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED;RSVP=TRUE:mailto:me@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_true (gcal_event_is_declined (event, me));
}

static void
organizer_own_declined_row (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_false (gcal_event_is_declined (event, me));
}

static void
other_attendee_declined (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:other@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_false (gcal_event_is_declined (event, me));
}

static void
tentative (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=TENTATIVE:mailto:me@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_false (gcal_event_is_declined (event, me));
}

static void
declined_among_accepted (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:other@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:third@work.example\n");

  g_assert_true (gcal_event_has_my_attendee (event, me));
  g_assert_true (gcal_event_is_declined (event, me));
}

static void
null_addresses (void)
{
  const gchar * const none[] = { NULL };
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n");
  guint criticals;

  begin_counting_criticals ();
  g_assert_false (gcal_event_has_my_attendee (event, NULL));
  g_assert_false (gcal_event_is_declined (event, NULL));
  g_assert_false (gcal_event_has_my_attendee (event, none));
  g_assert_false (gcal_event_is_declined (event, none));
  criticals = end_counting_criticals ();

  g_assert_cmpuint (criticals, ==, 0);
}

/* Without a calendar the identity cannot be resolved: never the user's,
 * never declined, never a critical. */
static void
null_calendar (void)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    HEAD "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n" TAIL);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalEvent) event = NULL;
  guint criticals;

  g_assert_nonnull (component);
  event = gcal_event_new (NULL, component, &error);
  g_assert_no_error (error);
  g_assert_nonnull (event);

  begin_counting_criticals ();
  g_assert_false (gcal_event_has_my_attendee (event, me));
  g_assert_false (gcal_event_is_declined (event, me));
  criticals = end_counting_criticals ();

  g_assert_cmpuint (criticals, ==, 0);
}

/* A calendar whose source names the user, as an account source does. */
static GcalCalendar *
calendar_with_identity (const gchar *address)
{
  g_autoptr (ESource) source = e_source_new_with_uid ("identity", NULL, NULL);
  g_autoptr (GError) error = NULL;
  GcalCalendar *calendar;

  e_source_authentication_set_user (
    e_source_get_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION),
    address);

  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error,
                             "source", source,
                             NULL);
  g_assert_no_error (error);
  return calendar;
}

/* The timeline resolves the identity once per calendar and applies the
 * predicate to the event itself. */
static void
timeline_classifies (void)
{
  g_autoptr (GcalCalendar) calendar = calendar_with_identity ("me@work.example");
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) declined_event = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n");
  g_autoptr (GcalEvent) accepted_event = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@work.example\n");
  guint criticals;

  gcal_timeline_add_calendar (timeline, calendar);

  begin_counting_criticals ();
  g_assert_true (gcal_timeline_event_is_declined (timeline, declined_event));
  g_assert_false (gcal_timeline_event_is_declined (timeline, accepted_event));
  /* The cached addresses stay transparent for later events. */
  g_assert_true (gcal_timeline_event_is_declined (timeline, declined_event));
  g_assert_false (gcal_timeline_event_is_declined (timeline, accepted_event));
  criticals = end_counting_criticals ();

  g_assert_cmpuint (criticals, ==, 0);
}

/* Without a calendar the user's identity cannot be resolved. */
static void
timeline_null_calendar (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    HEAD "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n" TAIL);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalEvent) event = NULL;
  guint criticals;

  g_assert_nonnull (component);
  event = gcal_event_new (NULL, component, &error);
  g_assert_no_error (error);

  begin_counting_criticals ();
  g_assert_false (gcal_timeline_event_is_declined (timeline, event));
  criticals = end_counting_criticals ();

  g_assert_cmpuint (criticals, ==, 0);
}

/* The decision uses the displayed component only, not its series: an
 * exception that omits the user's attendee row is not hidden, while one that
 * carries a DECLINED row is. */
static void
timeline_detached_exception (void)
{
  g_autoptr (GcalCalendar) calendar = calendar_with_identity ("me@work.example");
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) without_attendee = make_event_on (calendar,
    "RECURRENCE-ID:20261120T100000Z\n"
    "ORGANIZER:mailto:boss@work.example\n");
  g_autoptr (GcalEvent) declined_exception = make_event_on (calendar,
    "RECURRENCE-ID:20261121T100000Z\n"
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n");

  gcal_timeline_add_calendar (timeline, calendar);

  g_assert_false (gcal_timeline_event_is_declined (timeline, without_attendee));
  g_assert_true (gcal_timeline_event_is_declined (timeline, declined_exception));
}

/* An empty timeline has nothing to look up. */
static void
timeline_empty_lookups (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();

  g_assert_null (gcal_timeline_dup_event_by_uid (timeline, "missing"));
}

/* The composite UID of a series: its calendar id and component UID, without a
 * recurrence ID. */
static gchar *
series_uid (GcalCalendar *calendar,
            const gchar  *component_uid)
{
  return g_strdup_printf ("%s:%s", gcal_calendar_get_id (calendar), component_uid);
}

/* A master event matches its own composite UID exactly. */
static void
uid_matches_master (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalEvent) master = NULL;
  g_autoptr (GError) error = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  master = make_event_on (calendar, "");

  g_assert_true (gcal_event_uid_matches (master, gcal_event_get_uid (master)));
}

/* An instance matches its own composite UID exactly, and the rid-less series
 * UID matches it too. */
static void
uid_matches_instance (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalEvent) instance = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree gchar *series = NULL;
  const gchar *instance_uid;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  instance = make_event_on (calendar, "RECURRENCE-ID:20261120T100000Z\n");
  instance_uid = gcal_event_get_uid (instance);
  series = series_uid (calendar, e_cal_component_get_uid (gcal_event_get_component (instance)));

  g_assert_cmpstr (instance_uid, !=, series);
  g_assert_true (gcal_event_uid_matches (instance, instance_uid));
  g_assert_true (gcal_event_uid_matches (instance, series));
}

/* A rid-less event never matches a UID that carries a recurrence ID, so a
 * lookup cannot walk back from a series to one of its instances. */
static void
uid_matches_series_only_forward (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalEvent) master = NULL;
  g_autoptr (GcalEvent) instance = NULL;
  g_autoptr (GError) error = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  master = make_event_on (calendar, "");
  instance = make_event_on (calendar, "RECURRENCE-ID:20261120T100000Z\n");

  g_assert_false (gcal_event_uid_matches (master, gcal_event_get_uid (instance)));
}

static void
uid_matches_other_calendar (void)
{
  g_autoptr (ESource) other_source = e_source_new_with_uid ("other", NULL, NULL);
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalCalendar) other_calendar = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree gchar *other_series = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  other_calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error,
                                   "source", other_source,
                                   NULL);
  g_assert_no_error (error);
  event = make_event_on (calendar, "");
  other_series = series_uid (other_calendar, e_cal_component_get_uid (gcal_event_get_component (event)));

  g_assert_false (gcal_event_uid_matches (event, other_series));
}

static void
uid_matches_other_component (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree gchar *other_uid = NULL;
  g_autofree gchar *near_miss = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  event = make_event_on (calendar, "");
  other_uid = series_uid (calendar, "other@example");
  near_miss = series_uid (calendar, "declined@example-extra");

  g_assert_false (gcal_event_uid_matches (event, other_uid));
  g_assert_false (gcal_event_uid_matches (event, near_miss));
}

/* An event with its own component UID, which may contain colons. */
static GcalEvent *
make_event_with_uid (GcalCalendar *calendar,
                     const gchar  *component_uid,
                     const gchar  *body)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autofree gchar *ics = g_strdup_printf ("BEGIN:VEVENT\nUID:%s\nDTSTAMP:20261101T000000Z\n"
                                           "DTSTART:20261120T100000Z\nDTEND:20261120T110000Z\n%sEND:VEVENT\n",
                                           component_uid, body);
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (component);
  g_assert_cmpstr (e_cal_component_get_uid (component), ==, component_uid);
  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  return event;
}

/* R14: a raw component UID may contain a colon. "meeting:other" is its own
 * event, not an occurrence of "meeting", even though its composite UID starts
 * with the composite UID of "meeting" followed by a colon. */
static void
uid_matches_colon_in_component_uid (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalEvent) meeting = NULL;
  g_autoptr (GcalEvent) other = NULL;
  g_autoptr (GcalEvent) other_instance = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree gchar *other_series = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  meeting = make_event_with_uid (calendar, "meeting", "");
  other = make_event_with_uid (calendar, "meeting:other", "");
  other_instance = make_event_with_uid (calendar, "meeting:other", "RECURRENCE-ID:20261120T100000Z\n");
  other_series = series_uid (calendar, "meeting:other");

  /* The premise: the composite UIDs collide on a prefix and a colon. */
  g_assert_true (g_str_has_prefix (gcal_event_get_uid (other), gcal_event_get_uid (meeting)));

  g_assert_false (gcal_event_uid_matches (other, gcal_event_get_uid (meeting)));
  g_assert_false (gcal_event_uid_matches (other_instance, gcal_event_get_uid (meeting)));
  g_assert_false (gcal_event_uid_matches (meeting, gcal_event_get_uid (other)));

  /* An occurrence of the colon UID still matches its own series. */
  g_assert_true (gcal_event_uid_matches (other, gcal_event_get_uid (other)));
  g_assert_true (gcal_event_uid_matches (other_instance, gcal_event_get_uid (other_instance)));
  g_assert_true (gcal_event_uid_matches (other_instance, other_series));
}

/* R14: a pending decline of "meeting" leaves "meeting:other" alone. */
static void
pending_decline_colon_in_component_uid (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) meeting = NULL;
  g_autoptr (GcalEvent) other = NULL;
  g_autoptr (GError) error = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  meeting = make_event_with_uid (calendar, "meeting", "");
  other = make_event_with_uid (calendar, "meeting:other", "");

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  gcal_timeline_add_pending_decline (timeline, gcal_event_get_uid (meeting));

  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, meeting));
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, other));
}

static void
uid_matches_null_or_empty (void)
{
  g_autoptr (GcalEvent) event = make_event ("");

  g_assert_false (gcal_event_uid_matches (event, NULL));
  g_assert_false (gcal_event_uid_matches (event, ""));
}

/* The timeline lookup is keyed by the composite event UID that search and the
 * Shell provider pass around, not the bare component UID. Pin that convention
 * for a master event. */
static void
timeline_lookup_uses_composite_uid (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalEvent) event = NULL;
  g_autoptr (GError) error = NULL;
  g_autofree gchar *expected = NULL;
  const gchar *component_uid;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);

  event = make_event_on (calendar, "");
  component_uid = e_cal_component_get_uid (gcal_event_get_component (event));

  expected = g_strdup_printf ("%s:%s",
                              gcal_calendar_get_id (calendar),
                              component_uid);

  g_assert_cmpstr (gcal_event_get_uid (event), ==, expected);
  g_assert_cmpstr (gcal_event_get_uid (event), !=, component_uid);
}

static void
count_hide_declined_notify (GcalTimeline *timeline,
                            GParamSpec   *pspec,
                            gpointer      user_data)
{
  (*(guint *) user_data)++;
}

/* The filtering switch starts off, so existing behaviour is unchanged, and
 * notifies only when it actually changes. */
static void
timeline_hide_declined_property (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  guint notifications = 0;
  gboolean hide = TRUE;

  g_object_get (timeline, "hide-declined", &hide, NULL);
  g_assert_false (hide);

  g_signal_connect (timeline, "notify::hide-declined",
                    G_CALLBACK (count_hide_declined_notify), &notifications);

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  g_object_get (timeline, "hide-declined", &hide, NULL);
  g_assert_true (hide);
  g_assert_cmpuint (notifications, ==, 1);

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  g_assert_cmpuint (notifications, ==, 1);
}

/* A pending decline suppresses the matching event, but only while the user asks
 * declined events to be hidden. */
static void
pending_decline_suppresses (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) event = make_event ("");
  const gchar *uid = gcal_event_get_uid (event);

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));

  gcal_timeline_add_pending_decline (timeline, uid);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, event));

  /* Adding it again changes nothing. */
  gcal_timeline_add_pending_decline (timeline, uid);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, event));

  gcal_timeline_remove_pending_decline (timeline, uid);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));

  /* Removing it again changes nothing either. */
  gcal_timeline_remove_pending_decline (timeline, uid);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));
}

/* With hiding off a pending decline leaves the event alone; turning hiding back
 * on makes the same pending decline effective. */
static void
pending_decline_requires_hiding (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) event = make_event ("");

  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));

  gcal_timeline_add_pending_decline (timeline, gcal_event_get_uid (event));
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, event));

  g_object_set (timeline, "hide-declined", FALSE, NULL);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));

  /* And hiding on again does not forget it. */
  g_object_set (timeline, "hide-declined", TRUE, NULL);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, event));
}

/* A rid-less series UID suppresses every instance; an instance UID suppresses
 * only that occurrence. */
static void
pending_decline_series_uid (void)
{
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) first = NULL;
  g_autoptr (GcalEvent) second = NULL;
  g_autoptr (GcalEvent) other = NULL;
  g_autofree gchar *series = NULL;
  g_autoptr (GError) error = NULL;

  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);

  first = make_event_on (calendar, "RECURRENCE-ID:20261120T100000Z\n");
  second = make_event_on (calendar, "RECURRENCE-ID:20261127T100000Z\n");
  other = make_event_on (calendar, "");

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  series = series_uid (calendar, e_cal_component_get_uid (gcal_event_get_component (first)));

  gcal_timeline_add_pending_decline (timeline, series);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, first));
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, second));
  /* The master event has the same series UID, so it matches too. */
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, other));

  /* Replacing the series UID with an instance UID narrows the suppression. */
  gcal_timeline_remove_pending_decline (timeline, series);
  gcal_timeline_add_pending_decline (timeline, gcal_event_get_uid (first));
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, first));
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, second));
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, other));
}

/* The pending set owns its strings: mutating the caller's buffer afterwards
 * does not change the match. */
static void
pending_decline_owns_uid (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) event = make_event ("");
  g_autofree gchar *original = g_strdup (gcal_event_get_uid (event));
  g_autofree gchar *mutable_uid = g_strdup (original);

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  gcal_timeline_add_pending_decline (timeline, mutable_uid);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, event));

  mutable_uid[0] = '\0';
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, event));

  gcal_timeline_remove_pending_decline (timeline, original);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));
}

/* Empty or missing UIDs are ignored instead of becoming a wildcard. */
static void
pending_decline_ignores_empty_uid (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) event = make_event ("");
  guint criticals;

  g_object_set (timeline, "hide-declined", TRUE, NULL);

  begin_counting_criticals ();
  gcal_timeline_add_pending_decline (timeline, NULL);
  gcal_timeline_add_pending_decline (timeline, "");
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, event));
  gcal_timeline_remove_pending_decline (timeline, NULL);
  gcal_timeline_remove_pending_decline (timeline, "");
  criticals = end_counting_criticals ();

  g_assert_cmpuint (criticals, ==, 0);
}

static void
declined_requires_all_matching_attendees (void)
{
  const gchar * const aliases[] = { "me@work.example", "alias@work.example", NULL };
  g_autoptr (GcalEvent) mixed = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:alias@work.example\n");
  g_autoptr (GcalEvent) second_rsvp = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED;RSVP=TRUE:mailto:alias@work.example\n");
  g_autoptr (GcalEvent) both_declined = make_event (
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:alias@work.example\n");

  g_assert_false (gcal_event_is_declined (mixed, aliases));
  g_assert_true (gcal_event_is_declined (second_rsvp, aliases));
  g_assert_true (gcal_event_is_declined (both_declined, aliases));
}

static GcalCalendar *
google_calendar_for (const gchar *address)
{
  g_autoptr (ESource) collection = e_source_new_with_uid ("google-acct", NULL, NULL);
  g_autoptr (ESource) source = e_source_new_with_uid ("google-cal", NULL, NULL);
  g_autofree gchar *escaped = g_uri_escape_string (address, NULL, FALSE);
  g_autofree gchar *path = g_strdup_printf ("/caldav/v2/%s/events", escaped);
  g_autoptr (GError) error = NULL;
  GcalCalendar *calendar;

  e_source_backend_set_backend_name (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), "google");
  e_source_collection_set_identity (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), address);
  e_source_set_parent (source, "google-acct");
  e_source_webdav_set_resource_path (e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND), path);

  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error,
                             "source", source,
                             "parent-source", collection,
                             NULL);
  g_assert_no_error (error);
  return calendar;
}

static void
unanswered_invitation_rules (void)
{
  g_autoptr (GcalCalendar) calendar = google_calendar_for ("me@work.example");
  g_autoptr (GcalEvent) needs_action = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) omitted_partstat = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) accepted_with_rsvp = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) tentative_with_rsvp = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=TENTATIVE;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) declined_with_rsvp_ev = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) cancelled = make_event_on (calendar,
    "STATUS:CANCELLED\n"
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) own_event = make_event_on (calendar,
    "ORGANIZER:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");

  g_assert_true (gcal_event_is_unanswered_invitation (needs_action, me));
  g_assert_true (gcal_event_is_unanswered_invitation (omitted_partstat, me));
  g_assert_false (gcal_event_is_unanswered_invitation (accepted_with_rsvp, me));
  g_assert_false (gcal_event_is_unanswered_invitation (tentative_with_rsvp, me));
  g_assert_false (gcal_event_is_unanswered_invitation (declined_with_rsvp_ev, me));
  g_assert_false (gcal_event_is_unanswered_invitation (cancelled, me));
  g_assert_false (gcal_event_is_unanswered_invitation (own_event, me));
}

static void
count_pending_signal (GcalTimeline *timeline,
                      gpointer      user_data)
{
  (*(guint *) user_data)++;
}

static void
pending_reply_unified_tracking (void)
{
  g_autoptr (GcalCalendar) calendar = calendar_with_identity ("me@work.example");
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalEvent) invite = make_event_on (calendar,
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) organized = make_event_on (calendar,
    "ORGANIZER:mailto:me@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:me@work.example\n");
  const gchar *uid = gcal_event_get_uid (invite);
  guint changes = 0;

  g_object_set (timeline, "hide-declined", TRUE, NULL);
  g_signal_connect (timeline, "pending-replies-changed", G_CALLBACK (count_pending_signal), &changes);

  g_assert_cmpint (gcal_timeline_get_event_rsvp_status (timeline, organized), ==, GCAL_EVENT_ATTENDEE_PART_NONE);
  g_assert_cmpint (gcal_timeline_get_event_rsvp_status (timeline, invite), ==, GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION);

  gcal_timeline_set_pending_reply (timeline, uid, GCAL_EVENT_ATTENDEE_PART_TENTATIVE);
  g_assert_cmpuint (changes, ==, 1);
  g_assert_cmpint (gcal_timeline_get_effective_reply (timeline, invite), ==, GCAL_EVENT_ATTENDEE_PART_TENTATIVE);
  g_assert_cmpint (gcal_timeline_get_event_rsvp_status (timeline, invite), ==, GCAL_EVENT_ATTENDEE_PART_TENTATIVE);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, invite));

  /* Switching to DECLINED hides it and confirming keeps it suppressed until EDS delivers the update. */
  gcal_timeline_set_pending_reply (timeline, uid, GCAL_EVENT_ATTENDEE_PART_DECLINED);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, invite));
  gcal_timeline_confirm_pending_reply (timeline, uid);
  g_assert_true (gcal_timeline_event_is_pending_declined (timeline, invite));

  /* Removing on failure restores the stored NEEDS-ACTION status immediately. */
  gcal_timeline_remove_pending_reply (timeline, uid);
  g_assert_false (gcal_timeline_event_is_pending_declined (timeline, invite));
  g_assert_cmpint (gcal_timeline_get_effective_reply (timeline, invite), ==, GCAL_EVENT_ATTENDEE_PART_NEEDS_ACTION);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/declined/declined", declined);
  g_test_add_func ("/declined/declined-requires-all-matching", declined_requires_all_matching_attendees);
  g_test_add_func ("/declined/accepted", accepted);
  g_test_add_func ("/declined/tentative", tentative);
  g_test_add_func ("/declined/no-attendee", no_attendee);
  g_test_add_func ("/declined/other-attendee", other_attendee);
  g_test_add_func ("/declined/declined-with-rsvp", declined_with_rsvp);
  g_test_add_func ("/declined/organizer-own-declined-row", organizer_own_declined_row);
  g_test_add_func ("/declined/other-attendee-declined", other_attendee_declined);
  g_test_add_func ("/declined/declined-among-accepted", declined_among_accepted);
  g_test_add_func ("/declined/null-addresses", null_addresses);
  g_test_add_func ("/declined/null-calendar", null_calendar);
  g_test_add_func ("/declined/timeline-classifies", timeline_classifies);
  g_test_add_func ("/declined/timeline-null-calendar", timeline_null_calendar);
  g_test_add_func ("/declined/timeline-detached-exception", timeline_detached_exception);
  g_test_add_func ("/declined/timeline-empty-lookups", timeline_empty_lookups);
  g_test_add_func ("/declined/timeline-lookup-uses-composite-uid", timeline_lookup_uses_composite_uid);
  g_test_add_func ("/declined/timeline-hide-declined-property", timeline_hide_declined_property);
  g_test_add_func ("/declined/uid-matches-master", uid_matches_master);
  g_test_add_func ("/declined/uid-matches-instance", uid_matches_instance);
  g_test_add_func ("/declined/uid-matches-series-only-forward", uid_matches_series_only_forward);
  g_test_add_func ("/declined/uid-matches-other-calendar", uid_matches_other_calendar);
  g_test_add_func ("/declined/uid-matches-other-component", uid_matches_other_component);
  g_test_add_func ("/declined/uid-matches-null-or-empty", uid_matches_null_or_empty);
  g_test_add_func ("/declined/uid-matches-colon-in-component-uid", uid_matches_colon_in_component_uid);
  g_test_add_func ("/declined/pending-decline-colon-in-component-uid", pending_decline_colon_in_component_uid);
  g_test_add_func ("/declined/pending-decline-suppresses", pending_decline_suppresses);
  g_test_add_func ("/declined/pending-decline-requires-hiding", pending_decline_requires_hiding);
  g_test_add_func ("/declined/pending-decline-series-uid", pending_decline_series_uid);
  g_test_add_func ("/declined/pending-decline-owns-uid", pending_decline_owns_uid);
  g_test_add_func ("/declined/pending-decline-ignores-empty-uid", pending_decline_ignores_empty_uid);
  g_test_add_func ("/declined/unanswered-invitation-rules", unanswered_invitation_rules);
  g_test_add_func ("/declined/pending-reply-unified-tracking", pending_reply_unified_tracking);
  return g_test_run ();
}
