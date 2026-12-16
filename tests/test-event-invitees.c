/* test-event-invitees.c
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include "libecal/libecal.h"
#include <libedataserver/libedataserver.h>

#include "gcal-event-invitees.h"
#include "gcal-stub-calendar.h"
#include "gcal-utils.h"

#define HEAD "BEGIN:VEVENT\nUID:inv@example\nDTSTAMP:20261101T000000Z\nDTSTART:20261120T100000Z\nDTEND:20261120T110000Z\nSUMMARY:Sync\n"
#define TAIL "END:VEVENT\n"

static GcalEvent *
make_event (const gchar *body)
{
  g_autoptr (ECalComponent) component = NULL;
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autofree gchar *ics = g_strconcat (HEAD, body, TAIL, NULL);
  g_autoptr (GError) error = NULL;
  GcalEvent *event;

  component = e_cal_component_new_from_string (ics);
  g_assert_nonnull (component);
  calendar = gcal_stub_calendar_new (NULL, &error);
  g_assert_no_error (error);
  event = gcal_event_new (calendar, component, &error);
  g_assert_no_error (error);
  return event;
}

static void
order_and_dedupe (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER;CN=Olive Organizer:mailto:Olive@Org.example\n"
    "ATTENDEE;CN=Al;PARTSTAT=NEEDS-ACTION:mailto:al@a.example\n"
    "ATTENDEE;CN=Olive Organizer;PARTSTAT=ACCEPTED:mailto:olive@org.example\n"
    "ATTENDEE;CN=Bo;PARTSTAT=DECLINED:mailto:bo@b.example\n");
  g_autoptr (GPtrArray) list = gcal_event_dup_invitees (event, NULL);
  GcalInvitee *first;

  g_assert_cmpuint (list->len, ==, 3);
  first = g_ptr_array_index (list, 0);
  g_assert_true (first->is_organizer);
  g_assert_cmpint (first->status, ==, GCAL_EVENT_ATTENDEE_PART_ACCEPTED);
  g_assert_cmpstr (first->address, ==, "olive@org.example");
  g_assert_cmpstr (((GcalInvitee *) g_ptr_array_index (list, 1))->name, ==, "Al");
  g_assert_cmpstr (((GcalInvitee *) g_ptr_array_index (list, 2))->name, ==, "Bo");
}

static void
organizer_without_entry (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ORGANIZER;CN=Olive:mailto:olive@org.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:al@a.example\n");
  g_autoptr (GPtrArray) list = gcal_event_dup_invitees (event, NULL);
  g_autofree gchar *heading = gcal_invitees_dup_heading (list);
  GcalInvitee *first;

  g_assert_cmpuint (list->len, ==, 2);
  first = g_ptr_array_index (list, 0);
  g_assert_true (first->is_organizer);
  g_assert_cmpint (first->status, ==, GCAL_EVENT_ATTENDEE_PART_NONE);
  g_assert_cmpuint (gcal_invitees_count_people (list), ==, 1);
  g_assert_cmpstr (heading, ==, "Invitees · 1 yes");
}

static void
heading (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:a@x.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:b@x.example\n"
    "ATTENDEE;PARTSTAT=TENTATIVE:mailto:c@x.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:d@x.example\n");
  g_autoptr (GcalEvent) event2 = make_event (
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:a@x.example\n"
    "ATTENDEE;PARTSTAT=ACCEPTED:mailto:b@x.example\n"
    "ATTENDEE;PARTSTAT=TENTATIVE:mailto:c@x.example\n"
    "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:d@x.example\n"
    "ATTENDEE;PARTSTAT=DECLINED:mailto:e@x.example\n");
  g_autoptr (GPtrArray) l1 = gcal_event_dup_invitees (event, NULL);
  g_autoptr (GPtrArray) l2 = gcal_event_dup_invitees (event2, NULL);
  g_autofree gchar *h1 = gcal_invitees_dup_heading (l1);
  g_autofree gchar *h2 = gcal_invitees_dup_heading (l2);

  g_assert_cmpstr (h1, ==, "Invitees · 2 yes, 1 maybe, 1 no reply");
  g_assert_cmpstr (h2, ==, "Invitees · 2 yes, 1 maybe, 1 no, 1 no reply");
}

static void
address_fallback_and_case (void)
{
  const gchar *mine[] = { "me@work.example", NULL };
  g_autoptr (GcalEvent) event = make_event ("ATTENDEE:MAILTO:Me@Work.Example\n");
  g_autoptr (GPtrArray) list = gcal_event_dup_invitees (event, mine);
  GcalInvitee *row;

  g_assert_cmpuint (list->len, ==, 1);
  row = g_ptr_array_index (list, 0);
  g_assert_cmpstr (row->name, ==, "me@work.example");
  g_assert_true (row->is_you);
}

static void
rooms_last_not_counted (void)
{
  g_autoptr (GcalEvent) event = make_event (
    "ATTENDEE;CUTYPE=ROOM;CN=Room 1;PARTSTAT=ACCEPTED:mailto:room@x.example\n"
    "ATTENDEE;CN=Al;PARTSTAT=ACCEPTED:mailto:al@x.example\n");
  g_autoptr (GPtrArray) list = gcal_event_dup_invitees (event, NULL);
  GcalInvitee *last;

  g_assert_cmpuint (list->len, ==, 2);
  last = g_ptr_array_index (list, 1);
  g_assert_false (last->is_person);
  g_assert_cmpstr (last->name, ==, "Room 1");
  g_assert_cmpuint (gcal_invitees_count_people (list), ==, 1);
}

static void
no_addresses (void)
{
  const gchar *none[] = { NULL };
  g_autoptr (GcalEvent) event = make_event ("ATTENDEE:mailto:me@work.example\n");
  g_autoptr (GPtrArray) list = gcal_event_dup_invitees (event, none);

  g_assert_false (((GcalInvitee *) g_ptr_array_index (list, 0))->is_you);
}

static guint reminder_lookups;

char *__real_gcal_reminder_dup_account_email (ECalClient *client);
char *
__wrap_gcal_reminder_dup_account_email (ECalClient *client)
{
  reminder_lookups++;
  return __real_gcal_reminder_dup_account_email (client);
}

static GcalCalendar *
calendar_with_identity (const char *address)
{
  g_autoptr (ESource) source = e_source_new_with_uid ("identity", NULL, NULL);
  if (address)
    e_source_mail_identity_set_address (e_source_get_extension (source, E_SOURCE_EXTENSION_MAIL_IDENTITY), address);
  return g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL, "source", source, NULL);
}

static void
my_addresses_prefer_the_source_identity (void)
{
  g_autoptr (GcalCalendar) calendar = calendar_with_identity ("me@example.org");
  g_auto (GStrv) addresses = NULL;

  reminder_lookups = 0;
  addresses = gcal_calendar_dup_my_addresses (calendar);
  g_assert_nonnull (addresses);
  g_assert_cmpstr (addresses[0], ==, "me@example.org");
  g_assert_null (addresses[1]);
  /* The source already answers this; do not block on the calendar backend. */
  g_assert_cmpuint (reminder_lookups, ==, 0);
}

