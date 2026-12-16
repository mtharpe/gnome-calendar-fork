/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-series-split.h"
#include "gcal-utils.h"
#include <libical/ical.h>
#include <glib/gstdio.h>
#ifdef HAVE_SERIES_TEST_CACHE
#include <libedata-cal/libedata-cal.h>
#endif

/* A calendar-supplied VTIMEZONE that libical does not know by name, with the
 * US Eastern rules. Exchange and some CalDAV servers send zones like this. */
static ICalTimezone *
custom_zone (void)
{
  static ICalTimezone *zone;
  if (!zone)
    {
      ICalComponent *vtimezone = i_cal_component_new_from_string (
        "BEGIN:VTIMEZONE\r\nTZID:Custom Eastern\r\n"
        "BEGIN:STANDARD\r\nDTSTART:19701101T020000\r\nRRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU\r\n"
        "TZOFFSETFROM:-0400\r\nTZOFFSETTO:-0500\r\nEND:STANDARD\r\n"
        "BEGIN:DAYLIGHT\r\nDTSTART:19700308T020000\r\nRRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\r\n"
        "TZOFFSETFROM:-0500\r\nTZOFFSETTO:-0400\r\nEND:DAYLIGHT\r\nEND:VTIMEZONE\r\n");
      zone = i_cal_timezone_new ();
      g_assert_true (i_cal_timezone_set_component (zone, vtimezone));
      g_object_unref (vtimezone);
    }
  return zone;
}

static ICalTimezone *
zone (const char *id, gpointer data, GCancellable *cancel, GError **error)
{
  if (g_strcmp0 (id, "UTC") == 0) return i_cal_timezone_get_utc_timezone ();
  if (g_strcmp0 (id, "Custom Eastern") == 0) return custom_zone ();
  ICalTimezone *result = i_cal_timezone_get_builtin_timezone (id);
  return result ? result : i_cal_timezone_get_builtin_timezone_from_tzid (id);
}

static ECalComponent *
component (const char *start, const char *end, const char *extra)
{
  g_autofree char *text = g_strdup_printf ("BEGIN:VEVENT\r\nUID:source@example.org\r\nDTSTART%s\r\nDTEND%s\r\nSUMMARY:Series\r\nDESCRIPTION:Notes https://zoom.us/j/123456789\r\n%sEND:VEVENT\r\n", start, end, extra ? extra : "");
  return e_cal_component_new_from_string (text);
}

static void
keeps_recurrence (void)
{
  g_autoptr (ECalComponent) series = component (":20261030T130000Z", ":20261030T140000Z",
    "RRULE:FREQ=DAILY;COUNT=6\r\nEXDATE;TZID=America/New_York:20261031T090000\r\n");
  g_autoptr (ECalComponent) edit = component (":20261030T130000Z", ":20261030T140000Z",
    "RRULE:COUNT=6;FREQ=DAILY\r\nEXDATE:20261031T130000Z\r\n");
  g_autoptr (ECalComponent) changed_date = component (":20261030T130000Z", ":20261030T140000Z",
    "RRULE:FREQ=DAILY;COUNT=6\r\nEXDATE:20261031T140000Z\r\n");
  g_autoptr (ECalComponent) changed_count = component (":20261030T130000Z", ":20261030T140000Z",
    "RRULE:FREQ=DAILY;COUNT=7\r\nEXDATE:20261031T130000Z\r\n");
  g_autoptr (ECalComponent) unreadable = component (":20261030T130000Z", ":20261030T140000Z",
    "RRULE:FREQ=DAILY;COUNT=6\r\nEXDATE;TZID=Unknown/Zone:20261031T090000\r\n");

  g_assert_true (gcal_conference_series_split_keeps_recurrence (series, edit, zone, NULL));
  g_assert_false (gcal_conference_series_split_keeps_recurrence (series, changed_date, zone, NULL));
  g_assert_false (gcal_conference_series_split_keeps_recurrence (series, changed_count, zone, NULL));
  g_assert_false (gcal_conference_series_split_keeps_recurrence (unreadable, unreadable, zone, NULL));
}

static void
meetings_digest (void)
{
  g_autoptr (ECalComponent) series = component (":20261030T130000Z", ":20261030T140000Z",
    "RRULE:FREQ=DAILY;COUNT=2\r\n");
  g_autoptr (ICalTime) from = i_cal_time_new_from_string ("20261030T130000Z");
  g_autofree char *digest = gcal_conference_series_split_meetings_digest (series, from, zone, NULL);
  g_autofree char *again = gcal_conference_series_split_meetings_digest (series, from, zone, NULL);
  g_autofree char *hash = g_compute_checksum_for_string (G_CHECKSUM_SHA256,
    "20261030T130000Z 20261031T130000Z", -1);
  g_autofree char *expected = g_strconcat ("sha256:", hash, NULL);

  g_assert_cmpstr (digest, ==, expected);
  g_assert_cmpstr (again, ==, digest);
}

static ECalComponent *
selected (ECalComponent *master, const char *rid, const char *start, const char *end)
{
  ECalComponent *result = e_cal_component_new_from_icalcomponent (i_cal_component_clone (e_cal_component_get_icalcomponent (master)));
  ECalComponentDateTime *original = e_cal_component_get_dtstart (master);
  const char *tzid = e_cal_component_datetime_get_tzid (original);
  ICalTimezone *timezone = tzid ? zone (tzid, NULL, NULL, NULL) : NULL;
  ICalTime *a = i_cal_time_new_from_string (start), *b = i_cal_time_new_from_string (end);
  if (timezone && !i_cal_time_is_utc (a) && !i_cal_time_is_date (a)) i_cal_time_set_timezone (a, timezone);
  if (timezone && !i_cal_time_is_utc (b) && !i_cal_time_is_date (b)) i_cal_time_set_timezone (b, timezone);
  ECalComponentDateTime *date = e_cal_component_datetime_new (a, i_cal_time_get_tzid (a));
  e_cal_component_set_dtstart (result, date); e_cal_component_datetime_free (date);
  date = e_cal_component_datetime_new (b, i_cal_time_get_tzid (b));
  e_cal_component_set_dtend (result, date); e_cal_component_datetime_free (date);
  g_object_unref (a); g_object_unref (b); e_cal_component_datetime_free (original);
  i_cal_component_take_property (e_cal_component_get_icalcomponent (result), i_cal_property_new_from_string (rid));
  return result;
}

static ECalComponent *
copy_event (ECalComponent *event)
{
  return e_cal_component_new_from_icalcomponent (i_cal_component_clone (e_cal_component_get_icalcomponent (event)));
}

static void
replace_time (ECalComponent *event, ICalPropertyKind kind, const char *line)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (event);
  ICalProperty *property;
  while ((property = i_cal_component_get_first_property (ical, kind)))
    { i_cal_component_remove_property (ical, property); g_object_unref (property); }
  i_cal_component_take_property (ical, i_cal_property_new_from_string (line));
}

static char *
canonical (ICalTime *time)
{
  ICalTime *utc = i_cal_time_is_date (time) ? i_cal_time_clone (time) : i_cal_time_convert_to_zone (time, i_cal_timezone_get_utc_timezone ());
  char *text = i_cal_time_as_ical_string (utc);
  g_object_unref (utc); return text;
}

/* Override identities and starts carry only a TZID; attach the zone the
 * calendar would resolve before comparing them as absolute times. */
static char *
canonical_datetime (ECalComponentDateTime *date)
{
  ICalTime *time = i_cal_time_clone (e_cal_component_datetime_get_value (date));
  const char *tzid = e_cal_component_datetime_get_tzid (date);
  ICalTimezone *timezone = tzid && !i_cal_time_is_date (time) && !i_cal_time_is_utc (time) ? zone (tzid, NULL, NULL, NULL) : NULL;
  if (timezone) i_cal_time_set_timezone (time, timezone);
  char *text = canonical (time);
  g_object_unref (time);
  return text;
}

static gboolean
collect (ICalComponent *event, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  g_hash_table_add (data, canonical (start)); return TRUE;
}

static GHashTable *
expand (GPtrArray *set)
{
  GHashTable *result = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  ICalTime *from = i_cal_time_new_from_string ("20260101T000000Z"), *to = i_cal_time_new_from_string ("20280101T000000Z");
  for (guint i = 0; i < set->len; i++)
    {
      ECalComponent *event = g_ptr_array_index (set, i);
      if (!e_cal_component_is_instance (event))
        g_assert_true (e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (event), from, to, collect, result, zone, NULL, i_cal_timezone_get_utc_timezone (), NULL, NULL));
    }
  for (guint i = 0; i < set->len; i++)
    {
      ECalComponent *event = g_ptr_array_index (set, i);
      if (e_cal_component_is_instance (event))
        {
          ECalComponentRange *range = e_cal_component_get_recurid (event);
          g_autofree char *key = canonical_datetime (e_cal_component_range_get_datetime (range));
          g_hash_table_remove (result, key);
          if (e_cal_component_get_status (event) != I_CAL_STATUS_CANCELLED)
            {
              ECalComponentDateTime *start = e_cal_component_get_dtstart (event);
              g_hash_table_add (result, canonical_datetime (start));
              e_cal_component_datetime_free (start);
            }
          e_cal_component_range_free (range);
        }
    }
  g_object_unref (from); g_object_unref (to); return result;
}

static void
assert_union (GcalConferenceSeriesSplit *plan)
{
  g_autoptr (GHashTable) before = expand (plan->source_before), past = expand (plan->past), future = expand (plan->future);
  GHashTableIter iter; gpointer key;
  g_hash_table_iter_init (&iter, future);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    { g_assert_false (g_hash_table_contains (past, key)); g_hash_table_add (past, g_strdup (key)); }
  g_assert_cmpuint (g_hash_table_size (before), ==, g_hash_table_size (past));
  g_hash_table_iter_init (&iter, before);
  while (g_hash_table_iter_next (&iter, &key, NULL)) g_assert_true (g_hash_table_contains (past, key));
}

