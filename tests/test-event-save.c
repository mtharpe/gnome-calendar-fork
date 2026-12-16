/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-event.h"
#include "gcal-conference-manager.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-conference-test-provider.h"
#include "gcal-event-save.h"
#include "gcal-series-test-backend.h"
#include <glib/gstdio.h>

/* One shared save path for the editor and the views: All Future Events on
 * the first meeting is the whole series; on a later meeting it splits. */
typedef struct
{
  char *dir, *path;
  GcalConferenceStore *store;
  GcalManager *calendar_manager;
  GcalConferenceManager *manager;
  GListStore *calendars, *sources;
  GcalCalendar *calendar;
  GcalConferenceConnection *connection;
  GcalConferenceProvider *provider;
  SeriesBackend *backend;
  GcalEvent *master;
} Fixture;

static void
done (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}

/* The whole-series conversion owns the alarm objects it copies. */
static GPtrArray *recorded_alarms;
static guint recorded_alarms_freed;

GPtrArray *__real_gcal_event_dup_alarms (GcalEvent *event);
GPtrArray *
__wrap_gcal_event_dup_alarms (GcalEvent *event)
{
  GPtrArray *alarms = __real_gcal_event_dup_alarms (event);

  for (guint i = 0; recorded_alarms && i < alarms->len; i++)
    g_ptr_array_add (recorded_alarms, g_ptr_array_index (alarms, i));

  return alarms;
}

void __real_e_cal_component_alarm_free (gpointer alarm);
void
__wrap_e_cal_component_alarm_free (gpointer alarm)
{
  for (guint i = 0; recorded_alarms && i < recorded_alarms->len; i++)
    {
      if (g_ptr_array_index (recorded_alarms, i) == alarm)
        {
          recorded_alarms_freed++;
          break;
        }
    }

  __real_e_cal_component_alarm_free (alarm);
}

static ECalComponentAlarm *
make_alarm (guint minutes)
{
  ICalDuration *duration = i_cal_duration_new_null_duration ();
  ECalComponentAlarmTrigger *trigger;
  ECalComponentAlarm *alarm;

  i_cal_duration_set_is_neg (duration, TRUE);
  i_cal_duration_set_minutes (duration, minutes);
  trigger = e_cal_component_alarm_trigger_new_relative (E_CAL_COMPONENT_ALARM_TRIGGER_RELATIVE_START, duration);
  g_clear_object (&duration);

  alarm = e_cal_component_alarm_new ();
  e_cal_component_alarm_take_trigger (alarm, trigger);
  e_cal_component_alarm_set_action (alarm, E_CAL_COMPONENT_ALARM_DISPLAY);

  return alarm;
}

static GAsyncResult *
wait_result (GAsyncResult **pending)
{
  while (!*pending)
    {
      if (gcal_test_calendar_transport.identity_task) gcal_test_calendar_complete_identity ("owner@example.org");
      g_main_context_iteration (NULL, TRUE);
    }
  return g_steal_pointer (pending);
}

static void
setup (Fixture *f, gconstpointer data)
{
  f->dir = g_dir_make_tmp ("calendar-event-save-XXXXXX", NULL);
  f->path = g_build_filename (f->dir, "operations.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  f->calendars = gcal_test_calendar_model_new ();
  f->calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  f->sources = g_list_store_new (E_TYPE_SOURCE);
  g_list_store_append (f->sources, gcal_calendar_get_source (f->calendar));
  f->backend = series_backend_new ();
  f->calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", f->backend, NULL);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager)), f->calendar);
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "zoom", "host", "issuer", "host@example.org", "Host", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, f->connection, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (f->connection), TRUE, NULL));
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Original series\r\nEND:VEVENT\r\n");
  f->master = gcal_event_new (f->calendar, component, NULL);
  /* The series owns one room, recorded like a confirmed earlier save. */
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->source_uid = g_strdup ("source"); seed->target_uid = g_strdup ("source");
  seed->event_uid = g_strdup ("series@example.org"); seed->recurrence_id = g_strdup (""); seed->account_key = g_strdup ("source:source");
  seed->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer", "series-room", "https://zoom.us/j/999", NULL);
  seed->resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  g_assert_true (gcal_conference_event_apply (f->master, seed->resource, NULL));
  seed->desired_ics = e_cal_component_get_as_string (gcal_event_get_component (f->master));
  g_assert_true (gcal_conference_store_commit_saved (f->store, seed, NULL));
  seed->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  series_backend_put (f->backend, gcal_event_get_component (f->master));
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
}

static void
teardown (Fixture *f, gconstpointer data)
{
  g_clear_object (&f->master); g_clear_object (&f->manager); g_clear_object (&f->calendar_manager);
  g_clear_object (&f->backend); g_clear_object (&f->provider); g_clear_object (&f->connection);
  g_clear_object (&f->calendar); g_clear_object (&f->sources); g_clear_object (&f->calendars); g_clear_object (&f->store);
  gcal_test_calendar_transport_clear ();
  g_unlink (f->path); g_rmdir (f->dir); g_free (f->path); g_free (f->dir);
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

static GcalConferenceOperation *
save_to (Fixture *f, GcalConferenceManager *manager, GcalEvent *original, GcalEvent *edited, GcalCalendar *target,
         GcalConferenceChoiceKind kind, GcalRecurrenceModType mod, gboolean *committed, GError **error)
{
  GcalConferenceChoice choice = { .kind = kind };
  GAsyncResult *pending = NULL;
  gcal_event_save_async (f->calendar_manager, manager, original, edited, target, &choice, mod, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_event_save_finish (result, committed, error);
}

static GcalConferenceOperation *
save (Fixture *f, GcalConferenceManager *manager, GcalEvent *original, GcalEvent *edited,
      GcalConferenceChoiceKind kind, GcalRecurrenceModType mod, gboolean *committed, GError **error)
{
  return save_to (f, manager, original, edited, f->calendar, kind, mod, committed, error);
}

static guint
owned_count (Fixture *f)
{
  g_autoptr (GPtrArray) owned = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_nonnull (owned);
  return owned->len;
}

static void
first_meeting_future_is_whole_series (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) first = occurrence_of (f, f->master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gcal_event_set_summary (edited, "Renamed series");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, first, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_nonnull (op); g_assert_true (committed);
  g_assert_cmpint (op->mod, ==, GCAL_RECURRENCE_MOD_ALL);
  g_assert_cmpstr (op->event_uid, ==, "series@example.org");
  g_assert_null (strstr (op->desired_ics, "RECURRENCE-ID"));
  g_assert_nonnull (strstr (op->desired_ics, "https://zoom.us/j/999"));
  /* Same event and room: no new UID, no new room, nothing deleted. */
  g_assert_cmpuint (owned_count (f), ==, 1);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (owned); g_assert_cmpstr (owned->remote_id, ==, "series-room");
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_ALL);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored)), ==, "Renamed series");
  g_assert_cmpuint (g_hash_table_size (f->backend->events), ==, 1);
}

static void
whole_series_conversion_releases_copied_alarms (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) first = occurrence_of (f, f->master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  g_autoptr (GcalConferenceOperation) op = NULL;
  gboolean committed = FALSE;
  g_autoptr (GError) error = NULL;
  ECalComponentAlarm *alarm;

  alarm = make_alarm (10);
  gcal_event_add_alarm (edited, alarm);
  e_cal_component_alarm_free (alarm);

  recorded_alarms = g_ptr_array_new ();
  recorded_alarms_freed = 0;

  op = save (f, f->manager, first, edited, GCAL_CONFERENCE_CHOICE_KEEP,
             GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error);
  g_assert_nonnull (op);
  g_assert_true (committed);

  /* The template copies the alarms; the source list's elements are ours. */
  g_assert_cmpuint (recorded_alarms->len, >, 0);
  g_assert_cmpuint (recorded_alarms_freed, ==, recorded_alarms->len);

  g_clear_pointer (&recorded_alarms, g_ptr_array_unref);
}

static void
later_meeting_future_splits (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) later = occurrence_of (f, f->master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, later, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_nonnull (op); g_assert_true (committed);
  g_assert_true (op->split_series);
  g_assert_nonnull (op->saved_event_uid);
  g_assert_cmpstr (op->saved_event_uid, !=, "series@example.org");
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (past); g_assert_cmpstr (past->remote_id, ==, "series-room");
}

/* The first RID was moved a week later. Its displayed start is after the
 * series start, but by recurrence identity it is still the first meeting. */
static void
first_meeting_is_moved_exception (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) moved = e_cal_component_clone (gcal_event_get_component (f->master));
  ICalComponent *ical = e_cal_component_get_icalcomponent (moved);
  ICalProperty *rule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
  i_cal_component_remove_property (ical, rule); g_object_unref (rule);
  ICalTime *rid = i_cal_time_new_from_string ("20261102T120000Z");
  i_cal_component_add_property (ical, i_cal_property_new_recurrenceid (rid)); g_object_unref (rid);
  ICalTime *start = i_cal_time_new_from_string ("20261109T120000Z"), *end = i_cal_time_new_from_string ("20261109T121500Z");
  i_cal_component_set_dtstart (ical, start); i_cal_component_set_dtend (ical, end);
  g_object_unref (start); g_object_unref (end);
  i_cal_component_set_summary (ical, "Moved first meeting");
  series_backend_put (f->backend, moved);
  g_autoptr (GcalEvent) first = gcal_event_new (f->calendar, moved, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gcal_event_set_summary (edited, "Renamed series");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, first, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_nonnull (op); g_assert_true (committed);
  g_assert_cmpint (op->mod, ==, GCAL_RECURRENCE_MOD_ALL);
  g_assert_cmpstr (op->event_uid, ==, "series@example.org");
  g_assert_null (strstr (op->desired_ics, "RECURRENCE-ID"));
  g_assert_cmpuint (owned_count (f), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored)), ==, "Renamed series");
  /* The series keeps its own start; the exception's later date is not applied to it. */
  ICalTime *series_start = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (stored));
  g_autofree char *start_text = i_cal_time_as_ical_string (series_start); g_object_unref (series_start);
  g_assert_cmpstr (start_text, ==, "20261102T120000Z");
}

