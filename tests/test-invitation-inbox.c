/* test-invitation-inbox.c
 *
 * Verifies the unanswered Invitation Inbox model: filtering, chronological
 * sorting, recurring series deduplication, visibility, and live optimistic
 * reply updates.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <libecal/libecal.h>
#include <libedataserver/libedataserver.h>

#include "gcal-invitation-inbox.h"
#include "gcal-stub-calendar.h"
#include "gcal-timeline.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ECalComponent, g_object_unref)

static GcalCalendar *
make_google_calendar (const gchar *uid,
                      const gchar *address,
                      gboolean     visible)
{
  g_autoptr (ESource) collection = e_source_new_with_uid ("google-collection", NULL, NULL);
  g_autoptr (ESource) source = e_source_new_with_uid (uid, NULL, NULL);
  g_autofree gchar *escaped = g_uri_escape_string (address, NULL, FALSE);
  g_autofree gchar *path = g_strdup_printf ("/caldav/v2/%s/events", escaped);
  g_autoptr (GError) error = NULL;
  GcalCalendar *calendar;

  e_source_backend_set_backend_name (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), "google");
  e_source_collection_set_identity (e_source_get_extension (collection, E_SOURCE_EXTENSION_COLLECTION), address);
  e_source_set_parent (source, "google-collection");
  e_source_webdav_set_resource_path (e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND), path);
  e_source_selectable_set_selected (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR), visible);

  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error,
                             "source", source,
                             "parent-source", collection,
                             NULL);
  g_assert_no_error (error);
  return calendar;
}

static GcalEvent *
make_event (GcalCalendar *calendar,
            const gchar  *uid,
            const gchar  *dtstart,
            const gchar  *dtend,
            const gchar  *summary,
            const gchar  *extra)
{
  g_autofree gchar *ics = g_strdup_printf (
    "BEGIN:VEVENT\nUID:%s\nDTSTAMP:20261201T000000Z\n"
    "DTSTART:%s\nDTEND:%s\nSUMMARY:%s\n%sEND:VEVENT\n",
    uid, dtstart, dtend, summary, extra);
  g_autoptr (ECalComponent) comp = e_cal_component_new_from_string (ics);
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  g_assert_nonnull (comp);
  event = gcal_event_new (calendar, comp, &error);
  g_assert_no_error (error);
  return event;
}

static void
inbox_filters_unanswered_and_sorts (void)
{
  g_autoptr (GDateTime) now = g_date_time_new_utc (2026, 12, 10, 12, 0, 0);
  g_autoptr (GcalCalendar) cal = make_google_calendar ("work", "me@work.example", TRUE);
  g_autoptr (GcalCalendar) hidden_cal = make_google_calendar ("hidden", "me@work.example", FALSE);
  g_autoptr (GListStore) store = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalInvitationInbox) inbox = NULL;

  /* Should appear (later one inserted first to verify chronological sorting). */
  g_autoptr (GcalEvent) later = make_event (cal, "later@example", "20270215T140000Z", "20270215T150000Z",
    "Future Sync",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) sooner = make_event (cal, "sooner@example", "20261211T100000Z", "20261211T110000Z",
    "Tomorrow Review",
    "ORGANIZER:mailto:alice@work.example\n"
    "ATTENDEE:mailto:me@work.example\n");

  /* Should NOT appear. */
  g_autoptr (GcalEvent) accepted_rsvp = make_event (cal, "acc@example", "20261212T100000Z", "20261212T110000Z",
    "Already Accepted",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) tentative = make_event (cal, "tent@example", "20261212T120000Z", "20261212T130000Z",
    "Maybe Event",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=TENTATIVE;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) declined = make_event (cal, "dec@example", "20261212T140000Z", "20261212T150000Z",
    "Declined Event",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=DECLINED;RSVP=TRUE:mailto:me@work.example\n");
  g_autoptr (GcalEvent) cancelled = make_event (cal, "can@example", "20261212T160000Z", "20261212T170000Z",
    "Cancelled Event",
    "STATUS:CANCELLED\nORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");
  g_autoptr (GcalEvent) past = make_event (cal, "past@example", "20261208T100000Z", "20261208T110000Z",
    "Past Invite",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");
  g_autoptr (GcalEvent) hidden_ev = make_event (hidden_cal, "hid@example", "20261213T100000Z", "20261213T110000Z",
    "Hidden Calendar Invite",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");

  g_list_store_append (store, later);
  g_list_store_append (store, accepted_rsvp);
  g_list_store_append (store, tentative);
  g_list_store_append (store, declined);
  g_list_store_append (store, cancelled);
  g_list_store_append (store, past);
  g_list_store_append (store, hidden_ev);
  g_list_store_append (store, sooner);

  inbox = gcal_invitation_inbox_new_for_model (G_LIST_MODEL (store), timeline, now);
  g_assert_cmpuint (gcal_invitation_inbox_get_pending_count (inbox), ==, 2);
  g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (inbox)), ==, 2);

  g_autoptr (GcalEvent) first = g_list_model_get_item (G_LIST_MODEL (inbox), 0);
  g_autoptr (GcalEvent) second = g_list_model_get_item (G_LIST_MODEL (inbox), 1);
  g_assert_cmpstr (gcal_event_get_summary (first), ==, "Tomorrow Review");
  g_assert_cmpstr (gcal_event_get_summary (second), ==, "Future Sync");
}