static void
unchanged_partition (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *rule = mode == 1 ? "RRULE:FREQ=DAILY;UNTIL=20261109T150000Z\r\n" : "RRULE:FREQ=DAILY;COUNT=5\r\n";
  g_autofree char *extra = g_strconcat (rule, mode == 2 ? "RDATE:20261104T150000Z\r\nRDATE:20261111T150000Z\r\nEXDATE:20261106T150000Z\r\nEXDATE:20261108T150000Z\r\n" : "", NULL);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", extra);
  const char *rid = mode == 3 ? "RECURRENCE-ID:20261105T150000Z" : "RECURRENCE-ID:20261107T150000Z";
  g_autoptr (ECalComponent) before = selected (master, rid, mode == 3 ? "20261105T150000Z" : "20261107T150000Z", mode == 3 ? "20261105T160000Z" : "20261107T160000Z");
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, before, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpint (plan->whole_series, ==, mode == 3);
  g_assert_cmpuint (plan->past->len, ==, mode == 3 ? 0 : 1);
  g_assert_cmpstr (plan->source_uid, ==, "source@example.org");
  for (guint i = 0; i < plan->future->len; i++) g_assert_cmpstr (e_cal_component_get_uid (g_ptr_array_index (plan->future, i)), ==, "future@example.org");
  assert_union (plan);
  if (mode == 0)
    {
      g_autofree char *a = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->past, 0)));
      g_autofree char *b = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 0)));
      g_assert_nonnull (strstr (a, "COUNT=2")); g_assert_nonnull (strstr (b, "COUNT=3"));
    }
}

static void
detached_partition (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) past = component (":20261110T190000Z", ":20261110T200000Z", "RECURRENCE-ID:20261106T150000Z\r\nATTENDEE;CN=Past;PARTSTAT=ACCEPTED:mailto:past@example.org\r\n");
  g_autoptr (ECalComponent) moved = component (":20261112T180000Z", ":20261112T190000Z", "RECURRENCE-ID:20261108T150000Z\r\nATTENDEE;CN=Future;PARTSTAT=TENTATIVE:mailto:future@example.org\r\n");
  g_autoptr (ECalComponent) cancelled = component (":20261109T150000Z", ":20261109T160000Z", "RECURRENCE-ID:20261109T150000Z\r\nSTATUS:CANCELLED\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  GSList *source = NULL;
  source = g_slist_append (source, master); source = g_slist_append (source, past);
  source = g_slist_append (source, moved); source = g_slist_append (source, cancelled);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, before, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpuint (plan->past->len, ==, 2); g_assert_cmpuint (plan->future->len, ==, 3);
  assert_union (plan);
  g_assert_cmpstr (g_hash_table_lookup (plan->future_rid_map, "20261108T150000Z"), ==, "20261108T150000Z");
  g_assert_cmpstr (g_hash_table_lookup (plan->future_rid_map, "20261109T150000Z"), ==, "20261109T150000Z");
  g_autofree char *text = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 1)));
  g_assert_nonnull (strstr (text, "CN=Future;PARTSTAT=TENTATIVE"));
  g_assert_cmpint (e_cal_component_get_status (g_ptr_array_index (plan->future, 2)), ==, I_CAL_STATUS_CANCELLED);
}

static void
reject_stale_and_unsupported (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", mode == 1 ? "RRULE:FREQ=DAILY;COUNT=5\r\nEXRULE:FREQ=WEEKLY;BYDAY=SU\r\n" : "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) exception = component (":20261108T150000Z", ":20261108T160000Z", "RECURRENCE-ID;RANGE=THISANDFUTURE:20261108T150000Z\r\n");
  GSList *source = g_slist_append (NULL, master);
  if (mode == 2) source = g_slist_append (source, exception);
  if (mode == 0) i_cal_component_set_summary (e_cal_component_get_icalcomponent (master), "Concurrent revision");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, before, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source);
  g_assert_null (plan); g_assert_nonnull (error);
}

static void
moved_selected_uses_chosen_anchor (gconstpointer data)
{
  gboolean change_title = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) exception = component (":20261107T170000Z", ":20261107T190000Z", "RECURRENCE-ID:20261107T150000Z\r\n");
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (exception), "Selected override");
  g_autoptr (ECalComponent) other = component (":20261108T160000Z", ":20261108T170000Z", "RECURRENCE-ID:20261108T150000Z\r\n");
  g_autoptr (ECalComponent) desired = copy_event (exception);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART:20261107T180000Z");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND:20261107T200000Z");
  if (change_title) i_cal_component_set_summary (e_cal_component_get_icalcomponent (desired), "Explicit future title");
  GSList *source = NULL; source = g_slist_append (source, master); source = g_slist_append (source, exception); source = g_slist_append (source, other);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, exception, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source); g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpuint (plan->future->len, ==, 3);
  ECalComponent *future_master = g_ptr_array_index (plan->future, 0);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (future_master)), ==, change_title ? "Explicit future title" : "Series");
  g_assert_cmpstr (g_hash_table_lookup (plan->future_rid_map, "20261107T150000Z"), ==, "20261107T180000Z");
  g_assert_cmpstr (g_hash_table_lookup (plan->future_rid_map, "20261108T150000Z"), ==, "20261108T180000Z");
  ICalTime *a = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (future_master));
  g_assert_cmpint (i_cal_time_get_hour (a), ==, 18); g_object_unref (a);
  a = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 1)));
  g_assert_cmpint (i_cal_time_get_hour (a), ==, 18); g_object_unref (a);
  a = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 2)));
  g_assert_cmpint (i_cal_time_get_hour (a), ==, 19); g_object_unref (a);
}

static void
changed_future_cadence (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *rule = mode == 0 ? "RRULE:FREQ=WEEKLY;INTERVAL=2;COUNT=4;BYDAY=SU;WKST=MO\r\n" :
                     mode == 1 ? "RRULE:FREQ=DAILY;COUNT=5\r\nEXDATE;VALUE=DATE:20261104\r\n" :
                     mode == 2 ? "RRULE:FREQ=MONTHLY;COUNT=4\r\n" :
                     mode == 3 ? "RRULE:FREQ=YEARLY;COUNT=4\r\n" :
                     mode == 4 ? "RRULE:FREQ=DAILY;COUNT=8;BYDAY=MO,TU,WE,TH,FR\r\n" :
                                 "RRULE:FREQ=WEEKLY;COUNT=8;BYDAY=MO,TU,WE,TH,FR\r\n";
  const char *a = mode == 0 ? ";TZID=America/New_York:20261025T090000" : mode == 1 ? ";VALUE=DATE:20261101" : mode == 2 ? ":20260930T150000Z" : mode == 3 ? ":20251105T150000Z" : ":20261102T150000Z";
  const char *b = mode == 0 ? ";TZID=America/New_York:20261025T100000" : mode == 1 ? ";VALUE=DATE:20261103" : mode == 2 ? ":20260930T160000Z" : mode == 3 ? ":20251105T160000Z" : ":20261102T160000Z";
  g_autoptr (ECalComponent) master = component (a, b, rule);
  const char *rid = mode == 0 ? "RECURRENCE-ID:20261108T140000Z" : mode == 1 ? "RECURRENCE-ID;VALUE=DATE:20261103" : mode == 2 ? "RECURRENCE-ID:20261030T150000Z" : mode == 3 ? "RECURRENCE-ID:20261105T150000Z" : "RECURRENCE-ID:20261104T150000Z";
  g_autoptr (ECalComponent) before = selected (master, rid,
    mode == 0 ? "20261108T090000" : mode == 1 ? "20261103" : mode == 2 ? "20261030T150000Z" : mode == 3 ? "20261105T150000Z" : "20261104T150000Z",
    mode == 0 ? "20261108T100000" : mode == 1 ? "20261105" : mode == 2 ? "20261030T160000Z" : mode == 3 ? "20261105T160000Z" : "20261104T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, mode == 0 ? "DTSTART;TZID=America/New_York:20261109T110000" : mode == 1 ? "DTSTART;VALUE=DATE:20261104" : mode == 2 ? "DTSTART:20261101T180000Z" : mode == 3 ? "DTSTART:20261106T180000Z" : "DTSTART:20261105T180000Z");
  replace_time (desired, I_CAL_DTEND_PROPERTY, mode == 0 ? "DTEND;TZID=America/New_York:20261109T120000" : mode == 1 ? "DTEND;VALUE=DATE:20261107" : mode == 2 ? "DTEND:20261101T200000Z" : mode == 3 ? "DTEND:20261106T200000Z" : "DTEND:20261105T200000Z");
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source); g_assert_no_error (error); g_assert_nonnull (plan);
  g_autoptr (GHashTable) future = expand (plan->future);
  if (mode == 0)
    {
      g_assert_cmpuint (g_hash_table_size (future), ==, 3);
      g_assert_true (g_hash_table_contains (future, "20261109T160000Z"));
      g_assert_true (g_hash_table_contains (future, "20261123T160000Z"));
      g_assert_true (g_hash_table_contains (future, "20261207T160000Z"));
    }
  else if (mode == 1)
    {
      g_assert_cmpuint (g_hash_table_size (future), ==, 2);
      g_assert_true (g_hash_table_contains (future, "20261104")); g_assert_true (g_hash_table_contains (future, "20261106"));
      ICalTime *end = i_cal_component_get_dtend (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 0)));
      g_assert_cmpint (i_cal_time_get_day (end), ==, 7); g_object_unref (end);
    }
  else if (mode == 2) g_assert_true (g_hash_table_contains (future, "20261201T180000Z"));
  else if (mode == 3) g_assert_true (g_hash_table_contains (future, "20271106T180000Z"));
  else
    {
      g_assert_true (g_hash_table_contains (future, "20261105T180000Z"));
      g_assert_false (g_hash_table_contains (future, "20261107T180000Z"));
      g_assert_true (g_hash_table_contains (future, "20261109T180000Z"));
    }
}