static GcalEvent *
plain_series (Fixture *f)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  return gcal_event_new (f->calendar, component, NULL);
}

/* The stored series changed elsewhere after the event was opened: the save
 * stops with a conflict before writing anything, so the editor keeps the edit.
 * Mode 1 is a plain series without conferencing, where nothing else checks. */
static void
series_changed_while_asking (Fixture *f, gconstpointer data)
{
  gboolean plain = GPOINTER_TO_INT (data);
  g_autoptr (GcalEvent) master = plain ? plain_series (f) : g_object_ref (f->master);
  g_autoptr (GcalEvent) first = occurrence_of (f, master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gcal_event_set_summary (edited, "Renamed series");
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, plain ? "plain@example.org|" : "series@example.org|");
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (stored), "Changed elsewhere");
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, plain ? NULL : f->manager, first, edited,
    plain ? GCAL_CONFERENCE_CHOICE_NONE : GCAL_CONFERENCE_CHOICE_KEEP, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_null (op); g_assert_false (committed);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored)), ==, "Changed elsewhere");
}

/* Without conferencing the calendar write backend saves directly, with the
 * chosen scope, and SEQUENCE is settled once. Mode 1 opens the first meeting:
 * with no room involved, it stays a native All Future Events save. */
static void
plain_without_conference_manager (Fixture *f, gconstpointer data)
{
  gboolean first = GPOINTER_TO_INT (data);
  g_autoptr (GcalEvent) master = plain_series (f);
  g_autoptr (GcalEvent) occurrence = first ? occurrence_of (f, master, "20261102T120000Z", "20261102T121500Z")
                                           : occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (occurrence);
  gcal_event_set_location (edited, "Room 2");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, occurrence, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_null (op); g_assert_true (committed);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_kind, ==, GCAL_CALENDAR_WRITE_UPDATE);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, first ? "plain@example.org|20261102T120000Z" : "plain@example.org|20261116T120000Z");
  g_assert_nonnull (stored);
  g_assert_cmpint (e_cal_component_get_sequence (stored), ==, 1);
  g_assert_cmpstr (i_cal_component_get_location (e_cal_component_get_icalcomponent (stored)), ==, "Room 2");
  g_assert_true (e_cal_component_is_instance (stored));
  /* The original edit is not changed by the shared save. */
  g_assert_cmpint (e_cal_component_get_sequence (gcal_event_get_component (edited)), <=, 0);
}

/* A plain monthly series opened at its first meeting and moved one day:
 * shapes the interim whole-series shifter refuses still save natively when no
 * room is involved. Mode 0 has no conference manager; mode 1 has one, but the
 * series owns no room. */
static void
plain_monthly_first_meeting_is_native (Fixture *f, gconstpointer data)
{
  gboolean with_manager = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:monthly@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=MONTHLY;BYMONTHDAY=2;COUNT=4\r\nSUMMARY:Monthly\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) first = occurrence_of (f, master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  g_autoptr (GDateTime) start = g_date_time_new_utc (2026, 11, 3, 12, 0, 0), end = g_date_time_new_utc (2026, 11, 3, 12, 15, 0);
  gcal_event_set_date_start (edited, start); gcal_event_set_date_end (edited, end);
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, with_manager ? f->manager : NULL, first, edited,
    with_manager ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  if (with_manager) { g_assert_nonnull (op); g_assert_cmpint (op->mod, ==, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE); }
  else g_assert_null (op);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  g_assert_true (g_hash_table_contains (f->backend->events, "monthly@example.org|20261102T120000Z"));
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
}

static ICalTimezone *
builtin_zone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  return i_cal_timezone_get_builtin_timezone (tzid);
}

/* The generator EReminderWatcher uses for every calendar object. */
static guint
reminders_at (ECalComponent *event, const char *at)
{
  ICalTime *start = i_cal_time_new_from_string ("20261101T000000Z"), *end = i_cal_time_new_from_string ("20261201T000000Z");
  ICalTime *trigger = i_cal_time_new_from_string (at);
  ECalComponentAlarmAction omit[] = { -1 };
  ECalComponentAlarms *alarms = e_cal_util_generate_alarms_for_comp (event, i_cal_time_as_timet (start), i_cal_time_as_timet (end),
    omit, builtin_zone, NULL, i_cal_timezone_get_utc_timezone ());
  guint count = 0;
  for (GSList *l = alarms ? e_cal_component_alarms_get_instances (alarms) : NULL; l; l = l->next)
    if (e_cal_component_alarm_instance_get_time (l->data) == i_cal_time_as_timet (trigger)) count++;
  g_clear_pointer (&alarms, e_cal_component_alarms_free);
  g_object_unref (start); g_object_unref (end); g_object_unref (trigger);
  return count;
}

/* EDS's own THIS_AND_FUTURE modify (e-cal-meta-backend.c, e-cal-backend-file.c):
 * the future series is split from the saved occurrence, the master is
 * truncated in place. Returns how often the fixed-time reminder then fires. */
static guint
native_split_reminders (ECalComponent *master, ECalComponent *saved, ECalComponent **out_future)
{
  ICalComponent *icomp = i_cal_component_clone (e_cal_component_get_icalcomponent (saved));
  ICalTime *rid = i_cal_component_get_recurrenceid (icomp);
  ICalProperty *property = i_cal_component_get_first_property (icomp, I_CAL_RECURRENCEID_PROPERTY);
  i_cal_component_remove_property (icomp, property); g_object_unref (property);
  ICalTime *master_start = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (master));
  ICalComponent *split = e_cal_util_split_at_instance_ex (icomp, rid, master_start, builtin_zone, NULL);
  g_assert_nonnull (split);
  i_cal_component_set_uid (split, "native-future@example.org");
  g_autoptr (ECalComponent) past = e_cal_component_clone (master);
  e_cal_util_remove_instances_ex (e_cal_component_get_icalcomponent (past), rid, E_CAL_OBJ_MOD_THIS_AND_FUTURE, builtin_zone, NULL);
  *out_future = e_cal_component_new_from_icalcomponent (split);
  guint fired = reminders_at (past, "20261101T090000Z") + reminders_at (*out_future, "20261101T090000Z");
  g_object_unref (icomp); g_object_unref (rid); g_object_unref (master_start);
  return fired;
}

/* A series without a room splits natively in EDS. A fixed-time reminder fires
 * once per calendar object, so the copy the edited meeting carries into the
 * new series would fire a second time. The past series keeps it; reminders
 * relative to each meeting still reach the future series. Mode 1 runs the
 * save through the conference manager (the series owns no room). */
static void
plain_split_fixed_reminder_fires_once (Fixture *f, gconstpointer data)
{
  gboolean with_manager = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:reminded@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Reminded series\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Fixed\r\nTRIGGER;VALUE=DATE-TIME:20261101T090000Z\r\nX-EVOLUTION-ALARM-UID:fixed\r\nEND:VALARM\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Before\r\nTRIGGER:-PT10M\r\nX-EVOLUTION-ALARM-UID:before\r\nEND:VALARM\r\n"
    "END:VEVENT\r\n");
  series_backend_put (f->backend, component);
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_assert_cmpuint (reminders_at (component, "20261101T090000Z"), ==, 1);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, with_manager ? f->manager : NULL, later, edited,
    with_manager ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_mod, ==, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  ECalComponent *saved = g_hash_table_lookup (f->backend->events, "reminded@example.org|20261116T120000Z");
  g_assert_nonnull (saved);
  g_autoptr (ECalComponent) future = NULL;
  g_assert_cmpuint (native_split_reminders (component, saved, &future), ==, 1);
  g_autofree char *text = e_cal_component_get_as_string (future);
  g_assert_nonnull (strstr (text, "TRIGGER:-PT10M"));
  g_assert_null (strstr (text, "DESCRIPTION:Fixed"));
  /* The caller's edit is untouched. */
  g_autofree char *caller = e_cal_component_get_as_string (gcal_event_get_component (edited));
  g_assert_nonnull (strstr (caller, "DESCRIPTION:Fixed"));
}

/* Fixed-time reminders: Early and Edge (exactly when the last past meeting
 * ends) belong to the past series, Gap (before the first new meeting) and
 * Late to the new one (#8). */
static const char *reminded_series =
  "BEGIN:VEVENT\r\nUID:reminded@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\n"
  "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Reminded series\r\n"
  "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Early\r\nTRIGGER;VALUE=DATE-TIME:20261101T090000Z\r\nX-EVOLUTION-ALARM-UID:early\r\nEND:VALARM\r\n"
  "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Edge\r\nTRIGGER;VALUE=DATE-TIME:20261109T121500Z\r\nX-EVOLUTION-ALARM-UID:edge\r\nEND:VALARM\r\n"
  "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Gap\r\nTRIGGER;VALUE=DATE-TIME:20261110T090000Z\r\nX-EVOLUTION-ALARM-UID:gap\r\nEND:VALARM\r\n"
  "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Late\r\nTRIGGER;VALUE=DATE-TIME:20261120T090000Z\r\nX-EVOLUTION-ALARM-UID:late\r\nEND:VALARM\r\n"
  "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Before\r\nTRIGGER:-PT10M\r\nX-EVOLUTION-ALARM-UID:before\r\nEND:VALARM\r\n"
  "END:VEVENT\r\n";

/* How often EDS's generator fires a reminder at @at, over every stored object. */
static guint
stored_reminders_at (Fixture *f, const char *at)
{
  guint count = 0; GHashTableIter iter; gpointer value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, NULL, &value)) count += reminders_at (value, at);
  return count;
}

