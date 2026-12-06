/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-conference-event.h"
#include "gcal-stub-calendar.h"
#include "gcal-utils.h"
#include "config.h"
#include <libical/ical.h>

static GcalEvent *
event_new (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:conference-test\r\nDTSTAMP:20261105T000000Z\r\n"
    "DTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\n"
    "SUMMARY:Conference test\r\nLOCATION:Room 4\r\nEND:VEVENT\r\n");

  return gcal_event_new (calendar, component, NULL);
}

static GcalConferenceResource *
resource_new (const char *uri)
{
  return gcal_conference_resource_new ("zoom", "887a2fba-60a5-4f88-91ce-c1a113f2732b",
                                       "host-work", "zoom.us", "12345678901", uri, NULL);
}

static void
public_details_preserve_notes_and_location (void)
{
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) resource = resource_new ("https://work.zoom.us/j/12345678901?pwd=a%2Bb");
  g_autoptr (GError) error = NULL;
  g_autofree char *uri = NULL;
  g_autofree char *serialized = NULL;
  g_autoptr (ECalComponent) round_trip = NULL;
  g_autoptr (GcalEvent) reread = NULL;
  gcal_event_set_description (event, "Bring the deck — résumé\nKeep these notes.");

  g_assert_true (gcal_conference_event_apply (event, resource, &error));
  g_assert_no_error (error);
  g_assert_null (strstr (gcal_event_get_description (event), "[Calendar video conference]"));
  g_assert_nonnull (strstr (gcal_event_get_description (event), "Join Zoom meeting\n"));
  g_assert_cmpstr (gcal_event_get_location (event), ==, "Room 4");
  g_assert_nonnull (strstr (gcal_event_get_description (event), "Bring the deck — résumé\nKeep these notes."));
  uri = gcal_conference_event_dup_join_uri (event);
  g_assert_cmpstr (uri, ==, "https://work.zoom.us/j/12345678901?pwd=a%2Bb");
  serialized = e_cal_component_get_as_string (gcal_event_get_component (event));
  g_assert_null (strstr (serialized, "host-work"));
  g_assert_null (strstr (serialized, "887a2fba"));
  round_trip = e_cal_component_new_from_string (serialized);
  reread = gcal_event_new (gcal_event_get_calendar (event), round_trip, &error);
  g_assert_no_error (error);
  g_clear_pointer (&uri, g_free);
  uri = gcal_conference_event_dup_join_uri (reread);
  g_assert_cmpstr (uri, ==, "https://work.zoom.us/j/12345678901?pwd=a%2Bb");

  g_assert_true (gcal_conference_event_remove (event, resource, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (gcal_event_get_description (event), ==, "Bring the deck — résumé\nKeep these notes.");
  g_assert_cmpstr (gcal_event_get_location (event), ==, "Room 4");
}

static void
changed_generated_notes_are_not_overwritten (void)
{
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) resource = resource_new ("https://zoom.us/j/12345678901");
  g_autoptr (GError) error = NULL;
  g_autofree char *changed = NULL;
  const char *description;

  g_assert_true (gcal_conference_event_apply (event, resource, NULL));
  description = gcal_event_get_description (event);
  changed = g_strdup_printf ("%.*sMy edits\n%s", 1, description, description + 1);
  gcal_event_set_description (event, changed);
  g_assert_false (gcal_conference_event_remove (event, resource, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpstr (gcal_event_get_description (event), ==, changed);
}

static void
reject_unsafe_join_links (void)
{
  const char *uris[] = {
    "http://zoom.us/j/12345678901",
    "https://zoom.us.attacker.example/j/12345678901",
    "https://user:password@zoom.us/j/12345678901",
    "https://zoom.us:444/j/12345678901",
    "https://zoom.us/s/12345678901?zak=host-token",
    "https://zoom.us/j/12345678901?zak=host-token",
  };

  for (guint i = 0; i < G_N_ELEMENTS (uris); i++)
    {
      g_autoptr (GcalEvent) event = event_new ();
      g_autoptr (GcalConferenceResource) resource = resource_new (uris[i]);
      g_autoptr (GError) error = NULL;

      g_assert_false (gcal_conference_event_apply (event, resource, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      g_assert_cmpstr (gcal_event_get_description (event), ==, "");
    }
}

static void
external_replacement_preserves_user_notes (void)
{
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) replacement = resource_new ("https://zoom.us/j/99999999999");
  const char *old = "https://meet.google.com/abc-defg-hij";
  gcal_event_set_description (event, "Notes: https://meet.google.com/abc-defg-hij");
#ifdef HAVE_ICAL_CONFERENCE
  icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (event))));
  icalcomponent_add_property (native, icalproperty_new_conference (old));
#endif
  g_assert_true (gcal_conference_event_prepare_replacement (event, old, NULL));
  g_assert_true (gcal_conference_event_apply (event, replacement, NULL));
  g_assert_nonnull (strstr (gcal_event_get_description (event), "Notes: https://meet.google.com/abc-defg-hij"));
  g_assert_cmpstr (gcal_event_get_location (event), ==, "Room 4");
  g_autofree char *uri = gcal_conference_event_dup_join_uri (event);
#ifdef HAVE_ICAL_CONFERENCE
  g_assert_cmpstr (uri, ==, replacement->join_uri);
  icalproperty *property;
  while ((property = icalcomponent_get_first_property (native, ICAL_CONFERENCE_PROPERTY)))
    {
      icalcomponent_remove_property (native, property);
      icalproperty_free (property);
    }
#endif
  g_clear_pointer (&uri, g_free);
  uri = gcal_conference_event_dup_join_uri (event);
  g_assert_cmpstr (uri, ==, replacement->join_uri);
  g_clear_pointer (&uri, g_free);
  uri = gcal_conference_component_dup_join_uri (gcal_event_get_component (event));
  g_assert_cmpstr (uri, ==, replacement->join_uri);
  gcal_event_set_description (event, "[Calendar video conference]\nEdited content");
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_event_prepare_replacement (event, replacement->join_uri, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
}

static void
google_calendar_export_join (void)
{
  g_autoptr (GcalEvent) event = event_new ();
  ICalComponent *component = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  e_cal_util_component_set_x_property (component, "X-GOOGLE-CONFERENCE", "https://meet.google.com/abc-defg-hij");
  g_autofree char *uri = gcal_conference_event_dup_join_uri (event);
  g_assert_cmpstr (uri, ==, "https://meet.google.com/abc-defg-hij");
  e_cal_util_component_set_x_property (component, "X-GOOGLE-CONFERENCE", "https://untrusted.example.org/meeting");
  g_clear_pointer (&uri, g_free);
  uri = gcal_conference_event_dup_join_uri (event);
  g_assert_null (uri);
}
static void
legacy_owned_block_migrates_once (void)
{
  const char *uri = "https://zoom.us/j/12345678901?pwd=a%2Bb&omn=fixture";
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) resource = resource_new (uri);
  const char *notes = "Résumé & <planning>\nKeep foreign link https://meet.google.com/abc-defg-hij";
  g_autofree char *legacy = g_strdup_printf ("%s\n\n[Calendar video conference]\nZoom\n%s\n[/Calendar video conference]\n\nAfter notes", notes, uri);
  gcal_event_set_description (event, legacy);
  g_assert_true (gcal_conference_event_apply (event, resource, NULL));
  g_autofree char *expected = g_strdup_printf ("%s\n\nJoin Zoom meeting\n%s\n\nAfter notes", notes, uri);
  g_assert_cmpstr (gcal_event_get_description (event), ==, expected);
  g_assert_true (gcal_conference_event_apply (event, resource, NULL));
  g_assert_cmpstr (gcal_event_get_description (event), ==, expected);
  g_autofree char *display = NULL, *join = NULL;
  gcal_util_extract_meeting_url (expected, &display, &join);
  g_assert_cmpstr (join, ==, uri);
  g_assert_nonnull (strstr (display, notes));
  g_assert_null (strstr (display, "Join Zoom meeting"));
  g_assert_true (gcal_conference_event_remove (event, resource, NULL));
  g_autofree char *remaining = g_strconcat (notes, "\n\nAfter notes", NULL);
  g_assert_cmpstr (gcal_event_get_description (event), ==, remaining);
}
static void
managed_blocks_reject_ambiguity (gconstpointer data)
{
  const char *descriptions[] = {
    "Join Zoom meeting\nhttps://zoom.us/j/12345678901\n\nJoin Zoom meeting\nhttps://zoom.us/j/12345678901",
    "[Calendar video conference]\nZoom\nhttps://zoom.us/j/12345678901\n[/Calendar video conference]\n\nJoin Zoom meeting\nhttps://zoom.us/j/12345678901",
    "Join Zoom meeting edited\nhttps://zoom.us/j/12345678901",
    "Join Zoom meeting\nhttps://zoom.us/j/987654321",
    "[Calendar video conference]\nZoom\nhttps://zoom.us/j/12345678901\n[/Calendar video conference]\n[Calendar video conference] edited",
    "Join Zoom meeting\nhttps://zoom.us/j/12345678901 extra text"
  };
  const char *description = descriptions[GPOINTER_TO_UINT (data)];
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) resource = resource_new ("https://zoom.us/j/12345678901");
  gcal_event_set_description (event, description);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_event_apply (event, resource, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  g_assert_false (gcal_conference_event_remove (event, resource, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpstr (gcal_event_get_description (event), ==, description);
}
static void
legacy_remove_and_foreign_notes (void)
{
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) resource = resource_new ("https://zoom.us/j/12345678901");
  const char *notes = "User notes: https://zoom.us/j/12345678901\nForeign: https://zoom.us/j/44444444444";
  g_autofree char *legacy = g_strconcat (notes, "\r\n\r\n[Calendar video conference]\r\nZoom\r\nhttps://zoom.us/j/12345678901\r\n[/Calendar video conference]", NULL);
  gcal_event_set_description (event, legacy);
  g_assert_true (gcal_conference_event_remove (event, resource, NULL));
  g_assert_cmpstr (gcal_event_get_description (event), ==, notes);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_event_remove (event, resource, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpstr (gcal_event_get_description (event), ==, notes);
}

static void
legacy_replacement_preserves_other_links (void)
{
  g_autoptr (GcalEvent) event = event_new ();
  g_autoptr (GcalConferenceResource) replacement = resource_new ("https://zoom.us/j/99999999999?pwd=fixture&omn=public");
  const char *old = "https://zoom.us/j/12345678901";
  const char *notes = "User Zoom link https://zoom.us/j/44444444444 & notes";
  g_autofree char *legacy = g_strdup_printf ("%s\n\n[Calendar video conference]\nZoom\n%s\n[/Calendar video conference]", notes, old);
  gcal_event_set_description (event, legacy);
  g_assert_true (gcal_conference_event_prepare_replacement (event, old, NULL));
  g_assert_cmpstr (gcal_event_get_description (event), ==, notes);
  g_assert_true (gcal_conference_event_apply (event, replacement, NULL));
  g_assert_null (strstr (gcal_event_get_description (event), "[Calendar video conference]"));
  g_assert_nonnull (strstr (gcal_event_get_description (event), notes));
  g_assert_true (gcal_conference_event_remove (event, replacement, NULL));
  g_assert_cmpstr (gcal_event_get_description (event), ==, notes);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conferencing/event/public-details", public_details_preserve_notes_and_location);
  g_test_add_func ("/conferencing/event/edited-notes", changed_generated_notes_are_not_overwritten);
  g_test_add_func ("/conferencing/event/unsafe-links", reject_unsafe_join_links);
  g_test_add_func ("/conferencing/event/external-replacement", external_replacement_preserves_user_notes);
  g_test_add_func ("/conferencing/event/google-calendar-export-join", google_calendar_export_join);
  g_test_add_func ("/conferencing/event/legacy-migration", legacy_owned_block_migrates_once);
  g_test_add_func ("/conferencing/event/legacy-remove-foreign-notes", legacy_remove_and_foreign_notes);
  for (guint i = 0; i < 6; i++)
    {
      g_autofree char *path = g_strdup_printf ("/conferencing/event/ambiguous/%u", i);
      g_test_add_data_func (path, GUINT_TO_POINTER (i), managed_blocks_reject_ambiguity);
    }
  g_test_add_func ("/conferencing/event/legacy-replacement-notes", legacy_replacement_preserves_other_links);
  return g_test_run ();
}