static void
mixed_zone_exceptions (gconstpointer data)
{
  gboolean move = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20261025T090000", ";TZID=America/New_York:20261025T100000", "RRULE:FREQ=WEEKLY;COUNT=5;BYDAY=SU\r\nRDATE:20261020T130000Z\r\nRDATE;TZID=America/New_York:20261112T090000\r\nEXDATE;TZID=America/New_York:20261025T090000\r\nEXDATE:20261115T140000Z\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261101T140000Z", "20261101T090000", "20261101T100000");
  g_autoptr (ECalComponent) desired = copy_event (before);
  if (move)
    {
      replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART;TZID=America/New_York:20261102T110000");
      replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND;TZID=America/New_York:20261102T120000");
    }
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source); g_assert_no_error (error); g_assert_nonnull (plan);
  if (!move) assert_union (plan);
  else
    {
      g_autoptr (GHashTable) actual = expand (plan->future);
      g_assert_cmpuint (g_hash_table_size (actual), ==, 4);
      g_assert_true (g_hash_table_contains (actual, "20261102T160000Z"));
      g_assert_true (g_hash_table_contains (actual, "20261109T160000Z"));
      g_assert_true (g_hash_table_contains (actual, "20261113T160000Z"));
      g_assert_true (g_hash_table_contains (actual, "20261123T160000Z"));
      g_assert_false (g_hash_table_contains (actual, "20261116T160000Z"));
    }
}

static void
inclusion_only_and_pre_rule_history (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *extra = mode == 0 ? "RDATE:20261107T150000Z\r\nRDATE:20261109T150000Z\r\n" :
                     mode == 1 ? "RDATE:20261103T150000Z\r\nRDATE:20261107T150000Z\r\n" :
                                 "RRULE:FREQ=DAILY;COUNT=3\r\nRDATE:20261103T150000Z\r\n";
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", extra);
  const char *rid = mode == 0 ? "RECURRENCE-ID:20261107T150000Z" : mode == 1 ? "RECURRENCE-ID:20261103T150000Z" : "RECURRENCE-ID:20261105T150000Z";
  g_autoptr (ECalComponent) before = selected (master, rid, mode == 0 ? "20261107T150000Z" : mode == 1 ? "20261103T150000Z" : "20261105T150000Z", mode == 0 ? "20261107T160000Z" : mode == 1 ? "20261103T160000Z" : "20261105T160000Z");
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, before, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source); g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpint (plan->whole_series, ==, mode == 1);
  assert_union (plan);
}

static void
reject_budget_period_and_extra_selection (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *rule = mode == 0 ? "RRULE:FREQ=SECONDLY;COUNT=1000000\r\n" :
                     mode == 1 ? "RRULE:FREQ=DAILY;COUNT=5\r\nRDATE;VALUE=PERIOD:20261107T150000Z/20261107T160000Z\r\n" :
                                 "RRULE:FREQ=WEEKLY;COUNT=5\r\nRDATE:20261107T150000Z\r\n";
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", rule);
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, before, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source); g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static void
revision_metadata_is_prepared_once (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\nSEQUENCE:7\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTAMP_PROPERTY, "DTSTAMP:20261109T120000Z");
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source); g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpint (e_cal_component_get_sequence (master), ==, 7);
  g_assert_cmpint (e_cal_component_get_sequence (g_ptr_array_index (plan->source_before, 0)), ==, 7);
  g_assert_cmpint (e_cal_component_get_sequence (g_ptr_array_index (plan->past, 0)), ==, 8);
  for (guint i = 0; i < plan->future->len; i++)
    {
      ECalComponent *event = g_ptr_array_index (plan->future, i);
      g_assert_cmpint (e_cal_component_get_sequence (event), ==, 0);
      g_autofree char *text = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (event));
      g_assert_nonnull (strstr (text, "DTSTAMP:20261109T120000Z"));
    }
}

#ifdef HAVE_SERIES_TEST_CACHE
static GPtrArray *
cache_components (ECalCache *cache, const char *uid)
{
  GSList *events = NULL;
  g_assert_true (e_cal_cache_get_components_by_uid (cache, uid, &events, NULL, NULL));
  GPtrArray *result = g_ptr_array_new_with_free_func (g_object_unref);
  for (GSList *l = events; l; l = l->next) g_ptr_array_add (result, l->data);
  g_slist_free (events); return result;
}

static void
native_cache_partition_and_stored_remove (void)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *directory = g_dir_make_tmp ("calendar-split-cache-XXXXXX", &error);
  g_assert_no_error (error);
  g_autofree char *source_path = g_build_filename (directory, "source.db", NULL);
  g_autofree char *past_path = g_build_filename (directory, "past.db", NULL);
  g_autofree char *future_path = g_build_filename (directory, "future.db", NULL);
  ECalCache *source_cache = e_cal_cache_new (source_path, NULL, &error);
  g_assert_no_error (error);
  ECalCache *past_cache = e_cal_cache_new (past_path, NULL, &error);
  g_assert_no_error (error);
  ECalCache *future_cache = e_cal_cache_new (future_path, NULL, &error);
  g_assert_no_error (error);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) moved = component (":20261112T180000Z", ":20261112T190000Z", "RECURRENCE-ID:20261108T150000Z\r\n");
  g_assert_true (e_cal_cache_put_component (source_cache, master, NULL, 0, E_CACHE_IS_ONLINE, NULL, &error));
  g_assert_no_error (error);
  g_assert_true (e_cal_cache_put_component (source_cache, moved, NULL, 0, E_CACHE_IS_ONLINE, NULL, &error));
  g_assert_no_error (error);
  GSList *source = NULL;
  g_assert_true (e_cal_cache_get_components_by_uid (source_cache, "source@example.org", &source, NULL, &error));
  g_assert_no_error (error);
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, before, before, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free_full (source, g_object_unref); g_assert_no_error (error); g_assert_nonnull (plan);
  for (guint i = 0; i < plan->past->len; i++)
    g_assert_true (e_cal_cache_put_component (past_cache, g_ptr_array_index (plan->past, i), NULL, 0, E_CACHE_IS_ONLINE, NULL, &error));
  g_assert_no_error (error);
  for (guint i = 0; i < plan->future->len; i++)
    g_assert_true (e_cal_cache_put_component (future_cache, g_ptr_array_index (plan->future, i), NULL, 0, E_CACHE_IS_ONLINE, NULL, &error));
  g_assert_no_error (error);
  g_autoptr (GPtrArray) actual_past = cache_components (past_cache, "source@example.org"), actual_future = cache_components (future_cache, "future@example.org");
  GPtrArray *planned_past = plan->past, *planned_future = plan->future;
  plan->past = actual_past; plan->future = actual_future;
  assert_union (plan);
  plan->past = planned_past; plan->future = planned_future;
  char *old_master = NULL, *after_master = NULL;
  g_assert_true (e_cal_cache_get_component_as_string (source_cache, "source@example.org", NULL, &old_master, NULL, &error));
  g_assert_no_error (error);
  g_assert_true (e_cal_cache_remove_component (source_cache, "source@example.org", "20261108T150000Z", 0, E_CACHE_IS_ONLINE, NULL, &error));
  g_assert_no_error (error);
  g_assert_true (e_cal_cache_get_component_as_string (source_cache, "source@example.org", NULL, &after_master, NULL, &error));
  g_assert_no_error (error);
  /* This pins the cache primitive, not EDS scheduling metadata: the real
   * ONLY_THIS backend also advances master SEQUENCE/LAST-MODIFIED. */
  g_assert_cmpstr (old_master, ==, after_master);
  g_free (old_master); g_free (after_master);
  g_object_unref (source_cache); g_object_unref (past_cache); g_object_unref (future_cache);
  g_unlink (source_path); g_unlink (past_path); g_unlink (future_path); g_rmdir (directory);
}
#endif

static void
future_master_keeps_invitee_edits (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
                                                "RRULE:FREQ=DAILY;COUNT=5\r\n"
                                                "ORGANIZER;CN=Owner:mailto:owner@example.org\r\n"
                                                "ATTENDEE;CN=Old:mailto:old@example.org\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = NULL;

  replace_time (desired, I_CAL_ATTENDEE_PROPERTY, "ATTENDEE;CN=New:mailto:new@example.org");

  plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source);
  g_assert_no_error (error);
  g_assert_nonnull (plan);
  g_assert_cmpuint (plan->future->len, >=, 1);

  g_autofree char *text = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 0)));
  g_assert_nonnull (strstr (text, "new@example.org"));
  g_assert_null (strstr (text, "old@example.org"));
}

static void
future_master_keeps_reminder_edits (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  GSList *source = g_slist_append (NULL, master);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = NULL;
  icalcomponent *native_desired = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (desired)));

  icalcomponent_add_component (native_desired,
                               icalcomponent_new_from_string ("BEGIN:VALARM\r\nACTION:DISPLAY\r\nTRIGGER:-PT10M\r\nDESCRIPTION:Reminder\r\nEND:VALARM\r\n"));

  plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), &error);
  g_slist_free (source);
  g_assert_no_error (error);
  g_assert_nonnull (plan);

  g_autofree char *text = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (g_ptr_array_index (plan->future, 0)));
  g_assert_nonnull (strstr (text, "BEGIN:VALARM"));
}

static GcalConferenceSeriesSplit *
plan_for (ECalComponent *master, GSList *overrides, ECalComponent *before, ECalComponent *desired, GError **error)
{
  GSList *source = g_slist_prepend (g_slist_copy (overrides), master);
  GcalConferenceSeriesSplit *plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL, i_cal_timezone_get_utc_timezone (), error);
  g_slist_free (source);
  return plan;
}

static void
remove_alarms (ECalComponent *event)
{
  icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (event)));
  icalcomponent *alarm;
  while ((alarm = icalcomponent_get_first_component (native, ICAL_VALARM_COMPONENT)))
    { icalcomponent_remove_component (native, alarm); icalcomponent_free (alarm); }
}

static char *
event_text (ECalComponent *event)
{
  return i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (event));
}

static GcalConferenceSeriesSplit *
split_unchanged_or_moved (ECalComponent *master, ECalComponent *before, ECalComponent *desired, GError **error)
{
  GSList *source = g_slist_append (NULL, master);
  GcalConferenceSeriesSplit *plan = gcal_conference_series_split_new (source, before, desired, "future@example.org", zone, NULL,
                                                                      i_cal_timezone_get_utc_timezone (), error);
  g_slist_free (source);
  return plan;
}

/* A daily 09:00 New York series crosses the fall-back night (2026-11-01): the
 * UTC time of its meetings shifts by an hour and an excluded day sits before
 * the cut. Past and future must still add up to the source, exactly. */