static gboolean
carries (Fixture *f, const char *key, const char *description)
{
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, key);
  g_assert_nonnull (stored);
  g_autofree char *text = e_cal_component_get_as_string (stored);
  g_autofree char *needle = g_strdup_printf ("DESCRIPTION:%s\r\n", description);
  return strstr (text, needle) != NULL;
}

/* The user replaces the Late reminder in the edited meeting. */
static void
replace_late_reminder (GcalEvent *edited)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (edited));
  for (ICalComponent *alarm = i_cal_component_get_first_component (ical, I_CAL_VALARM_COMPONENT); alarm; )
    {
      ICalComponent *next = i_cal_component_get_next_component (ical, I_CAL_VALARM_COMPONENT);
      if (!g_strcmp0 (i_cal_component_get_description (alarm), "Late")) i_cal_component_remove_component (ical, alarm);
      g_object_unref (alarm);
      alarm = next;
    }
  i_cal_component_take_component (ical, i_cal_component_new_from_string (
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Replaced\r\nTRIGGER;VALUE=DATE-TIME:20261120T100000Z\r\nEND:VALARM\r\n"));
}

/* A native split from a later meeting: each fixed-time reminder fires once,
 * from the series it belongs to, and the replaced one never. Mode 1 loses the
 * second write that removes the moved reminders from the past series: the
 * save still succeeds and a reminder may fire twice, but none is lost. */
static void
native_split_moves_later_fixed_reminders (Fixture *f, gconstpointer data)
{
  gboolean lost = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (reminded_series);
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  if (lost)
    {
      f->backend->fail_at = 2;
      g_test_expect_message ("GcalEventSave", G_LOG_LEVEL_MESSAGE, "A fixed-time reminder stays on the past series too*");
    }
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  replace_late_reminder (edited);
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, later, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_test_assert_expected_messages ();
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_true (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_assert_cmpuint (f->backend->online_only, ==, 2);
  g_assert_cmpuint (stored_reminders_at (f, "20261101T090000Z"), ==, 1);
  g_assert_cmpuint (stored_reminders_at (f, "20261109T121500Z"), ==, 1);
  g_assert_cmpuint (stored_reminders_at (f, "20261120T100000Z"), ==, 1);
  g_assert_true (carries (f, "reminded@example.org|", "Early"));
  g_assert_true (carries (f, "reminded@example.org|", "Edge"));
  g_assert_true (carries (f, "native-future@example.org|", "Gap"));
  g_assert_true (carries (f, "native-future@example.org|", "Replaced"));
  g_assert_true (carries (f, "native-future@example.org|", "Before"));
  g_assert_false (carries (f, "native-future@example.org|", "Early"));
  g_assert_false (carries (f, "native-future@example.org|", "Edge"));
  if (lost)
    {
      g_assert_cmpuint (stored_reminders_at (f, "20261110T090000Z"), ==, 2);
      g_assert_true (carries (f, "reminded@example.org|", "Late"));
    }
  else
    {
      g_assert_cmpuint (stored_reminders_at (f, "20261110T090000Z"), ==, 1);
      g_assert_cmpuint (stored_reminders_at (f, "20261120T090000Z"), ==, 0);
      g_assert_false (carries (f, "reminded@example.org|", "Gap"));
      g_assert_false (carries (f, "reminded@example.org|", "Late"));
      g_assert_true (carries (f, "reminded@example.org|", "Before"));
    }
}

/* A native split where the new series does not carry a later fixed-time
 * reminder: it stays on the past series and still fires once (review I1).
 * Mode 0: the opened Nov 16 meeting is a stored override without the
 * master's Gap and Late. Mode 1: Solo is only on the stored Nov 9 past
 * override. */
static void
native_split_keeps_reminder_the_future_lacks (Fixture *f, gconstpointer data)
{
  gboolean past_override = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (reminded_series);
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) occurrence = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (occurrence));
  for (ICalComponent *alarm; (alarm = i_cal_component_get_first_component (ical, I_CAL_VALARM_COMPONENT)); )
    { i_cal_component_remove_component (ical, alarm); g_object_unref (alarm); }
  if (past_override)
    {
      g_autoptr (GcalEvent) earlier = occurrence_of (f, master, "20261109T120000Z", "20261109T121500Z");
      ICalComponent *past = e_cal_component_get_icalcomponent (gcal_event_get_component (earlier));
      for (ICalComponent *alarm; (alarm = i_cal_component_get_first_component (past, I_CAL_VALARM_COMPONENT)); )
        { i_cal_component_remove_component (past, alarm); g_object_unref (alarm); }
      i_cal_component_take_component (past, i_cal_component_new_from_string (
        "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Solo\r\nTRIGGER;VALUE=DATE-TIME:20261120T080000Z\r\nX-EVOLUTION-ALARM-UID:solo\r\nEND:VALARM\r\n"));
      series_backend_put (f->backend, gcal_event_get_component (earlier));
      g_clear_object (&occurrence);
      occurrence = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
    }
  else
    series_backend_put (f->backend, gcal_event_get_component (occurrence));
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (occurrence);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, occurrence, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_true (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
  if (past_override)
    {
      g_assert_cmpuint (stored_reminders_at (f, "20261120T080000Z"), ==, 1);
      g_assert_true (carries (f, "reminded@example.org|20261109T120000Z", "Solo"));
    }
  else
    {
      g_assert_cmpuint (stored_reminders_at (f, "20261110T090000Z"), ==, 1);
      g_assert_cmpuint (stored_reminders_at (f, "20261120T090000Z"), ==, 1);
      g_assert_true (carries (f, "reminded@example.org|", "Late"));
    }
}

/* The past master changes elsewhere after it was read for the second write:
 * that change is kept, and the moved reminder is left on the past too, so it
 * may fire twice but nothing is lost or overwritten (review L4). */
static void
native_split_second_write_keeps_outside_change (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (reminded_series);
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->change_after_lookup = 2; /* 1: the save's own read; 2: the read for the second write */
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  g_test_expect_message ("GcalEventSave", G_LOG_LEVEL_MESSAGE, "*changed elsewhere*");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, later, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_test_assert_expected_messages ();
  g_assert_no_error (error); g_assert_true (committed);
  ECalComponent *past = g_hash_table_lookup (f->backend->events, "reminded@example.org|");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (past)), ==, "Changed elsewhere");
  g_assert_true (carries (f, "reminded@example.org|", "Late"));
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (f->backend->online_only, ==, 1);
}

/* #25: the calendar goes offline right after the split. The rewrite of the
 * past series is refused, not queued: the save succeeds and every reminder
 * stays on the past series too (fires twice, none lost). */
static void
native_split_offline_keeps_reminders (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (reminded_series);
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->offline_after_write = 1;
  g_test_expect_message ("GcalEventSave", G_LOG_LEVEL_MESSAGE, "The calendar went offline after the split*");
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  replace_late_reminder (edited);
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, later, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_test_assert_expected_messages ();
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_true (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (f->backend->online_only, ==, 2);
  g_assert_true (carries (f, "reminded@example.org|", "Late"));
  g_assert_true (carries (f, "reminded@example.org|", "Gap"));
  g_assert_cmpuint (stored_reminders_at (f, "20261110T090000Z"), ==, 2);
  g_assert_true (carries (f, "reminded@example.org|", "Early"));
  g_assert_true (carries (f, "reminded@example.org|", "Edge"));
  g_assert_true (carries (f, "native-future@example.org|", "Gap"));
  g_assert_true (carries (f, "native-future@example.org|", "Replaced"));
  g_assert_true (carries (f, "native-future@example.org|", "Before"));
  g_assert_false (carries (f, "native-future@example.org|", "Early"));
  g_assert_false (carries (f, "native-future@example.org|", "Edge"));
}

/* The zone EDS expands floating times in, as on the user's device. */
static ICalTimezone *meetings_zone;

static gboolean
collect_stored_meeting (ICalComponent *component, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  ICalTime *utc = i_cal_time_convert_to_zone (start, i_cal_timezone_get_utc_timezone ());
  g_autofree char *at = i_cal_time_as_ical_string (utc);
  g_object_unref (utc);
  GHashTable *meetings = data;
  g_autofree char *key = g_strdup_printf ("%s %s", i_cal_component_get_uid (component), at);
  /* Count duplicates: a meeting shown by two series appears twice. */
  if (g_hash_table_contains (meetings, key)) g_hash_table_insert (meetings, g_strdup_printf ("%s again", key), NULL);
  g_hash_table_add (meetings, g_steal_pointer (&key));
  return TRUE;
}

/* "UID start" for every meeting EDS expands from the stored series of this
 * test (the old UID and the native split's new one). */
static GHashTable *
stored_meetings (Fixture *f)
{
  GHashTable *meetings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  ICalTime *from = i_cal_time_new_from_string ("20260101T000000Z"), *to = i_cal_time_new_from_string ("20280101T000000Z");
  GHashTableIter iter; gpointer value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      const char *uid = e_cal_component_get_uid (value);
      if (g_strcmp0 (uid, "until@example.org") && g_strcmp0 (uid, "native-future@example.org")) continue;
      g_assert_false (e_cal_component_is_instance (value));
      g_assert_true (e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (value), from, to,
        collect_stored_meeting, meetings, builtin_zone, NULL, meetings_zone ? meetings_zone : i_cal_timezone_get_utc_timezone (), NULL, NULL));
    }
  g_object_unref (from); g_object_unref (to);
  return meetings;
}

static void
replace_line (ECalComponent *component, const char *line)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  ICalProperty *replacement = i_cal_property_new_from_string (line);
  g_assert_nonnull (replacement);
  ICalProperty *old = i_cal_component_get_first_property (ical, i_cal_property_isa (replacement));
  if (old) { i_cal_component_remove_property (ical, old); g_object_unref (old); }
  i_cal_component_take_property (ical, replacement);
}