static void
inbox_deduplicates_recurring_series (void)
{
  g_autoptr (GDateTime) now = g_date_time_new_utc (2026, 12, 10, 12, 0, 0);
  g_autoptr (GcalCalendar) cal = make_google_calendar ("work", "me@work.example", TRUE);
  g_autoptr (GListStore) store = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalInvitationInbox) inbox = NULL;

  /* 3 weekly instances of the same unanswered series -> should collapse to 1 earliest item. */
  g_autoptr (GcalEvent) wk2 = make_event (cal, "weekly@example", "20261218T150000Z", "20261218T160000Z",
    "Weekly Standup",
    "RECURRENCE-ID:20261218T150000Z\n"
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");
  g_autoptr (GcalEvent) wk1 = make_event (cal, "weekly@example", "20261211T150000Z", "20261211T160000Z",
    "Weekly Standup",
    "RECURRENCE-ID:20261211T150000Z\n"
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");
  g_autoptr (GcalEvent) wk3 = make_event (cal, "weekly@example", "20261225T150000Z", "20261225T160000Z",
    "Weekly Standup",
    "RECURRENCE-ID:20261225T150000Z\n"
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");

  g_list_store_append (store, wk2);
  g_list_store_append (store, wk1);
  g_list_store_append (store, wk3);

  inbox = gcal_invitation_inbox_new_for_model (G_LIST_MODEL (store), timeline, now);
  g_assert_cmpuint (gcal_invitation_inbox_get_pending_count (inbox), ==, 1);

  g_autoptr (GcalEvent) shown = g_list_model_get_item (G_LIST_MODEL (inbox), 0);
  g_assert_cmpstr (gcal_event_get_uid (shown), ==, gcal_event_get_uid (wk1));
}

static void
inbox_updates_optimistically_on_reply (void)
{
  g_autoptr (GDateTime) now = g_date_time_new_utc (2026, 12, 10, 12, 0, 0);
  g_autoptr (GcalCalendar) cal = make_google_calendar ("work", "me@work.example", TRUE);
  g_autoptr (GListStore) store = g_list_store_new (GCAL_TYPE_EVENT);
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalInvitationInbox) inbox = NULL;
  g_autoptr (GcalEvent) invite = make_event (cal, "opt@example", "20261211T100000Z", "20261211T110000Z",
    "1:1",
    "ORGANIZER:mailto:boss@work.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:me@work.example\n");

  g_list_store_append (store, invite);
  inbox = gcal_invitation_inbox_new_for_model (G_LIST_MODEL (store), timeline, now);
  g_assert_cmpuint (gcal_invitation_inbox_get_pending_count (inbox), ==, 1);

  /* Optimistic reply removes it immediately. */
  gcal_timeline_set_pending_reply (timeline, gcal_event_get_uid (invite), GCAL_EVENT_ATTENDEE_PART_ACCEPTED);
  g_assert_cmpuint (gcal_invitation_inbox_get_pending_count (inbox), ==, 0);

  /* Rollback on write failure restores it immediately. */
  gcal_timeline_remove_pending_reply (timeline, gcal_event_get_uid (invite));
  g_assert_cmpuint (gcal_invitation_inbox_get_pending_count (inbox), ==, 1);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/invitation-inbox/filters-unanswered-and-sorts", inbox_filters_unanswered_and_sorts);
  g_test_add_func ("/invitation-inbox/deduplicates-recurring-series", inbox_deduplicates_recurring_series);
  g_test_add_func ("/invitation-inbox/updates-optimistically-on-reply", inbox_updates_optimistically_on_reply);
  return g_test_run ();
}