static void
split_across_fall_back_with_exdate (void)
{
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20261030T090000", ";TZID=America/New_York:20261030T100000",
    "RRULE:FREQ=DAILY;COUNT=6\r\nEXDATE;TZID=America/New_York:20261031T090000\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261102T140000Z", "20261102T090000", "20261102T100000");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = split_unchanged_or_moved (master, before, before, &error);

  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_false (plan->whole_series);
  assert_union (plan);
  g_autoptr (GHashTable) past = expand (plan->past), future = expand (plan->future);
  g_assert_cmpuint (g_hash_table_size (past), ==, 2);
  g_assert_true (g_hash_table_contains (past, "20261030T130000Z"));  /* EDT */
  g_assert_true (g_hash_table_contains (past, "20261101T140000Z"));  /* EST */
  g_assert_false (g_hash_table_contains (past, "20261031T130000Z")); /* excluded */
  g_assert_cmpuint (g_hash_table_size (future), ==, 3);
  g_assert_true (g_hash_table_contains (future, "20261102T140000Z"));
  g_assert_true (g_hash_table_contains (future, "20261103T140000Z"));
  g_assert_true (g_hash_table_contains (future, "20261104T140000Z"));
}

/* Moving the future series to another zone keeps the history before the cut,
 * with its excluded day, and puts the later meetings on the new zone's clock. */
static void
split_with_timezone_change_keeps_history (void)
{
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20261030T090000", ";TZID=America/New_York:20261030T100000",
    "RRULE:FREQ=DAILY;COUNT=6\r\nEXDATE;TZID=America/New_York:20261031T090000\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261102T140000Z", "20261102T090000", "20261102T100000");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART;TZID=Europe/Berlin:20261102T160000");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND;TZID=Europe/Berlin:20261102T170000");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = split_unchanged_or_moved (master, before, desired, &error);

  g_assert_no_error (error); g_assert_nonnull (plan);
  g_autoptr (GHashTable) past = expand (plan->past), future = expand (plan->future);
  g_assert_cmpuint (g_hash_table_size (past), ==, 2);
  g_assert_true (g_hash_table_contains (past, "20261030T130000Z"));
  g_assert_true (g_hash_table_contains (past, "20261101T140000Z"));
  g_assert_cmpuint (g_hash_table_size (future), ==, 3);
  /* 16:00 in Berlin (CET) is 15:00Z. */
  g_assert_true (g_hash_table_contains (future, "20261102T150000Z"));
  g_assert_true (g_hash_table_contains (future, "20261103T150000Z"));
  g_assert_true (g_hash_table_contains (future, "20261104T150000Z"));
  g_autofree char *future_text = event_text (g_ptr_array_index (plan->future, 0));
  g_assert_nonnull (strstr (future_text, "TZID=Europe/Berlin"));
}

/* An all-day series with an excluded day and an extra date: both are kept on
 * the side of the cut they belong to, as dates and not as instants. */
static void
all_day_split_keeps_exdate_and_rdate (void)
{
  g_autoptr (ECalComponent) master = component (";VALUE=DATE:20261101", ";VALUE=DATE:20261102",
    "RRULE:FREQ=DAILY;COUNT=6\r\nEXDATE;VALUE=DATE:20261103\r\nRDATE;VALUE=DATE:20261110\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID;VALUE=DATE:20261105", "20261105", "20261106");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = split_unchanged_or_moved (master, before, before, &error);

  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_false (plan->whole_series);
  assert_union (plan);
  g_autoptr (GHashTable) past = expand (plan->past), future = expand (plan->future);
  g_assert_cmpuint (g_hash_table_size (past), ==, 3);
  g_assert_true (g_hash_table_contains (past, "20261101"));
  g_assert_true (g_hash_table_contains (past, "20261102"));
  g_assert_true (g_hash_table_contains (past, "20261104"));
  g_assert_false (g_hash_table_contains (past, "20261103"));
  g_assert_cmpuint (g_hash_table_size (future), ==, 3);
  g_assert_true (g_hash_table_contains (future, "20261105"));
  g_assert_true (g_hash_table_contains (future, "20261106"));
  g_assert_true (g_hash_table_contains (future, "20261110"));
}

/* An excluded and an extra date written in UTC on a New York series (a server
 * may normalise them so) split by the instant they name, across DST. */
static void
split_with_utc_rdate_and_exdate_on_zoned_series (void)
{
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20261030T090000", ";TZID=America/New_York:20261030T100000",
    "RRULE:FREQ=DAILY;COUNT=5\r\nEXDATE:20261103T140000Z\r\nRDATE:20261110T140000Z\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261102T140000Z", "20261102T090000", "20261102T100000");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = split_unchanged_or_moved (master, before, before, &error);

  g_assert_no_error (error); g_assert_nonnull (plan);
  assert_union (plan);
  g_autoptr (GHashTable) past = expand (plan->past), future = expand (plan->future);
  g_assert_cmpuint (g_hash_table_size (past), ==, 3);
  g_assert_true (g_hash_table_contains (past, "20261030T130000Z"));
  g_assert_true (g_hash_table_contains (past, "20261031T130000Z"));
  g_assert_true (g_hash_table_contains (past, "20261101T140000Z"));
  g_assert_cmpuint (g_hash_table_size (future), ==, 2);
  g_assert_true (g_hash_table_contains (future, "20261102T140000Z"));
  g_assert_false (g_hash_table_contains (future, "20261103T140000Z"));
  g_assert_true (g_hash_table_contains (future, "20261110T140000Z"));
}

static void
fixed_time_reminder_needs_review (gconstpointer data)
{
  /* A reminder at a fixed date and time cannot follow a moved series; it
   * would fire at the old time. Moving must stop; an unmoved split is fine. */
  gboolean move = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER;VALUE=DATE-TIME:20261105T143000Z\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  if (move)
    {
      replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART:20261107T170000Z");
      replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND:20261107T180000Z");
    }
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  if (move) { g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED); }
  else { g_assert_no_error (error); g_assert_nonnull (plan); }
}

static void
zone_move_with_fixed_time_reminder_is_rejected (void)
{
  /* Same wall clock in another zone is still a real move: the fixed-time
   * reminder would fire hours away from the moved meeting. */
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20261105T090000", ";TZID=America/New_York:20261105T100000",
    "RRULE:FREQ=DAILY;COUNT=5\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER;VALUE=DATE-TIME:20261105T133000Z\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID;TZID=America/New_York:20261107T090000", "20261107T090000", "20261107T100000");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART;TZID=Europe/London:20261107T090000");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND;TZID=Europe/London:20261107T100000");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static void
same_instant_zone_change_with_fixed_time_reminder_is_rejected (void)
{
  /* New York and Bogota are both UTC-5 on Nov 7, so the start is the same
   * instant; from March the future meetings would run an hour apart from the
   * New York series. Only the zone check sees this move. */
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20261105T090000", ";TZID=America/New_York:20261105T100000",
    "RRULE:FREQ=WEEKLY;COUNT=30\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER;VALUE=DATE-TIME:20261105T133000Z\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID;TZID=America/New_York:20261112T090000", "20261112T090000", "20261112T100000");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART;TZID=America/Bogota:20261112T090000");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND;TZID=America/Bogota:20261112T100000");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static guint
fixed_reminders_at (ECalComponent *event, const char *at)
{
  /* The generator EReminderWatcher uses for every calendar object. */
  ICalTime *start = i_cal_time_new_from_string ("20261101T000000Z"), *end = i_cal_time_new_from_string ("20261201T000000Z");
  ECalComponentAlarmAction omit[] = { -1 };
  ECalComponentAlarms *alarms = e_cal_util_generate_alarms_for_comp (event,
    i_cal_time_as_timet (start), i_cal_time_as_timet (end), omit, zone, NULL, i_cal_timezone_get_utc_timezone ());
  ICalTime *trigger = i_cal_time_new_from_string (at);
  guint count = 0;
  for (GSList *l = alarms ? e_cal_component_alarms_get_instances (alarms) : NULL; l; l = l->next)
    if (e_cal_component_alarm_instance_get_time (l->data) == i_cal_time_as_timet (trigger)) count++;
  g_clear_pointer (&alarms, e_cal_component_alarms_free);
  g_object_unref (start); g_object_unref (end); g_object_unref (trigger);
  return count;
}

static gboolean
carries_reminder (ECalComponent *event, const char *description)
{
  g_autofree char *text = event_text (event);
  g_autofree char *needle = g_strdup_printf ("DESCRIPTION:%s\r\n", description);
  return strstr (text, needle) != NULL;
}

static void
fixed_reminder_cutoff_is_last_past_meeting (gconstpointer data)
{
  /* Daily 15:00-16:00Z from Nov 5, split at Nov 8 (#8). Mode 0 moves the Nov 7
   * meeting to 09:00-10:00Z: the past ends then, not at the generated slot.
   * Mode 1 cancels Nov 7: the last past meeting is Nov 6. A fixed-time
   * reminder at noon on Nov 7 is after either end, so it moves. */
  guint mode = GPOINTER_TO_UINT (data);
  gboolean cancelled = mode == 1;
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Noon\r\nTRIGGER;VALUE=DATE-TIME:20261107T120000Z\r\nEND:VALARM\r\n");
  /* Mode 2: the moved meeting gives DURATION instead of DTEND (L2). */
  g_autoptr (ECalComponent) last = cancelled
    ? component (":20261107T150000Z", ":20261107T160000Z", "RECURRENCE-ID:20261107T150000Z\r\nSTATUS:CANCELLED\r\n")
    : mode == 2 ? e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:source@example.org\r\nDTSTART:20261107T090000Z\r\nDURATION:PT1H\r\n"
                    "SUMMARY:Series\r\nDESCRIPTION:Notes https://zoom.us/j/123456789\r\nRECURRENCE-ID:20261107T150000Z\r\nEND:VEVENT\r\n")
    : component (":20261107T090000Z", ":20261107T100000Z", "RECURRENCE-ID:20261107T150000Z\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261108T150000Z", "20261108T150000Z", "20261108T160000Z");
  GSList *overrides = g_slist_append (NULL, last);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_true (plan->has_fixed_alarm_cutoff);
  ICalTime *expected = i_cal_time_new_from_string (cancelled ? "20261106T160000Z" : "20261107T100000Z");
  g_assert_cmpint (plan->fixed_alarm_cutoff, ==, i_cal_time_as_timet (expected));
  g_object_unref (expected);
  g_assert_false (carries_reminder (g_ptr_array_index (plan->past, 0), "Noon"));
  g_assert_true (carries_reminder (g_ptr_array_index (plan->future, 0), "Noon"));
  g_assert_cmpuint (fixed_reminders_at (g_ptr_array_index (plan->future, 0), "20261107T120000Z"), ==, 1);
}