typedef struct
{
  const char *start, *end, *rid, *at_start, *at_end;
  const char *meetings[4];   /* UTC starts, in order */
  guint kept;                /* how many stay on the old UID */
  guint fail_at;             /* a lost write, as a crash before it */
  guint writes;              /* expected writes */
  gboolean reminder;         /* add a later fixed-time reminder (#8) */
  const char *device_zone;   /* the zone EDS expands floating times in */
  const char *until;         /* expected stored UNTIL text, if checked */
  const char *until_day;     /* the series' DATE UNTIL, when not Nov 23 */
} UntilCase;

/* Weekly series without a room, UNTIL a DATE, saved from a later meeting with
 * EDS's native All Future Events (#12). EDS truncates by iterating the raw
 * rule, so on the UNTIL day it kept the DATE UNTIL and the last meeting
 * showed in both series. The app first stores the UNTIL as the end of the
 * UNTIL day, and only for a split on that day. A lost write stands for a
 * crash before it: the stored series must still show each meeting once. */
static const UntilCase until_cases[] = {
  /* 0: on the UNTIL day, UTC */
  { "DTSTART:20261102T120000Z", "DTEND:20261102T121500Z", "20261123T120000Z", "DTSTART:20261123T120000Z", "DTEND:20261123T121500Z",
    { "20261102T120000Z", "20261109T120000Z", "20261116T120000Z", "20261123T120000Z" }, 3, 0, 2 },
  /* 1: in the middle: EDS truncates correctly, no extra write */
  { "DTSTART:20261102T120000Z", "DTEND:20261102T121500Z", "20261116T120000Z", "DTSTART:20261116T120000Z", "DTEND:20261116T121500Z",
    { "20261102T120000Z", "20261109T120000Z", "20261116T120000Z", "20261123T120000Z" }, 2, 0, 1 },
  /* 2: New York at 22:00, 03:00Z the next day */
  { "DTSTART;TZID=America/New_York:20261102T220000", "DTEND;TZID=America/New_York:20261102T230000", "20261124T030000Z",
    "DTSTART;TZID=America/New_York:20261123T220000", "DTEND;TZID=America/New_York:20261123T230000",
    { "20261103T030000Z", "20261110T030000Z", "20261117T030000Z", "20261124T030000Z" }, 3, 0, 2 },
  /* 3: Berlin at 00:30, 23:30Z the day before */
  { "DTSTART;TZID=Europe/Berlin:20261102T003000", "DTEND;TZID=Europe/Berlin:20261102T013000", "20261122T233000Z",
    "DTSTART;TZID=Europe/Berlin:20261123T003000", "DTEND;TZID=Europe/Berlin:20261123T013000",
    { "20261101T233000Z", "20261108T233000Z", "20261115T233000Z", "20261122T233000Z" }, 3, 0, 2 },
  /* 4: as 0, the split lost after the rewrite; the UNTIL is UTC, with its Z */
  { "DTSTART:20261102T120000Z", "DTEND:20261102T121500Z", "20261123T120000Z", "DTSTART:20261123T120000Z", "DTEND:20261123T121500Z",
    { "20261102T120000Z", "20261109T120000Z", "20261116T120000Z", "20261123T120000Z" }, 4, 2, 2, FALSE, NULL, "UNTIL=20261123T235959Z\r\n" },
  /* 5: as 0, with a later fixed-time reminder #8 moves */
  { "DTSTART:20261102T120000Z", "DTEND:20261102T121500Z", "20261123T120000Z", "DTSTART:20261123T120000Z", "DTEND:20261123T121500Z",
    { "20261102T120000Z", "20261109T120000Z", "20261116T120000Z", "20261123T120000Z" }, 3, 0, 3, TRUE },
  /* 6: as 2, the split lost after the rewrite; Nov 23 23:59:59 EST in UTC */
  { "DTSTART;TZID=America/New_York:20261102T220000", "DTEND;TZID=America/New_York:20261102T230000", "20261124T030000Z",
    "DTSTART;TZID=America/New_York:20261123T220000", "DTEND;TZID=America/New_York:20261123T230000",
    { "20261103T030000Z", "20261110T030000Z", "20261117T030000Z", "20261124T030000Z" }, 4, 2, 2, FALSE, NULL, "UNTIL=20261124T045959Z\r\n" },
  /* 7: Santiago at 23:30 on Sat Sep 5: the next midnight does not exist */
  { "DTSTART;TZID=America/Santiago:20260815T233000", "DTEND;TZID=America/Santiago:20260815T235000", "20260906T033000Z",
    "DTSTART;TZID=America/Santiago:20260905T233000", "DTEND;TZID=America/Santiago:20260905T235000",
    { "20260816T033000Z", "20260823T033000Z", "20260830T033000Z", "20260906T033000Z" }, 4, 2, 2 },
  /* 8: Havana at 23:30 on Sat Mar 7: the next midnight does not exist */
  { "DTSTART;TZID=America/Havana:20260214T233000", "DTEND;TZID=America/Havana:20260214T235000", "20260308T043000Z",
    "DTSTART;TZID=America/Havana:20260307T233000", "DTEND;TZID=America/Havana:20260307T235000",
    { "20260215T043000Z", "20260222T043000Z", "20260301T043000Z", "20260308T043000Z" }, 4, 2, 2 },
  /* 9: a floating 20:00 series on a Honolulu device keeps a floating UNTIL.
   * The opened meeting is projected with the client's default zone (UTC). */
  { "DTSTART:20261102T200000", "DTEND:20261102T201500", "20261123T200000Z", "DTSTART:20261123T200000Z", "DTEND:20261123T201500Z",
    { "20261103T060000Z", "20261110T060000Z", "20261117T060000Z", "20261124T060000Z" }, 4, 2, 2, FALSE, "Pacific/Honolulu",
    "UNTIL=20261123T235959\r\n" },
  /* 10: the rewrite itself lost: the save stops before the split */
  { "DTSTART:20261102T120000Z", "DTEND:20261102T121500Z", "20261123T120000Z", "DTSTART:20261123T120000Z", "DTEND:20261123T121500Z",
    { "20261102T120000Z", "20261109T120000Z", "20261116T120000Z", "20261123T120000Z" }, 4, 1, 1 },
  /* 11: Mondays 22:00 New York, UNTIL Tue Nov 24, split Mon Nov 23: its UTC
   * RID (as EDS generates it) is on the UNTIL day though its local date is
   * not, and EDS's raw truncation misses it (review N0) */
  { "DTSTART;TZID=America/New_York:20261102T220000", "DTEND;TZID=America/New_York:20261102T230000", "20261124T030000Z",
    "DTSTART;TZID=America/New_York:20261123T220000", "DTEND;TZID=America/New_York:20261123T230000",
    { "20261103T030000Z", "20261110T030000Z", "20261117T030000Z", "20261124T030000Z" }, 3, 0, 2, FALSE, NULL, NULL, "20261124" },
  /* 12: as 11 with the RID sent in its TZID form */
  { "DTSTART;TZID=America/New_York:20261102T220000", "DTEND;TZID=America/New_York:20261102T230000", "TZID=America/New_York:20261123T220000",
    "DTSTART;TZID=America/New_York:20261123T220000", "DTEND;TZID=America/New_York:20261123T230000",
    { "20261103T030000Z", "20261110T030000Z", "20261117T030000Z", "20261124T030000Z" }, 3, 0, 2, FALSE, NULL, NULL, "20261124" },
  /* 13: as 3 with the RID sent in its TZID form: only its local date, Nov 23,
   * is past the UNTIL for EDS's raw truncation (its UTC form is Nov 22) */
  { "DTSTART;TZID=Europe/Berlin:20261102T003000", "DTEND;TZID=Europe/Berlin:20261102T013000", "TZID=Europe/Berlin:20261123T003000",
    "DTSTART;TZID=Europe/Berlin:20261123T003000", "DTEND;TZID=Europe/Berlin:20261123T013000",
    { "20261101T233000Z", "20261108T233000Z", "20261115T233000Z", "20261122T233000Z" }, 3, 0, 2 },
};

static void
native_date_until_split_shows_each_meeting_once (Fixture *f, gconstpointer data)
{
  const UntilCase *c = &until_cases[GPOINTER_TO_UINT (data)];
  meetings_zone = c->device_zone ? i_cal_timezone_get_builtin_timezone (c->device_zone) : NULL;
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:until@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\n"
    "RRULE:FREQ=WEEKLY;UNTIL=20261123\r\nSUMMARY:Until series\r\nEND:VEVENT\r\n");
  replace_line (component, c->start); replace_line (component, c->end);
  if (c->until_day)
    {
      g_autofree char *rule = g_strdup_printf ("RRULE:FREQ=WEEKLY;UNTIL=%s", c->until_day);
      replace_line (component, rule);
    }
  if (g_str_has_suffix (c->start, "0815T233000")) replace_line (component, "RRULE:FREQ=WEEKLY;UNTIL=20260905");
  if (g_str_has_suffix (c->start, "0214T233000")) replace_line (component, "RRULE:FREQ=WEEKLY;UNTIL=20260307");
  if (c->reminder)
    i_cal_component_take_component (e_cal_component_get_icalcomponent (component), i_cal_component_new_from_string (
      "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Late\r\nTRIGGER;VALUE=DATE-TIME:20261123T090000Z\r\nX-EVOLUTION-ALARM-UID:late\r\nEND:VALARM\r\n"));
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->fail_at = c->fail_at;
  g_autoptr (GHashTable) original = stored_meetings (f);
  g_assert_cmpuint (g_hash_table_size (original), ==, 4);
  for (guint i = 0; i < 4; i++)
    {
      g_autofree char *key = g_strdup_printf ("until@example.org %s", c->meetings[i]);
      g_assert_true (g_hash_table_contains (original, key));
    }
  g_autoptr (ECalComponent) occurrence = e_cal_component_clone (component);
  g_autofree char *rid_line = g_strdup_printf (g_str_has_prefix (c->rid, "TZID=") ? "RECURRENCE-ID;%s" : "RECURRENCE-ID:%s", c->rid);
  replace_line (occurrence, rid_line); replace_line (occurrence, c->at_start); replace_line (occurrence, c->at_end);
  g_autoptr (GcalEvent) later = gcal_event_new (f->calendar, occurrence, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, later, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  if (c->fail_at) { g_assert_nonnull (error); g_assert_false (committed); }
  else { g_assert_no_error (error); g_assert_true (committed); }
  /* Each meeting once, before the write count: the meeting set is what a
   * wrong truncation check breaks. */
  g_autoptr (GHashTable) after = stored_meetings (f);
  g_assert_cmpuint (g_hash_table_size (after), ==, 4);
  for (guint i = 0; i < 4; i++)
    {
      g_autofree char *key = g_strdup_printf ("%s %s", i < c->kept ? "until@example.org" : "native-future@example.org", c->meetings[i]);
      g_assert_true (g_hash_table_contains (after, key));
    }
  g_assert_cmpuint (f->backend->writes, ==, c->writes);
  if (c->until)
    {
      g_autofree char *stored = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, "until@example.org|"));
      g_assert_nonnull (strstr (stored, c->until));
    }
  if (c->reminder)
    {
      g_assert_cmpuint (stored_reminders_at (f, "20261123T090000Z"), ==, 1);
      g_assert_true (carries (f, "native-future@example.org|", "Late"));
    }
}