static void
my_addresses_fall_back_to_the_backend (void)
{
  g_autoptr (GcalCalendar) calendar = calendar_with_identity (NULL);
  g_auto (GStrv) addresses = NULL;

  reminder_lookups = 0;
  addresses = gcal_calendar_dup_my_addresses (calendar);
  g_assert_nonnull (addresses);
  g_assert_null (addresses[0]);
  g_assert_cmpuint (reminder_lookups, ==, 1);
}

static void
my_addresses_check_parent_source (void)
{
  g_autoptr (ESource) parent = e_source_new_with_uid ("parent-collection", NULL, NULL);
  g_autoptr (ESource) source = e_source_new_with_uid ("child-calendar", NULL, NULL);
  g_autoptr (GcalCalendar) calendar = NULL;
  g_auto (GStrv) addresses = NULL;

  e_source_collection_set_identity (e_source_get_extension (parent, E_SOURCE_EXTENSION_COLLECTION), "owner@example.org");
  e_source_set_parent (source, "parent-collection");
  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL,
                             "source", source,
                             "parent-source", parent,
                             NULL);

  reminder_lookups = 0;
  addresses = gcal_calendar_dup_my_addresses (calendar);
  g_assert_nonnull (addresses);
  g_assert_cmpstr (addresses[0], ==, "owner@example.org");
  g_assert_null (addresses[1]);
  g_assert_cmpuint (reminder_lookups, ==, 0);
}

static void
my_addresses_include_webdav_email (void)
{
  g_autoptr (ESource) parent = e_source_new_with_uid ("parent-collection", NULL, NULL);
  g_autoptr (ESource) source = e_source_new_with_uid ("child-calendar", NULL, NULL);
  g_autoptr (GcalCalendar) calendar = NULL;
  g_auto (GStrv) addresses = NULL;

  e_source_collection_set_identity (e_source_get_extension (parent, E_SOURCE_EXTENSION_COLLECTION), "primary@example.org");
  e_source_webdav_set_email_address (e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND), "alias@example.org");
  e_source_set_parent (source, "parent-collection");
  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, NULL,
                             "source", source,
                             "parent-source", parent,
                             NULL);

  reminder_lookups = 0;
  addresses = gcal_calendar_dup_my_addresses (calendar);
  g_assert_nonnull (addresses);
  g_assert_true (gcal_address_is_mine ("mailto:primary@example.org", (const gchar * const *) addresses));
  g_assert_true (gcal_address_is_mine ("mailto:alias@example.org", (const gchar * const *) addresses));
  g_assert_cmpuint (reminder_lookups, ==, 0);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/invitees/order-and-dedupe", order_and_dedupe);
  g_test_add_func ("/invitees/organizer-without-entry", organizer_without_entry);
  g_test_add_func ("/invitees/heading", heading);
  g_test_add_func ("/invitees/address-fallback-and-case", address_fallback_and_case);
  g_test_add_func ("/invitees/rooms-last-not-counted", rooms_last_not_counted);
  g_test_add_func ("/invitees/no-addresses", no_addresses);
  g_test_add_func ("/invitees/my-addresses-prefer-source", my_addresses_prefer_the_source_identity);
  g_test_add_func ("/invitees/my-addresses-backend-fallback", my_addresses_fall_back_to_the_backend);
  g_test_add_func ("/invitees/my-addresses-check-parent-source", my_addresses_check_parent_source);
  g_test_add_func ("/invitees/my-addresses-include-webdav-email", my_addresses_include_webdav_email);
  return g_test_run ();
}