static guint
plan_reminders_at (GcalConferenceSeriesSplit *plan, const char *at)
{
  guint fired = 0;
  for (guint i = 0; i < plan->past->len; i++) fired += fixed_reminders_at (g_ptr_array_index (plan->past, i), at);
  for (guint i = 0; i < plan->future->len; i++) fired += fixed_reminders_at (g_ptr_array_index (plan->future, i), at);
  return fired;
}

/* All-day daily from Nov 5, split at Nov 8. The Nov 7 past override gives
 * neither DTEND nor DURATION (mode 0), or a DTEND equal to its DTSTART as old
 * Evolution writes (mode 1): EDS reads both as the whole day, so the past
 * ends at Nov 8 00:00, not Nov 7 00:00 (review follow-ups). */
static void
all_day_override_without_end_lasts_its_day (gconstpointer data)
{
  gboolean same_day_end = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) master = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:source@example.org\r\nDTSTART;VALUE=DATE:20261105\r\nDTEND;VALUE=DATE:20261106\r\n"
    "RRULE:FREQ=DAILY;COUNT=5\r\nSUMMARY:Series\r\nDESCRIPTION:Notes https://zoom.us/j/123456789\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Noon\r\nTRIGGER;VALUE=DATE-TIME:20261107T120000Z\r\nEND:VALARM\r\n"
    "END:VEVENT\r\n");
  g_autoptr (ECalComponent) last = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:source@example.org\r\nRECURRENCE-ID;VALUE=DATE:20261107\r\nDTSTART;VALUE=DATE:20261107\r\n"
    "SUMMARY:Series\r\nDESCRIPTION:Notes https://zoom.us/j/123456789\r\nLOCATION:Elsewhere\r\nEND:VEVENT\r\n");
  if (same_day_end)
    i_cal_component_take_property (e_cal_component_get_icalcomponent (last), i_cal_property_new_from_string ("DTEND;VALUE=DATE:20261107"));
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID;VALUE=DATE:20261108", "20261108", "20261109");
  GSList *overrides = g_slist_append (NULL, last);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_true (plan->has_fixed_alarm_cutoff);
  ICalTime *expected = i_cal_time_new_from_string ("20261108T000000Z");
  g_assert_cmpint (plan->fixed_alarm_cutoff, ==, i_cal_time_as_timet (expected));
  g_object_unref (expected);
  /* Noon on Nov 7 is during the last past meeting: it stays on the past. */
  g_assert_true (carries_reminder (g_ptr_array_index (plan->past, 0), "Noon"));
  g_assert_cmpuint (plan_reminders_at (plan, "20261107T120000Z"), ==, 1);
}

/* Daily 15:00-16:00Z from Nov 5, split at Nov 8: a fixed-time reminder after
 * the last past meeting moves only where the future series carries it. Mode
 * 0: it is only on the Nov 6 past override. Mode 1: it is on the master, but
 * the opened Nov 8 meeting is a stored override without it. Either way it
 * stays on the past series and still fires once (review I1). */
static void
later_fixed_reminder_is_never_lost (gconstpointer data)
{
  gboolean opened_override = GPOINTER_TO_UINT (data) == 1;
  const char *late = "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Late\r\nTRIGGER;VALUE=DATE-TIME:20261109T090000Z\r\nEND:VALARM\r\n";
  g_autofree char *rule = g_strconcat ("RRULE:FREQ=DAILY;COUNT=5\r\n", opened_override ? late : "", NULL);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", rule);
  g_autofree char *past_extra = g_strconcat ("RECURRENCE-ID:20261106T150000Z\r\nLOCATION:Edited once\r\n", opened_override ? "" : late, NULL);
  g_autoptr (ECalComponent) past = component (":20261106T150000Z", ":20261106T160000Z", past_extra);
  g_autoptr (ECalComponent) opened = component (":20261108T150000Z", ":20261108T160000Z", "RECURRENCE-ID:20261108T150000Z\r\nLOCATION:Room 2\r\n");
  g_autoptr (ECalComponent) before = opened_override ? copy_event (opened)
                                                     : selected (master, "RECURRENCE-ID:20261108T150000Z", "20261108T150000Z", "20261108T160000Z");
  GSList *overrides = g_slist_append (NULL, past);
  if (opened_override) overrides = g_slist_append (overrides, opened);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpuint (plan_reminders_at (plan, "20261109T090000Z"), ==, 1);
}

/* Every past meeting is cancelled: there is no last past meeting to place a
 * fixed-time reminder after, so the old rule applies (the past keeps it and
 * the future drops its copy) instead of refusing the split (review L1). */
static void
fixed_reminder_without_past_meeting (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Late\r\nTRIGGER;VALUE=DATE-TIME:20261109T090000Z\r\nEND:VALARM\r\n");
  const char *rids[] = { "20261105T150000Z", "20261106T150000Z", "20261107T150000Z" };
  GSList *overrides = NULL;
  for (guint i = 0; i < G_N_ELEMENTS (rids); i++)
    {
      g_autofree char *start = g_strdup_printf (":%s", rids[i]);
      g_autofree char *extra = g_strdup_printf ("RECURRENCE-ID:%s\r\nSTATUS:CANCELLED\r\n", rids[i]);
      overrides = g_slist_append (overrides, component (start, start, extra));
    }
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261108T150000Z", "20261108T150000Z", "20261108T160000Z");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free_full (overrides, g_object_unref);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_false (plan->whole_series);
  g_assert_false (plan->has_fixed_alarm_cutoff);
  g_assert_cmpuint (plan_reminders_at (plan, "20261109T090000Z"), ==, 1);
  g_assert_true (carries_reminder (g_ptr_array_index (plan->past, 0), "Late"));
}

static void
fixed_time_reminder_fires_once_after_split (void)
{
  /* An absolute trigger fires once per calendar object, whatever its
   * occurrences. Copied into both series it would fire twice. The past
   * series keeps it; per-meeting reminders still reach the future series. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Fixed\r\nTRIGGER;VALUE=DATE-TIME:20261105T143000Z\r\nEND:VALARM\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Before\r\nTRIGGER:-PT10M\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) inherited = component (":20261108T160000Z", ":20261108T170000Z",
    "RECURRENCE-ID:20261108T150000Z\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Fixed\r\nTRIGGER;VALUE=DATE-TIME:20261105T143000Z\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_assert_cmpuint (fixed_reminders_at (master, "20261105T143000Z"), ==, 1);
  GSList *overrides = g_slist_append (NULL, inherited);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  guint fired = 0;
  for (guint i = 0; i < plan->past->len; i++) fired += fixed_reminders_at (g_ptr_array_index (plan->past, i), "20261105T143000Z");
  for (guint i = 0; i < plan->future->len; i++) fired += fixed_reminders_at (g_ptr_array_index (plan->future, i), "20261105T143000Z");
  g_assert_cmpuint (fired, ==, 1);
  g_assert_cmpuint (fixed_reminders_at (g_ptr_array_index (plan->past, 0), "20261105T143000Z"), ==, 1);
  g_autofree char *future = event_text (g_ptr_array_index (plan->future, 0));
  g_assert_nonnull (strstr (future, "TRIGGER:-PT10M"));
}

static void
acknowledged_fixed_time_reminder_is_still_a_copy (void)
{
  /* EDS stamps ACKNOWLEDGED on the stored alarm when a reminder is dismissed
   * (CalDAV and file backends). The saved copy can lose that state alone, for
   * example when the editor rebuilds the reminders. It is the same reminder:
   * not a reminder change, and kept only once, by the past series. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Fixed\r\nTRIGGER;VALUE=DATE-TIME:20261105T143000Z\r\n"
    "ACKNOWLEDGED:20261105T143100Z\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  icalcomponent *alarm = icalcomponent_get_first_component (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (desired))), ICAL_VALARM_COMPONENT);
  icalproperty *acknowledged = icalcomponent_get_first_property (alarm, ICAL_ACKNOWLEDGED_PROPERTY);
  g_assert_nonnull (acknowledged);
  icalcomponent_remove_property (alarm, acknowledged); icalproperty_free (acknowledged);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_autofree char *past = event_text (g_ptr_array_index (plan->past, 0));
  g_autofree char *future = event_text (g_ptr_array_index (plan->future, 0));
  g_assert_nonnull (strstr (past, "DESCRIPTION:Fixed")); g_assert_nonnull (strstr (past, "ACKNOWLEDGED:"));
  g_assert_null (strstr (future, "DESCRIPTION:Fixed"));
}

static void
removed_reminder_follows_inheritance (void)
{
  /* Removing the reminder applies to the future master and to overrides that
   * inherited it, but not to an override with its own reminder or the past. */
  const char *alarm = "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER:-PT10M\r\nEND:VALARM\r\n";
  g_autofree char *master_extra = g_strconcat ("RRULE:FREQ=DAILY;COUNT=5\r\n", alarm, NULL);
  g_autofree char *inherited_extra = g_strconcat ("RECURRENCE-ID:20261108T150000Z\r\n", alarm, NULL);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", master_extra);
  g_autoptr (ECalComponent) inherited = component (":20261108T160000Z", ":20261108T170000Z", inherited_extra);
  g_autoptr (ECalComponent) custom = component (":20261109T150000Z", ":20261109T160000Z",
    "RECURRENCE-ID:20261109T150000Z\r\nBEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Own\r\nTRIGGER:-PT30M\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  remove_alarms (desired);
  GSList *overrides = g_slist_append (g_slist_append (NULL, inherited), custom);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, desired, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpuint (plan->future->len, ==, 3);
  g_autofree char *future_master = event_text (g_ptr_array_index (plan->future, 0));
  g_autofree char *future_inherited = event_text (g_ptr_array_index (plan->future, 1));
  g_autofree char *future_custom = event_text (g_ptr_array_index (plan->future, 2));
  g_autofree char *past_master = event_text (g_ptr_array_index (plan->past, 0));
  g_assert_null (strstr (future_master, "BEGIN:VALARM"));
  g_assert_null (strstr (future_inherited, "BEGIN:VALARM"));
  g_assert_nonnull (strstr (future_custom, "TRIGGER:-PT30M"));
  g_assert_nonnull (strstr (past_master, "TRIGGER:-PT10M"));
}

static void
changed_rule_is_validated (gconstpointer data)
{
  /* An explicitly changed rule gets the same safety checks as a kept one:
   * the chosen start must be its first meeting and it must not be empty. */
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  /* 2026-11-07 is a Saturday. */
  replace_time (desired, I_CAL_RRULE_PROPERTY,
    mode == 0 ? "RRULE:FREQ=HOURLY;COUNT=3" :
    mode == 1 ? "RRULE:FREQ=WEEKLY;COUNT=3;BYDAY=MO" :
    mode == 2 ? "RRULE:FREQ=DAILY;UNTIL=20261106T150000Z" :
                "RRULE:FREQ=WEEKLY;COUNT=3;BYDAY=SA");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  if (mode < 3) { g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED); return; }
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_autoptr (GHashTable) future = expand (plan->future);
  g_assert_cmpuint (g_hash_table_size (future), ==, 3);
  g_assert_true (g_hash_table_contains (future, "20261107T150000Z"));
  g_assert_true (g_hash_table_contains (future, "20261121T150000Z"));
}