/* From the first meeting EDS saves the series in place: no second object
 * exists, so the fixed-time reminder stays. */
static void
plain_first_meeting_keeps_fixed_reminder (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:reminded@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Reminded series\r\n"
    "BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Fixed\r\nTRIGGER;VALUE=DATE-TIME:20261101T090000Z\r\nX-EVOLUTION-ALARM-UID:fixed\r\nEND:VALARM\r\n"
    "END:VEVENT\r\n");
  series_backend_put (f->backend, component);
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) first = occurrence_of (f, master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gcal_event_set_summary (edited, "Renamed series");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, NULL, first, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  ECalComponent *saved = g_hash_table_lookup (f->backend->events, "reminded@example.org|20261102T120000Z");
  g_assert_nonnull (saved);
  g_autofree char *text = e_cal_component_get_as_string (saved);
  g_assert_nonnull (strstr (text, "DESCRIPTION:Fixed"));
}

static void
whole_series_with_override_is_rejected (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) moved = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "RECURRENCE-ID:20261116T120000Z\r\nDTSTART:20261116T130000Z\r\nDTEND:20261116T131500Z\r\n"
    "SUMMARY:Original series\r\nEND:VEVENT\r\n");
  g_assert_nonnull (moved);
  series_backend_put (f->backend, moved);

  g_autoptr (GcalEvent) first = occurrence_of (f, f->master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gcal_event_set_summary (edited, "Renamed series");
  gboolean committed = FALSE;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, first, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);

  /* The whole-series conversion cannot carry the detached override forward. */
  g_assert_null (op);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES);
  g_assert_false (committed);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}

/* #20: a plain "this and future" change is not sent while the calendar
 * cannot reach its server (EDS would queue it and replay it over whatever
 * changed meanwhile): nothing is saved, nothing stays pending, and the same
 * edit saves once the calendar is back. @data: with the conference journal. */
static void
plain_split_waits_offline (Fixture *f, gconstpointer data)
{
  gboolean journal = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) refused = save (f, journal ? f->manager : NULL, later, edited,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_nonnull (strstr (error->message, "was not saved"));
  g_assert_null (refused); g_assert_false (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_false (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_clear_error (&error);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) op = save (f, journal ? f->manager : NULL, later, edited,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 2);
  g_assert_true (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
}

/* #22: a change to one meeting or to the whole series is not sent either
 * while the calendar cannot reach its server: EDS would replay it over
 * whatever changed meanwhile. Nothing is saved or pending, the save says
 * which change waits, and the same edit saves once back online.
 * @data: GCAL_RECURRENCE_MOD_THIS_ONLY or _ALL, plus 100 without the
 * conference journal. */
static void
other_saves_wait_offline (Fixture *f, gconstpointer data)
{
  GcalRecurrenceModType mod = GPOINTER_TO_UINT (data) % 100;
  gboolean journal = GPOINTER_TO_UINT (data) < 100;
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Changed");
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) refused = save (f, journal ? f->manager : NULL, later, edited,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, mod, &committed, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_cmpstr (error->message, ==, mod == GCAL_RECURRENCE_MOD_THIS_ONLY ?
    "This change to this meeting was not saved: the calendar cannot reach its server right now. Your changes are still here. Save again once it is back online." :
    "This change to all meetings in this series was not saved: the calendar cannot reach its server right now. Your changes are still here. Save again once it is back online.");
  g_assert_null (refused); g_assert_false (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_clear_error (&error);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) op = save (f, journal ? f->manager : NULL, later, edited,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, mod, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 2);
  g_assert_cmpuint (f->backend->writes, >, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}

/* #22: the whole series keeps its room. Refused offline, nothing happened to
 * the room or its record: nothing stays pending, the room stays owned. */
static void
room_series_waits_offline (Fixture *f, gconstpointer data)
{
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->master);
  gcal_event_set_summary (edited, "Renamed series");
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) refused = save (f, f->manager, f->master, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_null (refused); g_assert_false (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_cmpuint (owned_count (f), ==, 1);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (owned); g_assert_cmpstr (owned->remote_id, ==, "series-room");
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_clear_error (&error);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, f->master, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored)), ==, "Renamed series");
  g_assert_cmpuint (owned_count (f), ==, 1);
}

/* #24: renaming a series whose room the provider reschedules, offline. The
 * room is not touched unless the calendar write after it can be sent: the
 * save is refused up front, as #22's, with nothing pending (@data 0). EDS can
 * still go offline between that check and the write (@data 1): the room was
 * then updated, which cannot be undone, and the operation stays pending, for
 * Retry, as for any write refused after it. */
static void
room_updated_series_waits_offline (Fixture *f, gconstpointer data)
{
  gboolean race = GPOINTER_TO_INT (data);
  g_clear_object (&f->manager);
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE |
                                                   GCAL_CONFERENCE_CAPABILITY_SERIES_LINK | GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  if (race)
    f->backend->offline_after_send_check = 1;
  else
    f->backend->offline = TRUE;
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->master);
  gcal_event_set_summary (edited, "Renamed series");
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, f->master, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_false (committed);
  g_assert_cmpuint (f->backend->send_checks, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  if (race)
    {
      g_assert_no_error (error); g_assert_nonnull (op);
      g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 1);
      g_assert_cmpuint (f->backend->online_only, ==, 1);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_REMOTE_READY);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
      return;
    }
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_cmpstr (error->message, ==, "This change to all meetings in this series was not saved: the calendar cannot reach its server right now. "
                                       "Your changes are still here. Save again once it is back online.");
  g_assert_null (op);
  g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_assert_cmpuint (f->backend->online_only, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (owned); g_assert_cmpstr (owned->remote_id, ==, "series-room");
  /* Back online, the same save updates the room, then the series. */
  g_clear_error (&error);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) saved = save (f, f->manager, f->master, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (stored)), ==, "Renamed series");
}

/* #22: a whole-series save that stops the series repeating is a change to
 * the series too: not sent offline. @data: with the conference journal. */
static void
series_made_single_waits_offline (Fixture *f, gconstpointer data)
{
  gboolean journal = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (ECalComponent) single = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) edited = gcal_event_new (f->calendar, single, NULL);
  g_assert_false (e_cal_component_has_recurrences (gcal_event_get_component (edited)));
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) refused = save (f, journal ? f->manager : NULL, master, edited,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_null (refused); g_assert_false (committed);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}

/* #26: a whole-series save that stops the series repeating and moves it to
 * another calendar deletes the stored series from its calendar. Queued by EDS
 * offline, that delete is replayed unconditionally over whatever changed
 * meanwhile, and the event shows in both calendars until then: not sent
 * offline. Back online, it moves. @data: with the conference journal. */
static void
series_made_single_and_moved_waits_offline (Fixture *f, gconstpointer data)
{
  gboolean journal = GPOINTER_TO_INT (data);
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager)), destination);
  g_list_store_append (f->sources, gcal_calendar_get_source (destination));
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (ECalComponent) single = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) edited = gcal_event_new (destination, single, NULL);
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  GcalConferenceChoiceKind choice = journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE;
  g_autoptr (GcalConferenceOperation) refused = save_to (f, journal ? f->manager : NULL, master, edited, destination,
    choice, GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_test_message ("offline move: online_only=%u writes=%u", f->backend->online_only, f->backend->writes);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_cmpstr (error->message, ==, "This change to all meetings in this series was not saved: the calendar cannot reach its server right now. "
                                       "Your changes are still here. Save again once it is back online.");
  g_assert_null (refused); g_assert_false (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autofree char *stored = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, "plain@example.org|"));
  g_assert_nonnull (strstr (stored, "RRULE:FREQ=WEEKLY;COUNT=4"));
  g_clear_error (&error);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) op = save_to (f, journal ? f->manager : NULL, master, edited, destination,
    choice, GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 2);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_kind, ==, GCAL_CALENDAR_WRITE_MOVE);
  g_assert_cmpstr (f->backend->last_destination, ==, "destination");
  g_clear_pointer (&stored, g_free);
  stored = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, "plain@example.org|"));
  g_assert_null (strstr (stored, "RRULE"));
}

/* An event that never repeated is moved offline as before: EDS keeps it and
 * sends it later. @data: with the conference journal. */
static void
single_event_move_unchanged_offline (Fixture *f, gconstpointer data)
{
  gboolean journal = GPOINTER_TO_INT (data);
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager)), destination);
  g_list_store_append (f->sources, gcal_calendar_get_source (destination));
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:single@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nSUMMARY:Single\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) original = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new (destination, component, NULL);
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save_to (f, journal ? f->manager : NULL, original, edited, destination,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpint (f->backend->last_kind, ==, GCAL_CALENDAR_WRITE_MOVE);
}