static gboolean
expands_to (GPtrArray *set, const char *const *expected)
{
  g_autoptr (GHashTable) got = expand (set);
  guint n = 0;
  for (; expected[n]; n++)
    if (!g_hash_table_contains (got, expected[n])) { g_test_message ("missing %s", expected[n]); return FALSE; }
  if (g_hash_table_size (got) != n) g_test_message ("expanded %u, expected %u", g_hash_table_size (got), n);
  return g_hash_table_size (got) == n;
}

/* A timed series whose UNTIL is a DATE: EDS reads it one day later
 * (e-cal-recur.c), so a meeting whose UTC date is the UNTIL day is shown.
 * The split must keep exactly the meetings EDS showed (#7). Mode 0 splits on
 * that last meeting, mode 1 in the middle. Modes 2 and 3 split on the last
 * meeting in New York (UTC-5 after Nov 1): EDS compares the local date, so a
 * 22:00 meeting on Nov 9 (Nov 10 03:00Z) is still in the series. */
static void
date_until_split_matches_eds (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *start[] = { ":20261105T150000Z", ":20261105T150000Z", ";TZID=America/New_York:20261105T090000", ";TZID=America/New_York:20261105T220000" };
  const char *end[] = { ":20261105T160000Z", ":20261105T160000Z", ";TZID=America/New_York:20261105T100000", ";TZID=America/New_York:20261105T230000" };
  const char *rid[] = { "RECURRENCE-ID:20261109T150000Z", "RECURRENCE-ID:20261107T150000Z",
                        "RECURRENCE-ID;TZID=America/New_York:20261109T090000", "RECURRENCE-ID;TZID=America/New_York:20261109T220000" };
  const char *at[][2] = { { "20261109T150000Z", "20261109T160000Z" }, { "20261107T150000Z", "20261107T160000Z" },
                          { "20261109T090000", "20261109T100000" }, { "20261109T220000", "20261109T230000" } };
  const char *all[][6] = {
    { "20261105T150000Z", "20261106T150000Z", "20261107T150000Z", "20261108T150000Z", "20261109T150000Z", NULL },
    { "20261105T150000Z", "20261106T150000Z", "20261107T150000Z", "20261108T150000Z", "20261109T150000Z", NULL },
    { "20261105T140000Z", "20261106T140000Z", "20261107T140000Z", "20261108T140000Z", "20261109T140000Z", NULL },
    { "20261106T030000Z", "20261107T030000Z", "20261108T030000Z", "20261109T030000Z", "20261110T030000Z", NULL } };
  const char *future[][4] = { { "20261109T150000Z", NULL }, { "20261107T150000Z", "20261108T150000Z", "20261109T150000Z", NULL },
                              { "20261109T140000Z", NULL }, { "20261110T030000Z", NULL } };
  g_autoptr (ECalComponent) master = component (start[mode], end[mode], "RRULE:FREQ=DAILY;UNTIL=20261109\r\n");
  g_autoptr (ECalComponent) before = selected (master, rid[mode], at[mode][0], at[mode][1]);
  g_autoptr (GPtrArray) source = g_ptr_array_new (); g_ptr_array_add (source, master);
  g_assert_true (expands_to (source, all[mode]));
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, before, &error);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_false (plan->whole_series);
  assert_union (plan);
  g_assert_true (expands_to (plan->future, future[mode]));
}

/* A start after a DATE UNTIL is outside the series EDS shows: selecting it,
 * or moving a future series of Nov 8 and 9 to start on Nov 10, where its kept
 * rule has ended, is still rejected. */
static void
after_date_until_is_rejected (gconstpointer data)
{
  gboolean move = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;UNTIL=20261109\r\n");
  g_autoptr (ECalComponent) before = move ? selected (master, "RECURRENCE-ID:20261108T150000Z", "20261108T150000Z", "20261108T160000Z")
                                          : selected (master, "RECURRENCE-ID:20261110T150000Z", "20261110T150000Z", "20261110T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  if (move)
    {
      replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART:20261110T150000Z");
      replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND:20261110T160000Z");
    }
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_null (plan); g_assert_nonnull (error);
}

/* Moving the Nov 8 start onto the DATE UNTIL day keeps a future rule whose
 * own first meeting is that day, as a kept timed UNTIL allows. The kept
 * UNTIL stays the inclusive cutoff. */
static void
move_onto_date_until_day_is_allowed (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;UNTIL=20261109\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261108T150000Z", "20261108T150000Z", "20261108T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART:20261109T150000Z");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND:20261109T160000Z");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_no_error (error); g_assert_nonnull (plan);
  const char *past[] = { "20261105T150000Z", "20261106T150000Z", "20261107T150000Z", NULL }, *future[] = { "20261109T150000Z", NULL };
  g_assert_true (expands_to (plan->past, past));
  g_assert_true (expands_to (plan->future, future));
}

static void
move_past_until_is_rejected (void)
{
  /* A kept UNTIL stays the inclusive cutoff. Moving the future start beyond
   * it would leave a series whose own first meeting is outside its rule. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;UNTIL=20261109T150000Z\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261108T150000Z", "20261108T150000Z", "20261108T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART:20261110T150000Z");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND:20261110T160000Z");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static void
mixed_override_identity_is_rejected (void)
{
  /* Every stored override must use the series' value type for its identity;
   * an all-day identity in a timed series has no unambiguous instance. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", "RRULE:FREQ=DAILY;COUNT=5\r\n");
  g_autoptr (ECalComponent) odd = component (";VALUE=DATE:20261108", ";VALUE=DATE:20261109", "RECURRENCE-ID;VALUE=DATE:20261108\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  GSList *overrides = g_slist_append (NULL, odd);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free (overrides);
  g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static void
calendar_supplied_zone_split (gconstpointer data)
{
  /* A zone known only from the calendar's VTIMEZONE must partition exactly
   * like a built-in one, across the daylight-saving change. */
  gboolean move = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) master = component (";TZID=Custom Eastern:20261025T090000", ";TZID=Custom Eastern:20261025T100000", "RRULE:FREQ=WEEKLY;COUNT=6\r\n");
  g_autoptr (ECalComponent) moved = component (";TZID=Custom Eastern:20261116T090000", ";TZID=Custom Eastern:20261116T100000", "RECURRENCE-ID;TZID=Custom Eastern:20261115T090000\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID;TZID=Custom Eastern:20261108T090000", "20261108T090000", "20261108T100000");
  g_autoptr (ECalComponent) desired = copy_event (before);
  if (move)
    {
      replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART;TZID=Custom Eastern:20261108T110000");
      replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND;TZID=Custom Eastern:20261108T120000");
    }
  GSList *overrides = g_slist_append (NULL, moved);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, desired, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpuint (plan->past->len, ==, 1); g_assert_cmpuint (plan->future->len, ==, 2);
  g_autofree char *past = event_text (g_ptr_array_index (plan->past, 0));
  g_autofree char *future = event_text (g_ptr_array_index (plan->future, 0));
  g_assert_nonnull (strstr (past, "COUNT=2")); g_assert_nonnull (strstr (future, "COUNT=4"));
  if (!move) { assert_union (plan); return; }
  /* 09:00 -> 11:00 local: 16:00Z in standard time. */
  g_autoptr (GHashTable) actual = expand (plan->future);
  g_assert_true (g_hash_table_contains (actual, "20261108T160000Z"));
  g_assert_true (g_hash_table_contains (actual, "20261122T160000Z"));
  g_assert_cmpstr (g_hash_table_lookup (plan->future_rid_map, "20261115T140000Z"), ==, "20261115T160000Z");
}

static void
moved_identity_in_dst_gap_is_rejected (gconstpointer data)
{
  /* 01:30 -> 02:30 local. On 2027-03-14 02:30 does not exist in New York, so
   * a moved override identity or exclusion there has no real instance. */
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (ECalComponent) master = component (";TZID=America/New_York:20270310T013000", ";TZID=America/New_York:20270310T020000",
    mode == 1 ? "RRULE:FREQ=DAILY;COUNT=8\r\nEXDATE;TZID=America/New_York:20270314T013000\r\n" : "RRULE:FREQ=DAILY;COUNT=8\r\n");
  g_autoptr (ECalComponent) moved = component (";TZID=America/New_York:20270314T040000", ";TZID=America/New_York:20270314T043000", "RECURRENCE-ID;TZID=America/New_York:20270314T013000\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID;TZID=America/New_York:20270312T013000", "20270312T013000", "20270312T020000");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART;TZID=America/New_York:20270312T023000");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND;TZID=America/New_York:20270312T030000");
  GSList *overrides = mode == 0 ? g_slist_append (NULL, moved) : NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, desired, &error);
  g_slist_free (overrides);
  g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
}

static void
organizer_change_is_rejected (void)
{
  /* A split keeps the original organizer; a changed one is never dropped
   * silently or written to only part of the series. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\nORGANIZER;CN=Owner:mailto:owner@example.org\r\nATTENDEE;CN=Guest:mailto:guest@example.org\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_ORGANIZER_PROPERTY, "ORGANIZER;CN=Other:mailto:other@example.org");
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  /* Same domain and code as the manager's own organizer check. */
  g_assert_null (plan); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
}

static void
invalid_new_participant_is_rejected (void)
{
  /* An added participant that is not a usable address must not vanish from
   * the future series; the save stops so the user can correct it. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\nORGANIZER;CN=Owner:mailto:owner@example.org\r\nATTENDEE;CN=Guest:mailto:guest@example.org\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), i_cal_property_new_from_string ("ATTENDEE;CN=Typo:mailto:not-an-address"));
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, desired, &error);
  g_assert_null (plan); g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
}

static void
override_participants_follow_the_delta (void)
{
  /* An override with its own guest keeps that guest; the series-level add
   * and removal still apply to it. Replies already given are kept. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\nORGANIZER;CN=Owner:mailto:owner@example.org\r\n"
    "ATTENDEE;CN=Old:mailto:old@example.org\r\nATTENDEE;CN=Stay;PARTSTAT=ACCEPTED:mailto:stay@example.org\r\n");
  g_autoptr (ECalComponent) own = component (":20261108T150000Z", ":20261108T160000Z",
    "RECURRENCE-ID:20261108T150000Z\r\nORGANIZER;CN=Owner:mailto:owner@example.org\r\n"
    "ATTENDEE;CN=Old:mailto:old@example.org\r\nATTENDEE;CN=Stay;PARTSTAT=ACCEPTED:mailto:stay@example.org\r\n"
    "ATTENDEE;CN=Extra:mailto:extra@example.org\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_ATTENDEE_PROPERTY, "ATTENDEE;CN=Stay;PARTSTAT=ACCEPTED:mailto:stay@example.org");
  i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), i_cal_property_new_from_string ("ATTENDEE;CN=New:mailto:new@example.org"));
  GSList *overrides = g_slist_append (NULL, own);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, desired, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_cmpuint (plan->future->len, ==, 2);
  for (guint i = 0; i < 2; i++)
    {
      g_autofree char *text = event_text (g_ptr_array_index (plan->future, i));
      g_assert_null (strstr (text, "old@example.org"));
      g_assert_nonnull (strstr (text, "new@example.org"));
      g_assert_nonnull (strstr (text, "PARTSTAT=ACCEPTED"));
      g_assert_nonnull (strstr (text, "mailto:owner@example.org"));
      g_assert_true ((strstr (text, "extra@example.org") != NULL) == (i == 1));
    }
  g_autofree char *past = event_text (g_ptr_array_index (plan->past, 0));
  g_assert_nonnull (strstr (past, "old@example.org")); g_assert_null (strstr (past, "new@example.org"));
}

static void
inputs_are_not_modified (void)
{
  /* Planning reads its snapshots; the caller's components stay byte-equal. */
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    "RRULE:FREQ=DAILY;COUNT=5\r\nORGANIZER;CN=Owner:mailto:owner@example.org\r\nATTENDEE;CN=Old:mailto:old@example.org\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Reminder\r\nTRIGGER:-PT10M\r\nEND:VALARM\r\n");
  g_autoptr (ECalComponent) own = component (":20261108T160000Z", ":20261108T170000Z", "RECURRENCE-ID:20261108T150000Z\r\nORGANIZER;CN=Owner:mailto:owner@example.org\r\nATTENDEE;CN=Old:mailto:old@example.org\r\n");
  g_autoptr (ECalComponent) before = selected (master, "RECURRENCE-ID:20261107T150000Z", "20261107T150000Z", "20261107T160000Z");
  g_autoptr (ECalComponent) desired = copy_event (before);
  replace_time (desired, I_CAL_DTSTART_PROPERTY, "DTSTART:20261107T170000Z");
  replace_time (desired, I_CAL_DTEND_PROPERTY, "DTEND:20261107T180000Z");
  replace_time (desired, I_CAL_ATTENDEE_PROPERTY, "ATTENDEE;CN=New:mailto:new@example.org");
  remove_alarms (desired);
  ECalComponent *inputs[] = { master, own, before, desired };
  char *snapshots[G_N_ELEMENTS (inputs)];
  for (guint i = 0; i < G_N_ELEMENTS (inputs); i++) snapshots[i] = event_text (inputs[i]);
  GSList *overrides = g_slist_append (NULL, own);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, desired, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  for (guint i = 0; i < G_N_ELEMENTS (inputs); i++)
    {
      g_autofree char *after = event_text (inputs[i]);
      g_assert_cmpstr (after, ==, snapshots[i]);
      g_free (snapshots[i]);
    }
}

static void
excluded_prefix_is_whole_series (gconstpointer data)
{
  /* Every earlier date is excluded: no meeting precedes the chosen one, so
   * there is no past series to keep (it would be invisible and still own the
   * room). The edit applies to the whole series instead. */
  guint mode = GPOINTER_TO_UINT (data);
  const char *extra = mode == 0 ? "RRULE:FREQ=DAILY;COUNT=5\r\nEXDATE:20261105T150000Z\r\nEXDATE:20261106T150000Z\r\n" :
                                  "RRULE:FREQ=DAILY;COUNT=3\r\nRDATE:20261103T150000Z\r\nEXDATE:20261103T150000Z\r\n";
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z", extra);
  const char *start = mode == 0 ? "20261107T150000Z" : "20261105T150000Z", *end = mode == 0 ? "20261107T160000Z" : "20261105T160000Z";
  g_autofree char *rid = g_strdup_printf ("RECURRENCE-ID:%s", start);
  g_autoptr (ECalComponent) before = selected (master, rid, start, end);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, NULL, before, before, &error);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_true (plan->whole_series);
  g_assert_cmpuint (plan->past->len, ==, 0);
}

static guint
count_lines (const char *text, const char *line)
{
  guint count = 0;
  for (const char *at = strstr (text, line); at; at = strstr (at + 1, line)) count++;
  return count;
}

static void
cancelled_prefix_keeps_history (gconstpointer data)
{
  /* Every earlier meeting was cancelled. Those are stored records attendees
   * were told about, so the past series keeps them (and the room) as they
   * are; nothing earlier is lost or duplicated. */
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (ECalComponent) master = component (":20261105T150000Z", ":20261105T160000Z",
    mode == 0 ? "RRULE:FREQ=DAILY;COUNT=5\r\n" : "RRULE:FREQ=DAILY;COUNT=3\r\nRDATE:20261103T150000Z\r\n");
  g_autoptr (ECalComponent) first = component (":20261105T150000Z", ":20261105T160000Z", "RECURRENCE-ID:20261105T150000Z\r\nSTATUS:CANCELLED\r\n");
  g_autoptr (ECalComponent) second = component (":20261106T150000Z", ":20261106T160000Z", "RECURRENCE-ID:20261106T150000Z\r\nSTATUS:CANCELLED\r\n");
  g_autoptr (ECalComponent) included = component (":20261103T150000Z", ":20261103T160000Z", "RECURRENCE-ID:20261103T150000Z\r\nSTATUS:CANCELLED\r\n");
  const char *start = mode == 0 ? "20261107T150000Z" : "20261105T150000Z", *end = mode == 0 ? "20261107T160000Z" : "20261105T160000Z";
  g_autofree char *rid = g_strdup_printf ("RECURRENCE-ID:%s", start);
  g_autoptr (ECalComponent) before = selected (master, rid, start, end);
  GSList *overrides = mode == 0 ? g_slist_append (g_slist_append (NULL, first), second) : g_slist_append (NULL, included);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = plan_for (master, overrides, before, before, &error);
  g_slist_free (overrides);
  g_assert_no_error (error); g_assert_nonnull (plan);
  g_assert_false (plan->whole_series);
  g_assert_cmpuint (plan->past->len, ==, mode == 0 ? 3 : 2);
  for (guint i = 1; i < plan->past->len; i++)
    g_assert_cmpint (e_cal_component_get_status (g_ptr_array_index (plan->past, i)), ==, I_CAL_STATUS_CANCELLED);
  assert_union (plan);
  g_autofree char *past = event_text (g_ptr_array_index (plan->past, 0));
  if (mode == 0) g_assert_nonnull (strstr (past, "COUNT=2"));
  else g_assert_cmpuint (count_lines (past, "RDATE:20261103T150000Z"), ==, 1);
}

static void
floating_split_preserves_floating_and_strips_override_rrule (void)
{
  g_autoptr (ECalComponent) master = component (":20261105T090000", ":20261105T100000", "RRULE:FREQ=DAILY;UNTIL=20261110\r\n");
  g_autoptr (ECalComponent) override = component (":20261107T093000", ":20261107T103000", "RECURRENCE-ID:20261107T090000\r\nLOCATION:Room 9\r\n");
  g_autoptr (ECalComponent) desired = copy_event (override);
  ICalProperty *rrule = i_cal_property_new_from_string ("RRULE:FREQ=DAILY;COUNT=2");
  i_cal_component_take_property (e_cal_component_get_icalcomponent (desired), rrule);
  GSList *source = g_slist_append (g_slist_append (NULL, master), override);
  g_autoptr (GError) error = NULL;
  ICalTimezone *ny = i_cal_timezone_get_builtin_timezone ("America/New_York");
  g_autoptr (GcalConferenceSeriesSplit) plan = gcal_conference_series_split_new (source, override, desired, "future@example.org", zone, NULL, ny, &error);
  g_slist_free (source);
  g_assert_no_error (error);
  g_assert_nonnull (plan);
  g_assert_cmpuint (plan->past->len, ==, 1);
  g_assert_cmpuint (plan->future->len, ==, 2);
  g_autofree char *past_master = event_text (g_ptr_array_index (plan->past, 0));
  g_assert_nonnull (strstr (past_master, "UNTIL=20261107T085959"));
  g_assert_null (strstr (past_master, "UNTIL=20261107T085959Z"));
  g_autofree char *future_master = event_text (g_ptr_array_index (plan->future, 0));
  g_assert_null (strstr (future_master, "TZID="));
  g_autofree char *future_override = event_text (g_ptr_array_index (plan->future, 1));
  g_assert_null (strstr (future_override, "RRULE:"));
  g_assert_null (strstr (future_override, "RDATE"));
  g_assert_null (strstr (future_override, "EXDATE"));
}