/* A new series has no server copy to be replayed over: created offline as
 * before. @data: with the conference journal. */
static void
new_series_unchanged_offline (Fixture *f, gconstpointer data)
{
  gboolean journal = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:new@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:New series\r\nEND:VEVENT\r\n");
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) created = gcal_event_new (f->calendar, component, NULL);
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, journal ? f->manager : NULL, NULL, created,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}

/* #22: offline, a split on the UNTIL day of a DATE UNTIL series (#12) does
 * not even store the equivalent DATE-TIME UNTIL first: nothing is sent. */
static void
date_until_split_waits_offline (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:until@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\n"
    "RRULE:FREQ=WEEKLY;UNTIL=20261123\r\nSUMMARY:Until series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) last = occurrence_of (f, master, "20261123T120000Z", "20261123T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (last);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = TRUE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) refused = save (f, NULL, last, edited, GCAL_CONFERENCE_CHOICE_NONE,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_nonnull (strstr (error->message, "this and future meetings"));
  g_assert_null (refused); g_assert_false (committed);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "until@example.org|");
  g_autofree char *text = e_cal_component_get_as_string (stored);
  g_assert_nonnull (strstr (text, "UNTIL=20261123\r\n"));
}

static GcalConferenceOperation *
move (Fixture *f, GcalConferenceManager *manager, GcalEvent *original, GcalEvent *edited,
      GcalRecurrenceModType mod, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_event_save_move_async (f->calendar_manager, manager, original, edited, mod, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_event_save_finish (result, NULL, error);
}

/* #23: a drag refused offline says what was not moved, and why. Nothing is
 * sent or pending, and the stored series is unchanged. Back online, the
 * same drag is saved. @data: 0, one meeting; 1, this and future; 2, the
 * whole series (All Future Events of the first meeting, with a room); each
 * plus 10 without the conference journal (0 and 1 only). */
static void
drag_waits_offline (Fixture *f, gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data) % 10;
  gboolean journal = GPOINTER_TO_UINT (data) < 10;
  static const char *const texts[] = {
    "This meeting was not moved: the calendar cannot reach its server right now. Try again once it is back online.",
    "This and future meetings were not moved: the calendar cannot reach its server right now. Try again once it is back online.",
    "All meetings in this series were not moved: the calendar cannot reach its server right now. Try again once it is back online.",
  };
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) dragged = kind == 2 ? occurrence_of (f, f->master, "20261102T120000Z", "20261102T121500Z")
                                            : occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  const char *key = kind == 2 ? "series@example.org|" : "plain@example.org|";
  g_autofree char *before = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, key));
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (dragged);
  g_autoptr (GDateTime) start = g_date_time_add_hours (gcal_event_get_date_start (dragged), 3);
  g_autoptr (GDateTime) end = g_date_time_add_hours (gcal_event_get_date_end (dragged), 3);
  gcal_event_set_date_start (edited, start); gcal_event_set_date_end (edited, end);
  GcalRecurrenceModType mod = kind == 0 ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_THIS_AND_FUTURE;
  f->backend->offline = TRUE;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) refused = move (f, journal ? f->manager : NULL, dragged, edited, mod, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_cmpstr (error->message, ==, texts[kind]);
  g_assert_null (refused);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autofree char *after = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, key));
  g_assert_cmpstr (after, ==, before);
  g_clear_error (&error);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) op = move (f, journal ? f->manager : NULL, dragged, edited, mod, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (f->backend->writes, >, 0);
}

/* An event that does not repeat is saved offline as before: EDS keeps it
 * and sends it later. @data: with the conference journal. */