int main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/series-split/floating-and-override-rrule-strip", floating_split_preserves_floating_and_strips_override_rrule);
  g_test_add_func ("/series-split/keeps-recurrence", keeps_recurrence);
  g_test_add_func ("/series-split/meetings-digest", meetings_digest);
#ifdef HAVE_SERIES_TEST_CACHE
  g_test_add_data_func ("/series-split/fixed-reminder-cutoff-after-moved-last-meeting", GUINT_TO_POINTER (0), fixed_reminder_cutoff_is_last_past_meeting);
  g_test_add_data_func ("/series-split/fixed-reminder-cutoff-skips-cancelled-meeting", GUINT_TO_POINTER (1), fixed_reminder_cutoff_is_last_past_meeting);
  g_test_add_data_func ("/series-split/fixed-reminder-cutoff-uses-duration", GUINT_TO_POINTER (2), fixed_reminder_cutoff_is_last_past_meeting);
  g_test_add_data_func ("/series-split/all-day-override-without-end-lasts-its-day", GINT_TO_POINTER (FALSE), all_day_override_without_end_lasts_its_day);
  g_test_add_data_func ("/series-split/all-day-override-ending-on-its-start-lasts-its-day", GINT_TO_POINTER (TRUE), all_day_override_without_end_lasts_its_day);
  g_test_add_data_func ("/series-split/later-fixed-reminder-only-on-past-override-stays", GUINT_TO_POINTER (0), later_fixed_reminder_is_never_lost);
  g_test_add_data_func ("/series-split/later-fixed-reminder-missing-from-opened-override-stays", GUINT_TO_POINTER (1), later_fixed_reminder_is_never_lost);
  g_test_add_func ("/series-split/fixed-reminder-without-past-meeting-keeps-old-rule", fixed_reminder_without_past_meeting);
  g_test_add_func ("/series-split/native-cache-partition-stored-remove", native_cache_partition_and_stored_remove);
#endif
  g_test_add_func ("/series-split/prepared-revision-metadata", revision_metadata_is_prepared_once);
  g_test_add_data_func ("/series-split/mixed-zone-exception-union", GUINT_TO_POINTER (0), mixed_zone_exceptions);
  g_test_add_data_func ("/series-split/mixed-zone-exception-move", GUINT_TO_POINTER (1), mixed_zone_exceptions);
  g_test_add_data_func ("/series-split/rdate-only-split", GUINT_TO_POINTER (0), inclusion_only_and_pre_rule_history);
  g_test_add_data_func ("/series-split/rdate-before-master-first", GUINT_TO_POINTER (1), inclusion_only_and_pre_rule_history);
  g_test_add_data_func ("/series-split/pre-rule-inclusion-history", GUINT_TO_POINTER (2), inclusion_only_and_pre_rule_history);
  g_test_add_data_func ("/series-split/excluded-prefix-whole-series", GUINT_TO_POINTER (0), excluded_prefix_is_whole_series);
  g_test_add_data_func ("/series-split/excluded-inclusion-whole-series", GUINT_TO_POINTER (1), excluded_prefix_is_whole_series);
  g_test_add_data_func ("/series-split/cancelled-prefix-keeps-history", GUINT_TO_POINTER (0), cancelled_prefix_keeps_history);
  g_test_add_data_func ("/series-split/cancelled-inclusion-keeps-history", GUINT_TO_POINTER (1), cancelled_prefix_keeps_history);
  g_test_add_data_func ("/series-split/expansion-budget", GUINT_TO_POINTER (0), reject_budget_period_and_extra_selection);
  g_test_add_data_func ("/series-split/rdate-period-rejected", GUINT_TO_POINTER (1), reject_budget_period_and_extra_selection);
  g_test_add_data_func ("/series-split/non-nominal-extra-selection-rejected", GUINT_TO_POINTER (2), reject_budget_period_and_extra_selection);
  g_test_add_data_func ("/series-split/moved-selected-anchor", GUINT_TO_POINTER (0), moved_selected_uses_chosen_anchor);
  g_test_add_data_func ("/series-split/moved-selected-explicit-title", GUINT_TO_POINTER (1), moved_selected_uses_chosen_anchor);
  g_test_add_func ("/series-split/fall-back-with-exdate", split_across_fall_back_with_exdate);
  g_test_add_func ("/series-split/timezone-change-keeps-history", split_with_timezone_change_keeps_history);
  g_test_add_func ("/series-split/all-day-exdate-and-rdate", all_day_split_keeps_exdate_and_rdate);
  g_test_add_func ("/series-split/utc-rdate-exdate-on-zoned-series", split_with_utc_rdate_and_exdate_on_zoned_series);
  g_test_add_data_func ("/series-split/weekly-dst-shift", GUINT_TO_POINTER (0), changed_future_cadence);
  g_test_add_data_func ("/series-split/all-day-duration-exclusion", GUINT_TO_POINTER (1), changed_future_cadence);
  g_test_add_data_func ("/series-split/monthly-new-anchor", GUINT_TO_POINTER (2), changed_future_cadence);
  g_test_add_data_func ("/series-split/yearly-new-anchor", GUINT_TO_POINTER (3), changed_future_cadence);
  g_test_add_data_func ("/series-split/daily-workweek", GUINT_TO_POINTER (4), changed_future_cadence);
  g_test_add_data_func ("/series-split/weekly-workweek", GUINT_TO_POINTER (5), changed_future_cadence);
  g_test_add_func ("/series-split/detached-cancelled-partition", detached_partition);
  g_test_add_func ("/series-split/future-master-invitee-edits", future_master_keeps_invitee_edits);
  g_test_add_func ("/series-split/future-master-reminder-edits", future_master_keeps_reminder_edits);
  g_test_add_data_func ("/series-split/fixed-time-reminder-unmoved", GINT_TO_POINTER (FALSE), fixed_time_reminder_needs_review);
  g_test_add_data_func ("/series-split/fixed-time-reminder-moved-rejected", GINT_TO_POINTER (TRUE), fixed_time_reminder_needs_review);
  g_test_add_func ("/series-split/fixed-time-reminder-zone-move-rejected", zone_move_with_fixed_time_reminder_is_rejected);
  g_test_add_func ("/series-split/fixed-time-reminder-same-instant-zone-change-rejected", same_instant_zone_change_with_fixed_time_reminder_is_rejected);
  g_test_add_func ("/series-split/fixed-time-reminder-fires-once", fixed_time_reminder_fires_once_after_split);
  g_test_add_func ("/series-split/acknowledged-fixed-time-reminder-is-a-copy", acknowledged_fixed_time_reminder_is_still_a_copy);
  g_test_add_func ("/series-split/removed-reminder-follows-inheritance", removed_reminder_follows_inheritance);
  g_test_add_data_func ("/series-split/changed-rule-subdaily-rejected", GUINT_TO_POINTER (0), changed_rule_is_validated);
  g_test_add_data_func ("/series-split/changed-rule-start-not-member-rejected", GUINT_TO_POINTER (1), changed_rule_is_validated);
  g_test_add_data_func ("/series-split/changed-rule-until-before-start-rejected", GUINT_TO_POINTER (2), changed_rule_is_validated);
  g_test_add_data_func ("/series-split/changed-rule-valid", GUINT_TO_POINTER (3), changed_rule_is_validated);
  g_test_add_func ("/series-split/move-past-until-rejected", move_past_until_is_rejected);
  g_test_add_data_func ("/series-split/date-until-split-on-last-day", GUINT_TO_POINTER (0), date_until_split_matches_eds);
  g_test_add_data_func ("/series-split/date-until-split-in-middle", GUINT_TO_POINTER (1), date_until_split_matches_eds);
  g_test_add_data_func ("/series-split/date-until-split-zone-morning", GUINT_TO_POINTER (2), date_until_split_matches_eds);
  g_test_add_data_func ("/series-split/date-until-split-zone-evening", GUINT_TO_POINTER (3), date_until_split_matches_eds);
  g_test_add_data_func ("/series-split/date-until-select-after-rejected", GINT_TO_POINTER (FALSE), after_date_until_is_rejected);
  g_test_add_data_func ("/series-split/date-until-move-after-rejected", GINT_TO_POINTER (TRUE), after_date_until_is_rejected);
  g_test_add_func ("/series-split/date-until-move-onto-last-day-allowed", move_onto_date_until_day_is_allowed);
  g_test_add_func ("/series-split/mixed-override-identity-rejected", mixed_override_identity_is_rejected);
  g_test_add_data_func ("/series-split/calendar-zone-union", GINT_TO_POINTER (FALSE), calendar_supplied_zone_split);
  g_test_add_data_func ("/series-split/calendar-zone-move", GINT_TO_POINTER (TRUE), calendar_supplied_zone_split);
  g_test_add_data_func ("/series-split/dst-gap-override-rejected", GUINT_TO_POINTER (0), moved_identity_in_dst_gap_is_rejected);
  g_test_add_data_func ("/series-split/dst-gap-exclusion-rejected", GUINT_TO_POINTER (1), moved_identity_in_dst_gap_is_rejected);
  g_test_add_func ("/series-split/organizer-change-rejected", organizer_change_is_rejected);
  g_test_add_func ("/series-split/invalid-new-participant-rejected", invalid_new_participant_is_rejected);
  g_test_add_func ("/series-split/override-participants-follow-delta", override_participants_follow_the_delta);
  g_test_add_func ("/series-split/inputs-not-modified", inputs_are_not_modified);
  g_test_add_data_func ("/series-split/stale-master-rejected", GUINT_TO_POINTER (0), reject_stale_and_unsupported);
  g_test_add_data_func ("/series-split/exrule-rejected", GUINT_TO_POINTER (1), reject_stale_and_unsupported);
  g_test_add_data_func ("/series-split/range-rejected", GUINT_TO_POINTER (2), reject_stale_and_unsupported);
  g_test_add_data_func ("/series-split/count-union", GUINT_TO_POINTER (0), unchanged_partition);
  g_test_add_data_func ("/series-split/until-union", GUINT_TO_POINTER (1), unchanged_partition);
  g_test_add_data_func ("/series-split/inclusions-exclusions-union", GUINT_TO_POINTER (2), unchanged_partition);
  g_test_add_data_func ("/series-split/first-whole-new-uid", GUINT_TO_POINTER (3), unchanged_partition);
  return g_test_run ();
}