static void
single_event_unchanged_offline (Fixture *f, gconstpointer data)
{
  gboolean journal = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:single@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nSUMMARY:Single\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->offline = TRUE;
  g_autoptr (GcalEvent) original = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Changed");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, journal ? f->manager : NULL, original, edited,
    journal ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_NONE, GCAL_RECURRENCE_MOD_ALL, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_cmpuint (f->backend->online_only, ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}

static gboolean
resolve (Fixture *f, const char *uuid, gboolean cancel)
{
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  (cancel ? gcal_conference_manager_cancel_operation_async : gcal_conference_manager_retry_async) (f->manager, uuid, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  gboolean ok = gcal_conference_manager_retry_finish (f->manager, result, &error);
  g_assert_no_error (error);
  return ok;
}

/* #19: a native split whose new series EDS started in UTC, not yet back in
 * its zone. The split is saved, and the operation waits in Needs Attention,
 * nothing to choose, until Retry puts it back or the user cancels. Modes 0
 * to 6 know the new series' UID (as a journal holding it does): 0: offline;
 * 1: changed since it was read; 2: not identified; 3: Retry still offline,
 * then online; 4: restarted while waiting; 5: cancelled; 6: unsafe. Mode 7:
 * the manager's reaction to an EXISTS receipt with no UID (found but not
 * identified): Retry never writes by guess, and the user keeps it as it is.
 * The fixture backend gives that receipt itself, so this covers neither
 * 9a389883's search logic nor #47's identification: calendar-write's rezone
 * modes do. */
static void
rezone_left_waits_for_retry (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->future_uid_known = mode != 7;
  f->backend->rezone_left_domain = mode == 1 ? E_CLIENT_ERROR : G_IO_ERROR;
  f->backend->rezone_left_code = mode == 1 ? E_CLIENT_ERROR_OUT_OF_SYNC : mode == 2 ? G_IO_ERROR_NOT_FOUND :
                                 mode == 6 ? G_IO_ERROR_NOT_SUPPORTED : mode == 7 ? G_IO_ERROR_EXISTS : G_IO_ERROR_NETWORK_UNREACHABLE;
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, later, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed);
  g_assert_true (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (waiting->reason, ==, mode == 1 ? GCAL_CONFERENCE_ERROR_CONFLICT : mode == 2 || mode == 7 ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME :
                                        mode == 6 ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_true (waiting->rezone_pending);
  g_assert_true (waiting->calendar_committed);
  g_assert_cmpstr (waiting->rezone_future_uid, ==, mode == 7 ? NULL : "native-future@example.org");
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_true (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  g_assert_cmpuint (f->backend->rezones, ==, 0);
  guint writes = f->backend->writes;
  if (mode == 7)
    {
      /* Retry looks again without a UID: no proof, nothing written. */
      f->backend->rezone_left_domain = 0;
      g_assert_true (resolve (f, op->uuid, FALSE));
      g_assert_cmpuint (f->backend->rezones, ==, 1);
      g_autoptr (GcalConferenceOperation) still = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_cmpint (still->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (still->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_true (still->rezone_pending);
      g_assert_null (still->rezone_future_uid);
      /* The user keeps the series as it is; the split itself was confirmed. */
      g_assert_true (resolve (f, op->uuid, TRUE));
      g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_cmpint (kept->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_false (kept->rezone_pending);
      g_assert_cmpuint (f->backend->rezones, ==, 1);
      g_assert_cmpuint (f->backend->writes, ==, writes);
      return;
    }
  if (mode == 5)
    {
      /* The user keeps the new series as it is: nothing more is written. */
      g_assert_true (resolve (f, op->uuid, TRUE));
      g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_cmpint (kept->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (f->backend->rezones, ==, 0);
      g_assert_cmpuint (f->backend->writes, ==, writes);
      return;
    }
  if (mode == 3)
    {
      g_assert_true (resolve (f, op->uuid, FALSE));
      g_autoptr (GcalConferenceOperation) still = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_cmpint (still->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (still->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      g_assert_true (still->rezone_pending);
      g_assert_cmpuint (f->backend->rezones, ==, 1);
    }
  f->backend->rezone_left_domain = 0;
  if (mode == 4)
    {
      g_clear_object (&f->manager);
      f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
      gcal_conference_manager_add_provider (f->manager, f->provider);
    }
  g_assert_true (resolve (f, op->uuid, FALSE));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_false (finished->rezone_pending);
  g_assert_cmpuint (f->backend->rezones, ==, mode == 3 ? 2 : 1);
  g_assert_cmpuint (f->backend->writes, ==, writes);
}

/* #19: the receipt of a split that may leave its new series in UTC is lost.
 * Journaled with the write, the search for that series comes first. Without
 * that series' UID, a series it finds is not proof it is the new one (#29
 * R1): nothing is written; the operation waits with a series possibly left in
 * UTC, Retry looks again but never writes by guess, and the user can keep it
 * as it is, after which the split is confirmed as any lost write is. Mode 0:
 * at Retry; 1: the search fails offline first; 2: restarted, at startup;
 * 3: several found; 4: found, then the user keeps it at once. */
static void
rezone_after_lost_receipt (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:zoned@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART;TZID=Europe/London:20261102T120000\r\nDTEND;TZID=Europe/London:20261102T130000\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Zoned series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  f->backend->fail_at = 1; f->backend->apply_lost = TRUE;
  g_autoptr (ECalComponent) occurrence = e_cal_component_clone (component);
  replace_line (occurrence, "RECURRENCE-ID:20261116T120000Z");
  replace_line (occurrence, "DTSTART;TZID=Europe/London:20261116T120000");
  replace_line (occurrence, "DTEND;TZID=Europe/London:20261116T130000");
  /* As the calendar projects it, in the series' zone. */
  series_backend_put (f->backend, occurrence);
  g_autoptr (GcalEvent) later = gcal_event_new (f->calendar, occurrence, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, later, edited, GCAL_CONFERENCE_CHOICE_KEEP,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error); g_assert_false (committed);
  g_assert_true (g_hash_table_contains (f->backend->events, "native-future@example.org|"));
  g_autoptr (GcalConferenceOperation) lost = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (lost->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_true (lost->rezone_intent);
  g_assert_cmpuint (f->backend->rezones, ==, 0);
  guint writes = f->backend->writes;
  if (mode == 1) { f->backend->rezone_left_domain = G_IO_ERROR; f->backend->rezone_left_code = G_IO_ERROR_NETWORK_UNREACHABLE; }
  if (mode == 3) { f->backend->rezone_left_domain = G_IO_ERROR; f->backend->rezone_left_code = G_IO_ERROR_EXISTS; }
  if (mode == 2)
    {
      g_clear_object (&f->manager);
      f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
      gcal_conference_manager_add_provider (f->manager, f->provider);
      GAsyncResult *pending = NULL;
      gcal_conference_manager_recover_async (f->manager, NULL, done, &pending);
      g_autoptr (GAsyncResult) result = wait_result (&pending);
      g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
    }
  else g_assert_true (resolve (f, op->uuid, FALSE));
  g_assert_cmpuint (f->backend->rezones, ==, 1);
  guint tries = 1;
  if (mode == 1)
    {
      /* The search did not run: whether a series is left is not known, so it
       * stays for Retry. */
      g_autoptr (GcalConferenceOperation) offline = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_cmpint (offline->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (offline->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      g_assert_true (offline->rezone_intent);
      g_assert_false (offline->rezone_pending);
      f->backend->rezone_left_domain = 0;
      g_assert_true (resolve (f, op->uuid, FALSE));
      g_assert_cmpuint (f->backend->rezones, ==, ++tries);
    }
  g_autoptr (GcalConferenceOperation) after = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (after->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (after->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_false (after->rezone_intent);
  g_assert_true (after->rezone_pending);
  g_assert_null (after->rezone_future_uid);
  g_assert_true (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  f->backend->rezone_left_domain = 0;
  if (mode == 0 || mode == 3)
    {
      /* Retry looks again; still no proof, still nothing written. */
      g_assert_true (resolve (f, op->uuid, FALSE));
      g_assert_cmpuint (f->backend->rezones, ==, ++tries);
      g_autoptr (GcalConferenceOperation) again = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_true (again->rezone_pending);
      g_assert_null (again->rezone_future_uid);
      g_assert_cmpint (again->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
    }
  g_assert_cmpuint (f->backend->writes, ==, writes);
  /* The user keeps the series as it is: the split is still confirmed as any
   * lost write is, never taken as done. */
  g_assert_true (resolve (f, op->uuid, TRUE));
  g_assert_cmpuint (f->backend->rezones, ==, tries);
  g_assert_cmpuint (f->backend->writes, ==, writes);
  g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_false (kept->rezone_pending);
  g_assert_false (kept->rezone_intent);
  g_assert_cmpint (kept->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (kept->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
}

/* Without the conference journal, nothing can wait for Retry: the save
 * succeeds and says so in the log. */
static void
rezone_left_without_journal (Fixture *f, gconstpointer data)
{
  gboolean left = GPOINTER_TO_INT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "SUMMARY:Plain series\r\nEND:VEVENT\r\n");
  series_backend_put (f->backend, component);
  f->backend->native_future_split = TRUE;
  if (left)
    {
      f->backend->rezone_left_domain = G_IO_ERROR; f->backend->rezone_left_code = G_IO_ERROR_NETWORK_UNREACHABLE;
    }
  g_autoptr (GcalEvent) master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) later = occurrence_of (f, master, "20261116T120000Z", "20261116T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (later);
  gcal_event_set_summary (edited, "Future meetings");
  gboolean committed = FALSE; g_autoptr (GError) error = NULL;
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_NONE };
  GAsyncResult *pending = NULL;
  /* #47: no fatal warning (any g_warning is fatal under g_test): the
   * receipt is kept for the editor and the views to tell the user. */
  gcal_event_save_async (f->calendar_manager, NULL, later, edited, f->calendar, &choice,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_event_save_finish (result, &committed, &error);
  g_assert_no_error (error); g_assert_true (committed); g_assert_null (op);
  g_assert_cmpint (gcal_event_save_left_future_in_utc (result), ==, left);
}

static void
unconfirmed_plain_save_returns_error (Fixture *f, gconstpointer data)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:unconfirmed@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261105T100000Z\r\nDTEND:20261105T110000Z\r\nSUMMARY:Unconfirmed\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) event = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (event);
  gboolean committed = TRUE;
  g_autoptr (GError) error = NULL;

  series_backend_put (f->backend, component);
  f->backend->fail_at = 1;
  gcal_event_set_summary (edited, "Changed");

  g_autoptr (GcalConferenceOperation) op = save (f, NULL, event, edited, GCAL_CONFERENCE_CHOICE_NONE,
                                                 GCAL_RECURRENCE_MOD_THIS_ONLY, &committed, &error);
  g_assert_null (op);
  g_assert_false (committed);
  g_assert_nonnull (error);
}

static void
deleted_local_series_returns_conflict (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalEvent) first = occurrence_of (f, f->master, "20261102T120000Z", "20261102T121500Z");
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gboolean committed = TRUE;
  g_autoptr (GError) error = NULL;

  e_source_backend_set_backend_name (
    e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR),
    "local");
  g_hash_table_remove (f->backend->events, "series@example.org|");
  gcal_event_set_summary (edited, "Renamed");

  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, first, edited, GCAL_CONFERENCE_CHOICE_KEEP,
                                                 GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_null (op);
  g_assert_false (committed);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}

static void
whole_series_skips_selected_override_by_instant (Fixture *f, gconstpointer data)
{
  /* Stored override uses TZID=America/New_York (07:00 EST == 12:00Z), while the
   * opened first occurrence carries the equivalent UTC RECURRENCE-ID. */
  g_autoptr (ECalComponent) moved_first = e_cal_component_clone (gcal_event_get_component (f->master));
  ICalComponent *moved_ical = e_cal_component_get_icalcomponent (moved_first);
  ICalProperty *rrule = i_cal_component_get_first_property (moved_ical, I_CAL_RRULE_PROPERTY);
  if (rrule)
    {
      i_cal_component_remove_property (moved_ical, rrule);
      g_object_unref (rrule);
    }
  i_cal_component_take_property (moved_ical, i_cal_property_new_from_string ("RECURRENCE-ID;TZID=America/New_York:20261102T070000"));
  ICalProperty *dtstart = i_cal_component_get_first_property (moved_ical, I_CAL_DTSTART_PROPERTY);
  if (dtstart)
    {
      i_cal_component_remove_property (moved_ical, dtstart);
      g_object_unref (dtstart);
    }
  i_cal_component_take_property (moved_ical, i_cal_property_new_from_string ("DTSTART;TZID=America/New_York:20261102T070000"));
  ICalProperty *dtend = i_cal_component_get_first_property (moved_ical, I_CAL_DTEND_PROPERTY);
  if (dtend)
    {
      i_cal_component_remove_property (moved_ical, dtend);
      g_object_unref (dtend);
    }
  i_cal_component_take_property (moved_ical, i_cal_property_new_from_string ("DTEND;TZID=America/New_York:20261102T071500"));
  /* Opened event represents the same stored override, with UTC RECURRENCE-ID. */
  g_autoptr (ECalComponent) opened_comp = e_cal_component_clone (moved_first);
  ICalComponent *opened_ical = e_cal_component_get_icalcomponent (opened_comp);
  ICalProperty *opened_rid = i_cal_component_get_first_property (opened_ical, I_CAL_RECURRENCEID_PROPERTY);
  if (opened_rid)
    {
      i_cal_component_remove_property (opened_ical, opened_rid);
      g_object_unref (opened_rid);
    }
  i_cal_component_take_property (opened_ical, i_cal_property_new_from_string ("RECURRENCE-ID:20261102T120000Z"));
  g_autoptr (GcalEvent) first = gcal_event_new (f->calendar, opened_comp, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (first);
  gboolean committed = FALSE;
  g_autoptr (GError) error = NULL;

  g_assert_nonnull (moved_first);
  series_backend_put (f->backend, moved_first);
  gcal_event_set_summary (edited, "Renamed series");

  g_autoptr (GcalConferenceOperation) op = save (f, f->manager, first, edited, GCAL_CONFERENCE_CHOICE_KEEP,
                                                 GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, &committed, &error);
  g_assert_no_error (error);
  g_assert_nonnull (op);
  g_assert_true (committed);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/event-save/first-meeting-future-is-whole-series", Fixture, NULL, setup, first_meeting_future_is_whole_series, teardown);
  g_test_add ("/event-save/unconfirmed-plain-save-returns-error", Fixture, NULL, setup, unconfirmed_plain_save_returns_error, teardown);
  g_test_add ("/event-save/deleted-local-series-returns-conflict", Fixture, NULL, setup, deleted_local_series_returns_conflict, teardown);
  g_test_add ("/event-save/whole-series-skips-selected-override-by-instant", Fixture, NULL, setup, whole_series_skips_selected_override_by_instant, teardown);
  g_test_add ("/event-save/whole-series-releases-copied-alarms", Fixture, NULL, setup, whole_series_conversion_releases_copied_alarms, teardown);
  g_test_add ("/event-save/later-meeting-future-splits", Fixture, NULL, setup, later_meeting_future_splits, teardown);
  g_test_add ("/event-save/first-meeting-is-moved-exception", Fixture, NULL, setup, first_meeting_is_moved_exception, teardown);
  g_test_add ("/event-save/whole-series-with-override-rejected", Fixture, NULL, setup, whole_series_with_override_is_rejected, teardown);
  g_test_add ("/event-save/series-changed-while-asking", Fixture, GINT_TO_POINTER (FALSE), setup, series_changed_while_asking, teardown);
  g_test_add ("/event-save/plain-series-changed-while-asking", Fixture, GINT_TO_POINTER (TRUE), setup, series_changed_while_asking, teardown);
  g_test_add ("/event-save/plain-without-conference-manager", Fixture, GINT_TO_POINTER (FALSE), setup, plain_without_conference_manager, teardown);
  g_test_add ("/event-save/plain-first-meeting-without-conference-manager", Fixture, GINT_TO_POINTER (TRUE), setup, plain_without_conference_manager, teardown);
  g_test_add ("/event-save/plain-monthly-first-meeting-native", Fixture, GINT_TO_POINTER (FALSE), setup, plain_monthly_first_meeting_is_native, teardown);
  g_test_add ("/event-save/plain-monthly-first-meeting-native-with-conferencing", Fixture, GINT_TO_POINTER (TRUE), setup, plain_monthly_first_meeting_is_native, teardown);
  g_test_add ("/event-save/plain-split-fixed-reminder-fires-once", Fixture, GINT_TO_POINTER (FALSE), setup, plain_split_fixed_reminder_fires_once, teardown);
  g_test_add ("/event-save/plain-split-fixed-reminder-fires-once-with-conferencing", Fixture, GINT_TO_POINTER (TRUE), setup, plain_split_fixed_reminder_fires_once, teardown);
  g_test_add ("/event-save/native-split-moves-later-fixed-reminders", Fixture, GINT_TO_POINTER (FALSE), setup, native_split_moves_later_fixed_reminders, teardown);
  static const char *const rezone_modes[] = { "offline", "changed", "not-found", "retry-offline-then-online", "restart", "cancel", "unsafe", "confirmed-not-identified" };
  for (guint mode = 0; mode < G_N_ELEMENTS (rezone_modes); mode++)
    {
      g_autofree char *name = g_strdup_printf ("/event-save/rezone-left/%s", rezone_modes[mode]);
      g_test_add (name, Fixture, GUINT_TO_POINTER (mode), setup, rezone_left_waits_for_retry, teardown);
    }
  g_test_add ("/event-save/rezone-left/no-journal", Fixture, GINT_TO_POINTER (TRUE), setup, rezone_left_without_journal, teardown);
  g_test_add ("/event-save/rezone-left/no-journal-rezoned", Fixture, GINT_TO_POINTER (FALSE), setup, rezone_left_without_journal, teardown);
  g_test_add ("/event-save/offline/plain-split-not-sent", Fixture, GINT_TO_POINTER (TRUE), setup, plain_split_waits_offline, teardown);
  g_test_add ("/event-save/offline/plain-split-not-sent-no-journal", Fixture, GINT_TO_POINTER (FALSE), setup, plain_split_waits_offline, teardown);
  g_test_add ("/event-save/offline/one-meeting-not-sent", Fixture, GUINT_TO_POINTER (GCAL_RECURRENCE_MOD_THIS_ONLY), setup, other_saves_wait_offline, teardown);
  g_test_add ("/event-save/offline/whole-series-not-sent", Fixture, GUINT_TO_POINTER (GCAL_RECURRENCE_MOD_ALL), setup, other_saves_wait_offline, teardown);
  g_test_add ("/event-save/offline/one-meeting-not-sent-no-journal", Fixture, GUINT_TO_POINTER (100 + GCAL_RECURRENCE_MOD_THIS_ONLY), setup, other_saves_wait_offline, teardown);
  g_test_add ("/event-save/offline/whole-series-not-sent-no-journal", Fixture, GUINT_TO_POINTER (100 + GCAL_RECURRENCE_MOD_ALL), setup, other_saves_wait_offline, teardown);
  g_test_add ("/event-save/offline/room-series-not-sent", Fixture, NULL, setup, room_series_waits_offline, teardown);
  g_test_add ("/event-save/offline/room-update-series-not-sent", Fixture, GINT_TO_POINTER (FALSE), setup, room_updated_series_waits_offline, teardown);
  g_test_add ("/event-save/offline/room-updated-then-offline-stays-pending", Fixture, GINT_TO_POINTER (TRUE), setup, room_updated_series_waits_offline, teardown);
  g_test_add ("/event-save/offline/series-made-single-not-sent", Fixture, GINT_TO_POINTER (TRUE), setup, series_made_single_waits_offline, teardown);
  g_test_add ("/event-save/offline/series-made-single-not-sent-no-journal", Fixture, GINT_TO_POINTER (FALSE), setup, series_made_single_waits_offline, teardown);
  g_test_add ("/event-save/offline/series-made-single-and-moved-not-sent", Fixture, GINT_TO_POINTER (TRUE), setup, series_made_single_and_moved_waits_offline, teardown);
  g_test_add ("/event-save/offline/series-made-single-and-moved-not-sent-no-journal", Fixture, GINT_TO_POINTER (FALSE), setup, series_made_single_and_moved_waits_offline, teardown);
  g_test_add ("/event-save/offline/single-event-move-unchanged", Fixture, GINT_TO_POINTER (TRUE), setup, single_event_move_unchanged_offline, teardown);
  g_test_add ("/event-save/offline/single-event-move-unchanged-no-journal", Fixture, GINT_TO_POINTER (FALSE), setup, single_event_move_unchanged_offline, teardown);
  g_test_add ("/event-save/offline/new-series-unchanged", Fixture, GINT_TO_POINTER (TRUE), setup, new_series_unchanged_offline, teardown);
  g_test_add ("/event-save/offline/new-series-unchanged-no-journal", Fixture, GINT_TO_POINTER (FALSE), setup, new_series_unchanged_offline, teardown);
  g_test_add ("/event-save/offline/date-until-split-not-sent", Fixture, NULL, setup, date_until_split_waits_offline, teardown);
  g_test_add ("/event-save/offline/drag-one-meeting-not-moved", Fixture, GUINT_TO_POINTER (0), setup, drag_waits_offline, teardown);
  g_test_add ("/event-save/offline/drag-future-not-moved", Fixture, GUINT_TO_POINTER (1), setup, drag_waits_offline, teardown);
  g_test_add ("/event-save/offline/drag-whole-series-not-moved", Fixture, GUINT_TO_POINTER (2), setup, drag_waits_offline, teardown);
  g_test_add ("/event-save/offline/drag-one-meeting-not-moved-no-journal", Fixture, GUINT_TO_POINTER (10), setup, drag_waits_offline, teardown);
  g_test_add ("/event-save/offline/drag-future-not-moved-no-journal", Fixture, GUINT_TO_POINTER (11), setup, drag_waits_offline, teardown);
  g_test_add ("/event-save/offline/single-event-unchanged", Fixture, GINT_TO_POINTER (TRUE), setup, single_event_unchanged_offline, teardown);
  g_test_add ("/event-save/offline/single-event-unchanged-no-journal", Fixture, GINT_TO_POINTER (FALSE), setup, single_event_unchanged_offline, teardown);
  g_test_add ("/event-save/rezone-left/lost-receipt-retry", Fixture, GUINT_TO_POINTER (0), setup, rezone_after_lost_receipt, teardown);
  g_test_add ("/event-save/rezone-left/lost-receipt-offline", Fixture, GUINT_TO_POINTER (1), setup, rezone_after_lost_receipt, teardown);
  g_test_add ("/event-save/rezone-left/lost-receipt-startup", Fixture, GUINT_TO_POINTER (2), setup, rezone_after_lost_receipt, teardown);
  g_test_add ("/event-save/rezone-left/lost-receipt-ambiguous", Fixture, GUINT_TO_POINTER (3), setup, rezone_after_lost_receipt, teardown);
  g_test_add ("/event-save/rezone-left/lost-receipt-cancel", Fixture, GUINT_TO_POINTER (4), setup, rezone_after_lost_receipt, teardown);
  g_test_add ("/event-save/native-split-opened-override-keeps-reminders", Fixture, GINT_TO_POINTER (FALSE), setup, native_split_keeps_reminder_the_future_lacks, teardown);
  g_test_add ("/event-save/native-split-past-override-reminder-kept", Fixture, GINT_TO_POINTER (TRUE), setup, native_split_keeps_reminder_the_future_lacks, teardown);
  g_test_add ("/event-save/native-split-offline-keeps-reminders", Fixture, NULL, setup, native_split_offline_keeps_reminders, teardown);
  g_test_add ("/event-save/native-split-second-write-keeps-outside-change", Fixture, NULL, setup, native_split_second_write_keeps_outside_change, teardown);
  g_test_add ("/event-save/native-date-until-split-on-last-day", Fixture, GUINT_TO_POINTER (0), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-in-middle", Fixture, GUINT_TO_POINTER (1), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-new-york-evening", Fixture, GUINT_TO_POINTER (2), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-berlin-night", Fixture, GUINT_TO_POINTER (3), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-lost-after-rewrite", Fixture, GUINT_TO_POINTER (4), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-moves-later-reminder", Fixture, GUINT_TO_POINTER (5), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-new-york-lost-after-rewrite", Fixture, GUINT_TO_POINTER (6), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-santiago-lost-after-rewrite", Fixture, GUINT_TO_POINTER (7), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-havana-lost-after-rewrite", Fixture, GUINT_TO_POINTER (8), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-floating-honolulu-lost-after-rewrite", Fixture, GUINT_TO_POINTER (9), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-rewrite-lost-stops", Fixture, GUINT_TO_POINTER (10), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-utc-rid-on-until-day", Fixture, GUINT_TO_POINTER (11), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-tzid-rid-on-until-day", Fixture, GUINT_TO_POINTER (12), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-date-until-split-berlin-tzid-rid", Fixture, GUINT_TO_POINTER (13), setup, native_date_until_split_shows_each_meeting_once, teardown);
  g_test_add ("/event-save/native-split-lost-reminder-move-keeps-both", Fixture, GINT_TO_POINTER (TRUE), setup, native_split_moves_later_fixed_reminders, teardown);
  g_test_add ("/event-save/plain-first-meeting-keeps-fixed-reminder", Fixture, NULL, setup, plain_first_meeting_keeps_fixed_reminder, teardown);
  return g_test_run ();
}
