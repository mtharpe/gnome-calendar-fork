/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-manager.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-series-test-backend.h"
#include "gcal-conference-series-split.h"
#include "gcal-event-save.h"
#include "gcal-calendar-write-private.h"

static guint reminder_withdrawals;
void
__wrap_gcal_reminders_withdraw_event (GApplication *app, const char *source, const char *uid, const char *rid, gint64 occur_start, GcalRecurrenceModType mod)
{
  reminder_withdrawals++;
  g_assert_cmpstr (source, ==, "source");
  g_assert_cmpstr (uid, ==, "requested-event@example.org");
}

static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}

static void
drain (void)
{
  while (g_main_context_iteration (NULL, FALSE));
}

static GAsyncResult *
await_result (GAsyncResult **result)
{
  gint64 deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND;

  while (!*result && g_get_monotonic_time () < deadline)
    {
      drain ();
      g_usleep (100);
    }
  g_assert_nonnull (*result);
  return g_steal_pointer (result);
}

static void
confirmed_create_and_snapshot (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (model));
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;

  gcal_manager_create_event_async (manager, event, NULL, completed, &pending);
  gcal_event_set_summary (event, "Changed while saving");
  drain ();
  g_assert_null (pending);
  g_assert_cmpstr (i_cal_component_get_summary (gcal_test_calendar_transport.created_component), ==, "Before save");
  gcal_test_calendar_complete_create ("server-assigned@example.org");
  result = await_result (&pending);
  receipt = gcal_manager_create_event_finish (manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  g_assert_cmpstr (receipt->source_uid, ==, "source");
  g_assert_cmpstr (receipt->source_event_uid, ==, "server-assigned@example.org");
  g_assert_null (receipt->diagnostic);
  gcal_test_calendar_transport_clear ();
}

static void
unknown_create_and_lookup (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (model));
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;
  g_autoptr (ICalComponent) found = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;

  gcal_manager_create_event_async (manager, event, NULL, completed, &pending);
  gcal_test_calendar_complete_create (NULL);
  result = await_result (&pending);
  receipt = gcal_manager_create_event_finish (manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_UNKNOWN);
  g_assert_error (receipt->diagnostic, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
  g_assert_cmpstr (receipt->source_event_uid, ==, "requested-event@example.org");
  g_clear_object (&result);
  gcal_calendar_write_backend_lookup_async (writer, gcal_event_get_calendar (event),
                                             receipt->source_event_uid, NULL, NULL, completed, &pending);
  g_assert_cmpstr (gcal_test_calendar_transport.last_lookup_uid, ==, "requested-event@example.org");
  gcal_test_calendar_complete_lookup ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nEND:VEVENT\r\n");
  result = await_result (&pending);
  found = gcal_calendar_write_backend_lookup_finish (writer, result, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (i_cal_component_get_uid (found), ==, "requested-event@example.org");
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  gcal_test_calendar_transport_clear ();
}

static void
cancelled_write_is_not_confirmed (gconstpointer data)
{
  gboolean before_dispatch = GPOINTER_TO_INT (data);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (model));
  g_autoptr (GCancellable) cancellable = g_cancellable_new ();
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;

  if (before_dispatch)
    g_cancellable_cancel (cancellable);
  gcal_manager_create_event_async (manager, event, cancellable, completed, &pending);
  if (!before_dispatch)
    {
      g_cancellable_cancel (cancellable);
      gcal_test_calendar_complete_create ("possibly-saved@example.org");
    }
  result = await_result (&pending);
  receipt = gcal_manager_create_event_finish (manager, result, &error);
  if (before_dispatch)
    {
      g_assert_null (receipt);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
    }
  else
    {
      g_assert_no_error (error);
      g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_UNKNOWN);
      g_assert_error (receipt->diagnostic, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    }
  gcal_test_calendar_transport_clear ();
}

static void
update_and_remove_wait_for_completion (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (model));
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;
  GAsyncResult *pending = NULL;

  gcal_manager_update_event_async (manager, event, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  g_assert_null (pending);
  gcal_test_calendar_complete_update (TRUE);
  result = await_result (&pending);
  receipt = gcal_manager_update_event_finish (manager, result, NULL);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  g_clear_pointer (&receipt, gcal_calendar_write_result_free);
  g_clear_object (&result);

  guint before = reminder_withdrawals;
  gcal_manager_remove_event_async (manager, event, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  g_assert_null (pending);
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  receipt = gcal_manager_remove_event_finish (manager, result, NULL);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  g_assert_cmpstr (receipt->source_event_uid, ==, "requested-event@example.org");
  g_assert_cmpuint (reminder_withdrawals, ==, before + 1);
  gcal_test_calendar_transport_clear ();
}

static void
move_only_deletes_after_destination_confirmation (gconstpointer data)
{
  gboolean remove_success = GPOINTER_TO_INT (data);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (model));
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (model), 1);
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;
  GAsyncResult *pending = NULL;

  gcal_manager_move_event_to_source_async (manager, event, gcal_calendar_get_source (destination), NULL, completed, &pending);
  drain ();
  g_assert_null (pending);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  gcal_test_calendar_complete_create ("destination-event@example.org");
  drain ();
  g_assert_null (pending);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  gcal_test_calendar_complete_remove (remove_success);
  result = await_result (&pending);
  receipt = gcal_manager_move_event_to_source_finish (manager, result, NULL);
  g_assert_cmpint (receipt->outcome, ==, remove_success ? GCAL_CALENDAR_WRITE_CONFIRMED : GCAL_CALENDAR_WRITE_PARTIAL_MOVE);
  g_assert_cmpstr (receipt->source_uid, ==, "source");
  g_assert_cmpstr (receipt->source_event_uid, ==, "requested-event@example.org");
  g_assert_cmpstr (receipt->destination_uid, ==, "destination");
  g_assert_cmpstr (receipt->destination_event_uid, ==, "destination-event@example.org");
  gcal_test_calendar_transport_clear ();
}

static void
unconfirmed_move_preserves_original (gconstpointer data)
{
  gboolean empty_uid = GPOINTER_TO_INT (data);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (model));
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (model), 1);
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = NULL;
  GAsyncResult *pending = NULL;

  gcal_manager_move_event_to_source_async (manager, event, gcal_calendar_get_source (destination), NULL, completed, &pending);
  gcal_test_calendar_complete_create (empty_uid ? "" : NULL);
  result = await_result (&pending);
  receipt = gcal_manager_move_event_to_source_finish (manager, result, NULL);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_UNKNOWN);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_null (receipt->destination_event_uid);
  g_assert_nonnull (receipt->diagnostic);
  gcal_test_calendar_transport_clear ();
}

static void
recurring_move_is_rejected_before_dispatch (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_autoptr (GcalCalendar) source = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (model), 1);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) event = gcal_event_new (source, component, NULL);
  GAsyncResult *pending = NULL;
  gcal_manager_move_event_to_source_async (manager, event, gcal_calendar_get_source (destination), NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_manager_move_event_to_source_finish (manager, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.removes, ==, 0);
  gcal_test_calendar_transport_clear ();
}

static void
generated_occurrence_revision_lookup (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean zoned = mode == 1 || mode == 2;
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  const char *rid = mode == 10 ? "20261112" : mode == 2 ? "20261101T090000" : zoned ? "20261101T140000Z" : "20261112T150000Z";
  g_autofree char *master = g_strdup_printf ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\n%sRRULE:FREQ=WEEKLY;COUNT=%u\r\n%sSUMMARY:Master\r\nSEQUENCE:4\r\nEND:VEVENT\r\n", mode == 10 ? "DTSTART;VALUE=DATE:20261105\r\nDTEND;VALUE=DATE:20261106\r\n" : zoned ? "DTSTART;TZID=America/New_York:20261025T090000\r\nDTEND;TZID=America/New_York:20261025T100000\r\n" : "DTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\n", mode == 9 ? 1 : 4, mode == 4 ? "EXDATE:20261112T150000Z\r\n" : "");
  g_autofree char *set = NULL;
  if (mode == 3 || mode == 5 || mode == 6)
    set = g_strdup_printf ("BEGIN:VCALENDAR\r\nVERSION:2.0\r\n%sBEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID%s:%s\r\nDTSTART:20261112T170000Z\r\nDTEND:20261112T180000Z\r\nSUMMARY:Detached\r\n%sEND:VEVENT\r\nEND:VCALENDAR\r\n", master, mode == 6 ? ";RANGE=THISANDFUTURE" : "", mode == 6 ? "20261105T150000Z" : rid, mode == 5 ? "STATUS:CANCELLED\r\n" : "");
  GAsyncResult *pending = NULL;
  gcal_calendar_write_backend_lookup_async (writer, calendar, "requested-event@example.org", rid, NULL, completed, &pending);
  g_assert_cmpuint (gcal_test_calendar_transport.uid_set_lookups, ==, 1);
  if (mode == 7)
    {
      GTask *task = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Read timed out");
      g_object_unref (task);
    }
  else gcal_test_calendar_complete_lookup (mode == 8 ? NULL : set ? set : master);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (ICalComponent) found = gcal_calendar_write_backend_lookup_finish (writer, result, &error);
  if (mode >= 4 && mode <= 9)
    {
      g_assert_null (found);
      gint expected = mode == 6 ? G_IO_ERROR_NOT_SUPPORTED : mode == 7 ? G_IO_ERROR_TIMED_OUT : G_IO_ERROR_FAILED;
      g_assert_error (error, G_IO_ERROR, expected);
    }
  else
    {
      g_assert_no_error (error); g_assert_nonnull (found);
      ICalTime *start = i_cal_component_get_dtstart (found);
      g_assert_cmpint (i_cal_time_get_day (start), ==, zoned ? 1 : 12);
      g_assert_cmpint (i_cal_time_get_hour (start), ==, mode == 3 ? 17 : mode == 10 ? 0 : zoned ? 9 : 15);
      g_object_unref (start);
      g_autofree char *actual_rid = e_cal_util_component_get_recurid_as_string (found);
      g_assert_cmpstr (actual_rid, ==, zoned ? "20261101T140000Z" : rid);
      g_assert_cmpstr (i_cal_component_get_summary (found), ==, mode == 3 ? "Detached" : "Master");
      if (mode != 3) g_assert_cmpint (i_cal_component_count_properties (found, I_CAL_RRULE_PROPERTY), ==, 1);
    }
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes, ==, 0);
  gcal_test_calendar_transport_clear ();
}

static void
complete_uid_set_preserves_detached (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  GAsyncResult *pending = NULL;
  gcal_calendar_write_backend_lookup_series_async (writer, calendar, "requested-event@example.org", NULL, completed, &pending);
  gcal_test_calendar_complete_lookup ("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nEND:VEVENT\r\nBEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T150000Z\r\nDTEND:20261112T160000Z\r\nSTATUS:CANCELLED\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n");
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  GSList *set = gcal_calendar_write_backend_lookup_series_finish (writer, result, &error);
  g_assert_no_error (error); g_assert_cmpuint (g_slist_length (set), ==, 2);
  g_assert_false (e_cal_component_is_instance (set->data));
  g_assert_true (e_cal_component_is_instance (set->next->data));
  g_assert_cmpint (e_cal_component_get_status (set->next->data), ==, I_CAL_STATUS_CANCELLED);
  g_slist_free_full (set, g_object_unref);
  gcal_test_calendar_transport_clear ();
}

/* #29 R8: a series the calendar does not have is G_IO_ERROR_NOT_FOUND,
 * never EDS's raw OBJECT_NOT_FOUND (a server calendar's failed read gives
 * that too), and any other failure is passed on as it is. */
static void
series_miss_is_not_found (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  for (guint i = 0; i < 2; i++)
    {
      GAsyncResult *pending = NULL;
      gcal_calendar_write_backend_lookup_series_async (writer, calendar, "requested-event@example.org", NULL, completed, &pending);
      if (i == 0)
        gcal_test_calendar_complete_lookup (NULL); /* EDS: OBJECT_NOT_FOUND */
      else
        gcal_test_calendar_fail_lookup (G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GError) error = NULL;
      g_assert_null (gcal_calendar_write_backend_lookup_series_finish (writer, result, &error));
      if (i == 0)
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
      else
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    }
  gcal_test_calendar_transport_clear ();
}

/* #38: what a removal of occurrences left, judged from the whole series
 * (a weekly series of four from Nov 5, 15:00 UTC, unless a case says
 * otherwise). The occurrence removed is gone when its series no longer holds
 * it: an EXDATE, a cut rule, a cancelled override. A set that cannot be judged
 * is NOT_SUPPORTED, never a guess; a series the calendar does not have is
 * NOT_FOUND; a failed read passes through. Nothing is written. */
#define OCC_EVENT(identity, times, rest) \
  "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\n" identity times rest "SUMMARY:Series\r\nEND:VEVENT\r\n"
#define OCC_MASTER(rest) OCC_EVENT ("", "DTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\n", rest)
#define OCC_ZONED_MASTER(rest) \
  OCC_EVENT ("", "DTSTART;TZID=America/New_York:20261025T090000\r\nDTEND;TZID=America/New_York:20261025T100000\r\n", rest)
#define OCC_STORED(rid, start, rest) OCC_EVENT ("RECURRENCE-ID" rid "\r\n", "DTSTART:" start "\r\nDURATION:PT1H\r\n", rest)
/* A stored occurrence of a series in Paris, moved an hour later. */
#define OCC_PARIS_STORED(rid) \
  OCC_EVENT ("RECURRENCE-ID;TZID=Europe/Paris:" rid "\r\n", "DTSTART;TZID=Europe/Paris:20261112T160000\r\nDURATION:PT1H\r\n", "")
/* The same occurrence written again in New York (09:00 is 14:00 UTC). */
#define OCC_NEW_YORK_STORED \
  OCC_EVENT ("RECURRENCE-ID;TZID=America/New_York:20261112T090000\r\n", "DTSTART;TZID=America/New_York:20261112T100000\r\nDURATION:PT1H\r\n", "")
#define OCC_SET(events) "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n" events "END:VCALENDAR\r\n"
#define OCC_WEEKLY "RRULE:FREQ=WEEKLY;COUNT=4\r\n"
typedef struct
{
  const char *name;
  GcalRecurrenceModType mod;
  const char *rid;
  /* The series as the calendar holds it; NULL: it has none. */
  const char *set;
  gboolean read_fails;
  /* A GcalCalendarOccurrencesState, or -1 for @error. */
  gint state;
  GIOErrorEnum error;
} OccurrenceCase;
static const OccurrenceCase occurrence_cases[] = {
  { "this-projected", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z", OCC_SET (OCC_MASTER (OCC_WEEKLY)), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "this-exdate", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY "EXDATE:20261112T150000Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* How Google keeps a deleted occurrence. */
  { "this-cancelled-override", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) OCC_STORED (":20261112T150000Z", "20261112T150000Z", "STATUS:CANCELLED\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "this-detached", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) OCC_STORED (":20261112T150000Z", "20261112T170000Z", "")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* A UTC RECURRENCE-ID against a series in a zone (Nov 1, 09:00 EST). */
  { "this-zoned", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261101T140000Z", OCC_SET (OCC_ZONED_MASTER (OCC_WEEKLY)), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "this-zoned-exdate", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261101T140000Z",
    OCC_SET (OCC_ZONED_MASTER (OCC_WEEKLY "EXDATE;TZID=America/New_York:20261101T090000\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "this-floating-rid", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261101T090000", OCC_SET (OCC_ZONED_MASTER (OCC_WEEKLY)), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* Read in its master's zone, a floating one found is there; not found, it
   * may have named another zone, so nothing is proven (review M2). */
  { "this-floating-rid-gone", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261101T090000",
    OCC_SET (OCC_ZONED_MASTER (OCC_WEEKLY "EXDATE;TZID=America/New_York:20261101T090000\r\n")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "future-floating-rid-gone", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261101T090000",
    OCC_SET (OCC_ZONED_MASTER ("RRULE:FREQ=WEEKLY;UNTIL=20261101T135959Z\r\n")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  /* A floating series reads a floating one as it is. */
  { "this-floating-series-gone", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000",
    OCC_SET (OCC_EVENT ("", "DTSTART:20261105T150000\r\nDTEND:20261105T160000\r\n", OCC_WEEKLY "EXDATE:20261112T150000\r\n")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "this-all-day", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112",
    OCC_SET (OCC_EVENT ("", "DTSTART;VALUE=DATE:20261105\r\nDTEND;VALUE=DATE:20261106\r\n", OCC_WEEKLY)), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* A master that no longer repeats still makes its DTSTART (review M1): the
   * first occurrence is there when the series became that one event, ... */
  { "this-singleton", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261105T150000Z", OCC_SET (OCC_MASTER ("")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* ... gone when it is excluded, and any other one is gone. */
  { "this-singleton-exdate", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261105T150000Z",
    OCC_SET (OCC_MASTER ("EXDATE:20261105T150000Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "this-singleton-elsewhere", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z", OCC_SET (OCC_MASTER ("")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "future-singleton", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261105T150000Z", OCC_SET (OCC_MASTER ("")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "future-singleton-before", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261112T150000Z", OCC_SET (OCC_MASTER ("")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* EDS cuts the rule just before the occurrence removed. */
  { "future-until", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=WEEKLY;UNTIL=20261119T145959Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* ... or lowers its COUNT. */
  { "future-count", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=WEEKLY;COUNT=2\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "future-count-left", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z", OCC_SET (OCC_MASTER (OCC_WEEKLY)), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "future-infinite", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=WEEKLY\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "future-rdate-after", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=WEEKLY;UNTIL=20261119T145959Z\r\nRDATE:20261203T150000Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "future-rdate-before", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=WEEKLY;UNTIL=20261119T145959Z\r\nRDATE:20261106T150000Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* A later stored occurrence that the removal left. */
  { "future-override-after", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=WEEKLY;UNTIL=20261119T145959Z\r\n") OCC_STORED (":20261126T150000Z", "20261126T170000Z", "")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* Every later meeting of the uncut rule is a cancelled stored one. */
  { "future-cancelled-after", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) OCC_STORED (":20261119T150000Z", "20261119T150000Z", "STATUS:CANCELLED\r\n")
             OCC_STORED (":20261126T150000Z", "20261126T150000Z", "STATUS:CANCELLED\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* The next meeting is two years later: found past the first year. */
  { "future-sparse", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20281105T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=YEARLY;INTERVAL=2\r\nEXDATE:20281105T150000Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* A bounded rule is followed to its end, however far. */
  { "future-bounded-far", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261105T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=YEARLY;INTERVAL=150;COUNT=2\r\nEXDATE:20261105T150000Z\r\n")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* An endless rule with nothing in a century cannot be judged. */
  { "future-unbounded-none", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261105T150000Z",
    OCC_SET (OCC_MASTER ("RRULE:FREQ=YEARLY;INTERVAL=150\r\nEXDATE:20261105T150000Z\r\n")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "future-all-day-until", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119",
    OCC_SET (OCC_EVENT ("", "DTSTART;VALUE=DATE:20261105\r\nDTEND;VALUE=DATE:20261106\r\n", "RRULE:FREQ=WEEKLY;UNTIL=20261118\r\n")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* Without a master, only the stored occurrences count. */
  { "no-master", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_STORED (":20261112T150000Z", "20261112T170000Z", "")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "no-master-gone", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261119T150000Z",
    OCC_SET (OCC_STORED (":20261112T150000Z", "20261112T170000Z", "")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "no-master-future", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261105T150000Z",
    OCC_SET (OCC_STORED (":20261112T150000Z", "20261112T170000Z", "")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  /* Review M2: without a master, a RECURRENCE-ID is compared only with stored
   * ones of its own kind. Recovery passes a zoned one as the UTC instant it
   * names (Nov 12, 15:00 Paris is 14:00 UTC), so the same occurrence is found
   * however it is written today, in Paris or in New York (09:00). */
  { "no-master-zoned", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T140000Z", OCC_SET (OCC_PARIS_STORED ("20261112T150000")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "no-master-zoned-future", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261112T140000Z", OCC_SET (OCC_PARIS_STORED ("20261112T150000")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "no-master-reencoded", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T140000Z", OCC_SET (OCC_NEW_YORK_STORED),
    FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "no-master-reencoded-future", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261112T140000Z", OCC_SET (OCC_NEW_YORK_STORED),
    FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "no-master-zoned-gone", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261119T140000Z", OCC_SET (OCC_PARIS_STORED ("20261112T150000")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  { "no-master-zoned-future-gone", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261112T140100Z", OCC_SET (OCC_PARIS_STORED ("20261112T150000")),
    FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* A floating one is never given the zone today's records name: 15:00 New
   * York would miss the occurrence, still there at 09:00 New York. */
  { "no-master-zoned-floating-rid", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000", OCC_SET (OCC_PARIS_STORED ("20261112T150000")),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "no-master-reencoded-floating-rid", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000", OCC_SET (OCC_NEW_YORK_STORED),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "no-master-reencoded-floating-rid-future", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261112T150000", OCC_SET (OCC_NEW_YORK_STORED),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  /* Floating with floating compares as it is. */
  { "no-master-floating", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000",
    OCC_SET (OCC_EVENT ("RECURRENCE-ID:20261112T150000\r\n", "DTSTART:20261112T160000\r\nDURATION:PT1H\r\n", "")), FALSE, GCAL_CALENDAR_OCCURRENCES_PRESENT },
  { "no-master-floating-gone", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261119T150000",
    OCC_SET (OCC_EVENT ("RECURRENCE-ID:20261112T150000\r\n", "DTSTART:20261112T160000\r\nDURATION:PT1H\r\n", "")), FALSE, GCAL_CALENDAR_OCCURRENCES_ABSENT },
  /* Stored ones that name different zones, or another kind of time, leave a
   * RECURRENCE-ID without a master unreadable. */
  { "no-master-mixed-zones", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000",
    OCC_SET (OCC_PARIS_STORED ("20261112T150000")
             OCC_EVENT ("RECURRENCE-ID;TZID=America/New_York:20261119T090000\r\n", "DTSTART;TZID=America/New_York:20261119T100000\r\nDURATION:PT1H\r\n", "")),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "no-master-local-rid-utc-stored", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000",
    OCC_SET (OCC_STORED (":20261112T150000Z", "20261112T170000Z", "")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "no-master-timed-rid-date-stored", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_EVENT ("RECURRENCE-ID;VALUE=DATE:20261112\r\n", "DTSTART;VALUE=DATE:20261113\r\nDTEND;VALUE=DATE:20261114\r\n", "")),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "range-override", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261119T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) OCC_STORED (";RANGE=THISANDFUTURE:20261112T150000Z", "20261112T170000Z", "")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "two-masters", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) OCC_MASTER ("RRULE:FREQ=DAILY;COUNT=4\r\n")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "two-matches", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) OCC_STORED (":20261112T150000Z", "20261112T170000Z", "")
             OCC_STORED (":20261112T150000Z", "20261112T180000Z", "")), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "uid-mismatch", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z",
    OCC_SET (OCC_MASTER (OCC_WEEKLY) "BEGIN:VEVENT\r\nUID:other@example.org\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T150000Z\r\nDURATION:PT1H\r\nEND:VEVENT\r\n"),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "invalid-rid", GCAL_RECURRENCE_MOD_THIS_ONLY, "not-a-time", OCC_SET (OCC_MASTER (OCC_WEEKLY)), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  { "date-rid-timed-series", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112", OCC_SET (OCC_MASTER (OCC_WEEKLY)), FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  /* A zone this client does not know (a fresh client after a restart). */
  { "unknown-tzid", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T090000",
    OCC_SET (OCC_EVENT ("", "DTSTART;TZID=Calendar/Only-Zone:20261105T090000\r\nDTEND;TZID=Calendar/Only-Zone:20261105T100000\r\n", OCC_WEEKLY)),
    FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
  /* EDS removes a series whole when nothing would be left of it. */
  { "series-miss", GCAL_RECURRENCE_MOD_THIS_ONLY, "20261112T150000Z", NULL, FALSE, -1, G_IO_ERROR_NOT_FOUND },
  { "read-fails", GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, "20261119T150000Z", NULL, TRUE, -1, G_IO_ERROR_TIMED_OUT },
  /* A whole series is not judged by one occurrence: nothing is read. */
  { "whole-series-not-checked", GCAL_RECURRENCE_MOD_ALL, "20261112T150000Z", NULL, FALSE, -1, G_IO_ERROR_NOT_SUPPORTED },
};
static void
check_occurrences (gconstpointer data)
{
  const OccurrenceCase *c = data;
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  GAsyncResult *pending = NULL;
  gcal_calendar_write_backend_check_occurrences_async (writer, calendar, "requested-event@example.org", c->rid, c->mod, NULL, completed, &pending);
  if (c->mod == GCAL_RECURRENCE_MOD_ALL)
    g_assert_null (gcal_test_calendar_transport.lookup_task);
  else
    {
      /* The series is read whole, never the occurrence alone. */
      g_assert_cmpuint (gcal_test_calendar_transport.uid_set_lookups, ==, 1);
      g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, 1);
      if (c->read_fails)
        gcal_test_calendar_fail_lookup (G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
      else
        gcal_test_calendar_complete_lookup (c->set); /* NULL: EDS's OBJECT_NOT_FOUND */
    }
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  GcalCalendarOccurrencesState state = (GcalCalendarOccurrencesState) 99;
  gboolean judged = gcal_calendar_write_backend_check_occurrences_finish (writer, result, &state, &error);
  g_test_message ("%s: judged=%d state=%d error=%s", c->name, judged, state, error ? error->message : "none");
  if (c->state >= 0)
    {
      g_assert_no_error (error);
      g_assert_true (judged);
      g_assert_cmpint (state, ==, c->state);
    }
  else
    {
      g_assert_false (judged);
      g_assert_error (error, G_IO_ERROR, c->error);
    }
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes, ==, 0);
  gcal_test_calendar_transport_clear ();
}

static void
stored_exception_remove_uses_only_this (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (ECalComponent) detached = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T170000Z\r\nDTEND:20261112T180000Z\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;
  gcal_calendar_write_backend_run_async (writer, GCAL_CALENDAR_WRITE_REMOVE, calendar, NULL,
    detached, GCAL_RECURRENCE_MOD_ONLY_THIS_STORED, NULL, completed, &pending);
  g_assert_cmpint (gcal_test_calendar_transport.last_remove_mod, ==, E_CAL_OBJ_MOD_ONLY_THIS);
  g_assert_cmpstr (gcal_test_calendar_transport.last_remove_rid, ==, "20261112T150000Z");
  gcal_test_calendar_complete_remove (TRUE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, NULL);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  gcal_test_calendar_transport_clear ();
}

/* A "this and future" edit of a later meeting, saved natively. EDS gives the
 * opened meeting a UTC RECURRENCE-ID; the meetings are what the CalDAV/Google
 * backend stores from what it was sent (#14). */
typedef struct
{
  const char *backend, *zone, *start, *rule, *occurrence, *utc_rid;
  const char *past, *future;
  /* Whether the RECURRENCE-ID goes out in the series' zone. */
  gboolean zoned;
  /* Whether the series read fails, or the save is cancelled during it. */
  gboolean read_fails, cancelled;
  /* An exception the zoned form sends in the series' zone instead (#15). */
  const char *utc_exception, *zoned_exception;
  /* The edit's own rule, when it changes the stored one. */
  const char *occurrence_rule;
  /* Sent in UTC, but nothing to put back in the zone (#19). */
  gboolean no_rezone;
  /* Put back, EDS would show other meetings than the series had, or that
   * cannot be checked: nothing is written, and the split waits (#19). */
  gboolean unsafe;
} FutureSplitCase;

static const FutureSplitCase future_split_cases[] = {
  /* 0: New York, DST ends Nov 1: in UTC the future drifts an hour and, with
   * a DATE UNTIL, loses its Nov 16 meeting. */
  { "caldav", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261026T220000", "20261027T020000Z",
    "20261020T020000Z", "20261027T020000Z 20261103T030000Z 20261110T030000Z 20261117T030000Z", TRUE },
  /* 1: as 0 with COUNT: the drift alone. */
  { "caldav", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;COUNT=5", "20261026T220000", "20261027T020000Z",
    "20261020T020000Z", "20261027T020000Z 20261103T030000Z 20261110T030000Z 20261117T030000Z", TRUE },
  /* 2: as 0 on a calendar Google set up under its older backend name. */
  { "google", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261026T220000", "20261027T020000Z",
    "20261020T020000Z", "20261027T020000Z 20261103T030000Z 20261110T030000Z 20261117T030000Z", TRUE },
  /* 3: Tokyo, east of UTC with no DST, a DATE UNTIL. */
  { "caldav", "Asia/Tokyo", "20261102T080000", "RRULE:FREQ=WEEKLY;UNTIL=20261123", "20261116T080000", "20261115T230000Z",
    "20261101T230000Z 20261108T230000Z", "20261115T230000Z 20261122T230000Z", TRUE },
  /* 4: London in winter, UTC+0: EDS would read the zoned RECURRENCE-ID as
   * this very meeting and start the future series with no zone at all.
   * Sent as it is. */
  { "caldav", "Europe/London", "20261102T120000", "RRULE:FREQ=WEEKLY;COUNT=4", "20261109T120000", "20261109T120000Z",
    "20261102T120000Z", "20261109T120000Z 20261116T120000Z 20261123T120000Z", FALSE },
  /* 5: Berlin, split at the last meeting of a UTC UNTIL: in the zone's form
   * EDS's truncation would miss it and it would show twice. Sent as it is. */
  { "caldav", "Europe/Berlin", "20261019T003000", "RRULE:FREQ=WEEKLY;UNTIL=20261115T233000Z", "20261116T003000", "20261115T233000Z",
    "20261018T223000Z 20261025T233000Z 20261101T233000Z 20261108T233000Z", "20261115T233000Z", FALSE },
  /* 6: as 0 when the stored series cannot be read: sent as it is, then the
   * new series put back in its zone (#19). */
  { "caldav", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261026T220000", "20261027T020000Z",
    "20261020T020000Z", "20261027T020000Z 20261103T030000Z 20261110T030000Z 20261117T030000Z", FALSE, TRUE },
  /* 7: as 0 cancelled while the series is read: nothing is sent. */
  { "caldav", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261026T220000", "20261027T020000Z",
    NULL, NULL, FALSE, FALSE, TRUE },
  /* 8: as 0 from the first meeting, which EDS edits as the whole series:
   * sent as it is. */
  { "caldav", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261019T220000", "20261020T020000Z",
    NULL, NULL, FALSE },
  /* 9: as 0 on a local calendar, which converts the RECURRENCE-ID itself:
   * sent exactly as today, without reading the series. */
  { "local", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261026T220000", "20261027T020000Z",
    NULL, NULL, FALSE },
  /* 10 (#15): Tokyo, twice a day, UTC EXDATEs before and after the edited
   * meeting: EDS would keep the later one out of the new series. */
  { "caldav", "Asia/Tokyo", "20261121T080000", "RRULE:FREQ=DAILY;BYHOUR=8,11;UNTIL=20261124T030000Z\r\nEXDATE:20261121T020000Z\r\nEXDATE:20261123T020000Z", "20261123T080000", "20261122T230000Z",
    "20261120T230000Z 20261121T230000Z 20261122T020000Z", "20261122T230000Z 20261123T230000Z 20261124T020000Z", TRUE,
    FALSE, FALSE, "EXDATE:20261121T020000Z\r\nEXDATE:20261123T020000Z", "EXDATE;TZID=Asia/Tokyo:20261121T110000\r\nEXDATE;TZID=Asia/Tokyo:20261123T110000" },
  /* 11 (#15): Tokyo, daily, edited from Nov 23 on into twice a day with a
   * COUNT: EDS counts the new rule's meetings before the edited one as wall
   * times, which the zoned form keeps right. */
  { "caldav", "Asia/Tokyo", "20261121T080000", "RRULE:FREQ=DAILY;COUNT=6", "20261123T080000", "20261122T230000Z",
    "20261120T230000Z 20261121T230000Z", "20261122T230000Z 20261123T020000Z 20261123T230000Z 20261124T020000Z 20261124T230000Z 20261125T020000Z", TRUE,
    FALSE, FALSE, NULL, NULL, "RRULE:FREQ=DAILY;BYHOUR=8,11;COUNT=10" },
  /* 12 (#15): Berlin, hourly into the end of DST, a UTC EXDATE in the first
   * of the two 02:00s, an hour after the edited meeting. The zoned form
   * cannot be checked to split right: sent as it is, the excluded meeting
   * stays out. */
  { "caldav", "Europe/Berlin", "20261024T220000", "RRULE:FREQ=HOURLY;COUNT=8\r\nEXDATE:20261025T000000Z", "20261025T010000", "20261024T230000Z",
    "20261024T200000Z 20261024T210000Z 20261024T220000Z", "20261024T230000Z 20261025T010000Z 20261025T020000Z 20261025T030000Z", FALSE,
    FALSE, FALSE, NULL, NULL, NULL, TRUE },
  /* 13 (#15 F1): Berlin, hourly from 22:00, edited from 23:00 (22:00Z) on, an
   * hour (the zone's offset) after the first meeting: EDS takes its zoned
   * RECURRENCE-ID for the first meeting and would edit the whole series,
   * past meeting included. Sent as it is. */
  { "caldav", "Europe/Berlin", "20261201T220000", "RRULE:FREQ=HOURLY;COUNT=4", "20261201T230000", "20261201T220000Z",
    "20261201T210000Z", "20261201T220000Z 20261201T230000Z 20261202T000000Z", FALSE, FALSE, FALSE, NULL, NULL, NULL, TRUE },
  /* 14 (#15): Tokyo, twice a day, a Berlin EXDATE after the edited meeting
   * and a UTC RDATE the edit adds: both are sent in Tokyo's zone. */
  { "caldav", "Asia/Tokyo", "20261121T080000", "RRULE:FREQ=DAILY;BYHOUR=8,11;UNTIL=20261125T030000Z\r\nEXDATE;TZID=Europe/Berlin:20261123T030000",
    "20261123T080000", "20261122T230000Z",
    "20261120T230000Z 20261121T020000Z 20261121T230000Z 20261122T020000Z",
    "20261122T230000Z 20261123T230000Z 20261124T020000Z 20261124T050000Z 20261124T230000Z 20261125T020000Z", TRUE, FALSE, FALSE,
    "EXDATE;TZID=Europe/Berlin:20261123T030000\r\nRDATE:20261124T050000Z", "EXDATE;TZID=Asia/Tokyo:20261123T110000\r\nRDATE;TZID=Asia/Tokyo:20261124T140000",
    "RRULE:FREQ=DAILY;BYHOUR=8,11;UNTIL=20261125T030000Z\r\nEXDATE;TZID=Europe/Berlin:20261123T030000\r\nRDATE:20261124T050000Z" },
  /* 15 (#15 F1): as 13, daily at 22:00 and 23:00, where nothing else tells:
   * the zoned form would let EDS edit the whole series. Sent as it is, then
   * the new series, whose BYHOUR EDS reads in UTC, put back in Berlin. */
  { "caldav", "Europe/Berlin", "20261201T220000", "RRULE:FREQ=DAILY;BYHOUR=22,23;COUNT=4", "20261201T230000", "20261201T220000Z",
    "20261201T210000Z", "20261201T220000Z 20261202T210000Z 20261202T220000Z", FALSE },
  /* 16 (#19): London, monthly at noon, split in winter: in UTC the meetings
   * after the change to BST would come an hour late. */
  { "caldav", "Europe/London", "20261102T120000", "RRULE:FREQ=MONTHLY;COUNT=6", "20261202T120000", "20261202T120000Z",
    "20261102T120000Z", "20261202T120000Z 20270102T120000Z 20270202T120000Z 20270302T120000Z 20270402T110000Z", FALSE },
  /* 17 (#19): New York, Tuesdays and Thursdays at 20:00 (01:00 UTC the next
   * day), the series unreadable: in UTC its BYDAY would move every meeting
   * to Mondays and Wednesdays. */
  { "caldav", "America/New_York", "20261103T200000", "RRULE:FREQ=WEEKLY;BYDAY=TU,TH;COUNT=6", "20261110T200000", "20261111T010000Z",
    "20261104T010000Z 20261106T010000Z", "20261111T010000Z 20261113T010000Z 20261118T010000Z 20261120T010000Z", FALSE, TRUE },
  /* 18 (#19): London, daily at 9:00 and 14:00 across the change to BST: in
   * UTC its BYHOUR would keep 09:00Z and 14:00Z. */
  { "caldav", "Europe/London", "20270320T090000", "RRULE:FREQ=DAILY;BYHOUR=9,14;COUNT=20", "20270322T090000", "20270322T090000Z",
    "20270320T090000Z 20270320T140000Z 20270321T090000Z 20270321T140000Z",
    "20270322T090000Z 20270322T140000Z 20270323T090000Z 20270323T140000Z 20270324T090000Z 20270324T140000Z "
    "20270325T090000Z 20270325T140000Z 20270326T090000Z 20270326T140000Z 20270327T090000Z 20270327T140000Z "
    "20270328T080000Z 20270328T130000Z 20270329T080000Z 20270329T130000Z", FALSE },
  /* 19 (#19 F-A): as 6, the edit moving the meetings an hour later: EDS finds
   * no meeting of the edit at its RECURRENCE-ID and keeps its zoned start, so
   * there is nothing to put back. */
  { "caldav", "America/New_York", "20261019T220000", "RRULE:FREQ=WEEKLY;UNTIL=20261116", "20261026T230000", "20261027T020000Z",
    "20261020T020000Z", "20261027T030000Z 20261103T040000Z 20261110T040000Z 20261117T040000Z", FALSE, TRUE, FALSE, NULL, NULL, NULL, TRUE },
  /* 20 (#19 F-B): London in summer, hourly at 9:00 and 10:00: in UTC its
   * BYHOUR would move both meetings an hour. */
  { "caldav", "Europe/London", "20270602T090000", "RRULE:FREQ=HOURLY;BYHOUR=9,10;COUNT=6", "20270603T090000", "20270603T080000Z",
    "20270602T080000Z 20270602T090000Z", "20270603T080000Z 20270603T090000Z 20270604T080000Z 20270604T090000Z", FALSE },
  /* 21 (#19): as 20 in New York, the series unreadable: an hourly rule put
   * back in its zone cannot be checked against it. */
  { "caldav", "America/New_York", "20261102T090000", "RRULE:FREQ=HOURLY;BYHOUR=9,10;COUNT=6", "20261103T090000", "20261103T140000Z",
    "20261102T140000Z 20261102T150000Z", NULL, FALSE, TRUE, FALSE, NULL, NULL, NULL, FALSE, TRUE },
  /* 22 (#19 H4): New York, hourly at 1:00 and 2:00 into the end of DST, the
   * series unreadable: put back, EDS would keep one meeting of five, and an
   * hourly rule cannot be checked without the series. Nothing is written. */
  { "caldav", "America/New_York", "20261030T010000", "RRULE:FREQ=HOURLY;BYHOUR=1,2;COUNT=6", "20261031T020000", "20261031T060000Z",
    "20261030T050000Z 20261030T060000Z 20261031T050000Z", NULL, FALSE, TRUE, FALSE, NULL, NULL, NULL, FALSE, TRUE },
  /* 23 (#19 H3): Berlin, hourly at 1:00, 2:00 and 3:00 into the end of DST:
   * put back, EDS would move the repeated 02:00, unlike the stored series.
   * Nothing is written. */
  { "caldav", "Europe/Berlin", "20261024T010000", "RRULE:FREQ=HOURLY;BYHOUR=1,2,3;COUNT=6", "20261025T010000", "20261024T230000Z",
    "20261023T230000Z 20261024T000000Z 20261024T010000Z", NULL, FALSE, FALSE, FALSE, NULL, NULL, NULL, FALSE, TRUE },
  /* 24 (#19): as 16, the edit giving the future series two more meetings:
   * the stored series no longer tells what it should show, and a monthly
   * rule is put back in its zone all the same. */
  { "caldav", "Europe/London", "20261102T120000", "RRULE:FREQ=MONTHLY;COUNT=6", "20261202T120000", "20261202T120000Z",
    "20261102T120000Z", "20261202T120000Z 20270102T120000Z 20270202T120000Z 20270302T120000Z 20270402T110000Z 20270502T110000Z 20270602T110000Z",
    FALSE, FALSE, FALSE, NULL, NULL, "RRULE:FREQ=MONTHLY;COUNT=8" },
  /* 25 (#21 H4r): as 22 with a readable series. The zoned split itself
   * would lose meetings, so send UTC and refuse the unsafe rezone. */
  { "caldav", "America/New_York", "20261030T010000", "RRULE:FREQ=HOURLY;BYHOUR=1,2;COUNT=6", "20261031T020000", "20261031T060000Z",
    "20261030T050000Z 20261030T060000Z 20261031T050000Z", NULL, FALSE, FALSE, FALSE, NULL, NULL, NULL, FALSE, TRUE },
};

static gboolean
reads_series (const FutureSplitCase *c)
{
  return g_strcmp0 (c->backend, "local") != 0;
}

static void
free_components (gpointer data)
{
  g_slist_free_full (data, g_object_unref);
}

/* @local plus one hour. */
static char *
hour_later (const char *local)
{
  g_autoptr (ICalTime) time = i_cal_time_new_from_string (local);
  i_cal_time_adjust (time, 0, 1, 0, 0);
  return i_cal_time_as_ical_string (time);
}

static gboolean calendar_online, calendar_connected;
/* What a calendar that is not connected reads as (#18 M1: any status but
 * CONNECTED is not connected). */
static ESourceConnectionStatus calendar_unconnected_status = E_SOURCE_CONNECTION_STATUS_DISCONNECTED;

static void
native_future_split_keeps_zone (gconstpointer data)
{
  calendar_online = calendar_connected = TRUE;
  const FutureSplitCase *c = &future_split_cases[GPOINTER_TO_UINT (data)];
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GCancellable) cancellable = g_cancellable_new ();
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), c->backend);
  /* Meetings last an hour: EDS finds no zero-length meeting at a RECURRENCE-ID. */
  g_autofree char *master_end = hour_later (c->start), *occurrence_end = hour_later (c->occurrence);
  g_autofree char *master_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART;TZID=%s:%s\r\nDTEND;TZID=%s:%s\r\n%s\r\nSUMMARY:Weekly\r\nEND:VEVENT\r\n", c->zone, c->start, c->zone, master_end, c->rule);
  g_autofree char *occurrence_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART;TZID=%s:%s\r\nDTEND;TZID=%s:%s\r\n%s\r\nRECURRENCE-ID:%s\r\nSUMMARY:Edited\r\nEND:VEVENT\r\n",
    c->zone, c->occurrence, c->zone, occurrence_end, c->occurrence_rule ? c->occurrence_rule : c->rule, c->utc_rid);
  g_autoptr (ECalComponent) occurrence = e_cal_component_new_from_string (occurrence_ics);
  GAsyncResult *pending = NULL;

  gcal_calendar_write_backend_run_async (writer, GCAL_CALENDAR_WRITE_UPDATE, calendar, NULL, occurrence,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, cancellable, completed, &pending);
  drain ();
  if (gcal_test_calendar_transport.lookup_task)
    {
      g_assert_cmpstr (gcal_test_calendar_transport.last_lookup_uid, ==, "requested-event@example.org");
      if (c->cancelled) g_cancellable_cancel (cancellable);
      if (c->read_fails) gcal_test_calendar_fail_lookup (G_IO_ERROR, G_IO_ERROR_FAILED);
      else
        {
          /* Not gcal_test_calendar_complete_lookup (): that waits for the
           * caller's task, here the write, which waits for its update. */
          g_autoptr (GTask) read = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
          g_task_return_pointer (read, g_slist_prepend (NULL, e_cal_component_new_from_string (master_ics)), free_components);
        }
      drain ();
    }
  if (c->cancelled)
    {
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
      g_assert_null (receipt);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.uid_set_lookups, ==, 1);
      calendar_online = calendar_connected = FALSE;
      gcal_test_calendar_transport_clear ();
      return;
    }
  /* Sent with its UTC RECURRENCE-ID, the new series EDS starts in UTC is put
   * back in the series' zone (#19). */
  gboolean rezones = !c->zoned && reads_series (c) && (c->future || c->unsafe) && !c->no_rezone;
  if (rezones)
    {
      /* #47: first, what is at the edited meeting before the split: none. */
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_nonnull (gcal_test_calendar_transport.query_task);
      g_assert_nonnull (strstr (gcal_test_calendar_transport.last_query, c->utc_rid));
      const char *before[] = { NULL };
      gcal_test_calendar_complete_query (before);
      drain ();
    }
  else
    g_assert_null (gcal_test_calendar_transport.query_task);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  g_assert_cmpint (gcal_test_calendar_transport.last_update_mod, ==, E_CAL_OBJ_MOD_THIS_AND_FUTURE);
  g_assert_nonnull (gcal_test_calendar_transport.updated_component);
  g_autoptr (ICalComponent) sent = i_cal_component_clone (gcal_test_calendar_transport.updated_component);
  g_autoptr (ICalComponent) split_future = NULL;
  if (c->past)
    {
      /* What the CalDAV/Google backend stores from what it was sent. */
      g_autoptr (ICalComponent) master = i_cal_component_new_from_string (master_ics);
      g_autoptr (ICalComponent) past = series_backend_meta_split (master, sent, &split_future);
      g_assert_nonnull (past); g_assert_nonnull (split_future);
      g_autofree char *past_meetings = series_backend_meetings (past);
      g_assert_cmpstr (past_meetings, ==, c->past);
    }
  /* Only the RECURRENCE-ID changes, and only its form. */
  ICalProperty *rid_property = i_cal_component_get_first_property (sent, I_CAL_RECURRENCEID_PROPERTY);
  ICalParameter *tzid = i_cal_property_get_first_parameter (rid_property, I_CAL_TZID_PARAMETER);
  g_autofree char *rid_tzid = tzid ? g_strdup (i_cal_parameter_get_tzid (tzid)) : NULL;
  g_clear_object (&tzid);
  g_autofree char *rid_value = i_cal_property_get_value_as_string (rid_property);
  g_object_unref (rid_property);
  if (c->zoned)
    {
      g_assert_cmpstr (rid_tzid, ==, c->zone);
      g_assert_cmpstr (rid_value, ==, c->occurrence);
    }
  else
    {
      g_assert_null (rid_tzid);
      g_assert_cmpstr (rid_value, ==, c->utc_rid);
    }
  g_autoptr (ICalComponent) rest = i_cal_component_clone (sent);
  g_autoptr (ICalComponent) expected_rest = i_cal_component_clone (e_cal_component_get_icalcomponent (occurrence));
  ICalProperty *drop = i_cal_component_get_first_property (rest, I_CAL_RECURRENCEID_PROPERTY);
  i_cal_component_remove_property (rest, drop); g_object_unref (drop);
  drop = i_cal_component_get_first_property (expected_rest, I_CAL_RECURRENCEID_PROPERTY);
  i_cal_component_remove_property (expected_rest, drop); g_object_unref (drop);
  g_autofree char *rest_text = i_cal_component_as_ical_string (rest), *expected_text = i_cal_component_as_ical_string (expected_rest);
  if (c->zoned && c->utc_exception)
    {
      /* The same instant, as a wall time in the series' zone. */
      g_autoptr (GString) zoned_text = g_string_new (expected_text);
      g_assert_cmpuint (g_string_replace (zoned_text, c->utc_exception, c->zoned_exception, 0), ==, 1);
      g_free (expected_text); expected_text = g_string_free (g_steal_pointer (&zoned_text), FALSE);
    }
  g_assert_cmpstr (rest_text, ==, expected_text);
  /* The caller's snapshot is never changed. */
  g_autofree char *snapshot_rid = e_cal_component_get_recurid_as_string (occurrence);
  g_assert_cmpstr (snapshot_rid, ==, c->utc_rid);
  g_assert_cmpuint (gcal_test_calendar_transport.uid_set_lookups, ==, reads_series (c) ? 1 : 0);

  gcal_test_calendar_complete_update (TRUE);
  drain ();
  if (rezones)
    {
      /* EDS gave the new series a UID of its own, which the write does not
       * tell: the one series that appeared at the edited meeting since the
       * read before the split is it (#47). Put back in its zone, guarded,
       * unless that would show other meetings. */
      g_assert_nonnull (gcal_test_calendar_transport.query_task);
      g_assert_nonnull (strstr (gcal_test_calendar_transport.last_query, c->utc_rid));
      i_cal_component_set_uid (split_future, "native-future@example.org");
      g_autofree char *stored = i_cal_component_as_ical_string (split_future);
      const char *events[] = { stored, NULL };
      gcal_test_calendar_complete_query (events);
      drain ();
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, c->unsafe ? 1 : 2);
      if (!c->unsafe)
        {
          g_assert_cmpstr (i_cal_component_get_uid (gcal_test_calendar_transport.updated_component), ==, "native-future@example.org");
          g_assert_cmpint (gcal_test_calendar_transport.last_update_flags, ==, E_CAL_OPERATION_FLAG_CONFLICT_FAIL);
          g_assert_cmpint (gcal_test_calendar_transport.last_update_mod, ==, E_CAL_OBJ_MOD_ALL);
          g_autofree char *rezoned_meetings = series_backend_meetings (gcal_test_calendar_transport.updated_component);
          g_assert_cmpstr (rezoned_meetings, ==, c->future);
          gcal_test_calendar_complete_update (TRUE);
          drain ();
        }
    }
  else
    g_assert_null (gcal_test_calendar_transport.query_task);
  /* c->future is what the series shows in its zone. */
  if (c->future && !rezones)
    {
      g_autofree char *future_meetings = series_backend_meetings (split_future);
      g_assert_cmpstr (future_meetings, ==, c->future);
    }
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, NULL);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  g_assert_cmpstr (receipt->source_event_uid, ==, "requested-event@example.org");
  g_assert_cmpstr (receipt->future_event_uid, ==, rezones ? "native-future@example.org" : NULL);
  if (rezones && !c->unsafe)
    g_assert_null (receipt->future_zone_pending);
  else if (rezones)
    {
      g_assert_error (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED);
      if (!c->read_fails)
        {
          /* #21: what the series showed, for a later try by UID. */
          g_assert_nonnull (receipt->future_expected);
          g_assert_true (g_str_has_prefix (receipt->future_expected, "sha256:"));
        }
    }
  else
    g_assert_null (receipt->future_zone_pending);
  calendar_online = calendar_connected = FALSE;
  gcal_test_calendar_transport_clear ();
}

static guint refreshes;
/* When set, only the calendar of this source UID is offline, or online but
 * not connected; every other one is connected. Unset, calendar_online and
 * calendar_connected hold for all. */
static const char *offline_calendar, *unconnected_calendar;
/* Source UIDs that read connected whatever the above says (#49: one
 * calendar of a move connecting before the other). */
static GHashTable *now_connected;
/* While non-zero, that many status reads answer CONNECTED, then the above
 * holds again (#49: connected at the wait, not at the re-check). */
static guint connected_reads;
/* The source UID of the last calendar asked to connect. */
static char *refreshed_calendar;
gboolean __wrap_e_client_is_online (EClient *client);
gboolean __wrap_e_client_is_online (EClient *client)
{
  if (offline_calendar || unconnected_calendar)
    return g_strcmp0 (e_source_get_uid (e_client_get_source (client)), offline_calendar) != 0;
  return calendar_online;
}
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source);
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source)
{
  if (connected_reads)
    {
      connected_reads--;
      return E_SOURCE_CONNECTION_STATUS_CONNECTED;
    }
  if (now_connected && g_hash_table_contains (now_connected, e_source_get_uid (source)))
    return E_SOURCE_CONNECTION_STATUS_CONNECTED;
  if (offline_calendar || unconnected_calendar)
    return g_strcmp0 (e_source_get_uid (source), offline_calendar) && g_strcmp0 (e_source_get_uid (source), unconnected_calendar)
           ? E_SOURCE_CONNECTION_STATUS_CONNECTED : E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  return calendar_connected ? E_SOURCE_CONNECTION_STATUS_CONNECTED : calendar_unconnected_status;
}
/* How EDS answers a refresh asked with a callback: at once with an error
 * (connecting failed, the default), or held for the test to answer. */
static gboolean refresh_held;
/* Refreshes asked with a callback, and those held, oldest first. */
static guint refresh_callbacks;
static GPtrArray *held_refreshes;
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  refreshes++;
  g_free (refreshed_calendar);
  refreshed_calendar = g_strdup (e_source_get_uid (e_client_get_source (client)));
  if (!callback)
    return;
  refresh_callbacks++;
  GTask *task = g_task_new (client, cancel, callback, data);
  if (!refresh_held)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND, "Fixture cannot connect");
      g_object_unref (task);
      return;
    }
  if (!held_refreshes)
    held_refreshes = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (held_refreshes, task);
}
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error);
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}
/* The newest held refresh, still held. */
static GTask *
held_refresh (void)
{
  g_assert_nonnull (held_refreshes);
  g_assert_cmpuint (held_refreshes->len, >, 0);
  return g_ptr_array_index (held_refreshes, held_refreshes->len - 1);
}
/* Answers the newest held refresh: done, or failed with @error (taken). */
static void
answer_refresh (GError *error)
{
  g_autoptr (GTask) task = g_object_ref (held_refresh ());
  g_ptr_array_remove_index (held_refreshes, held_refreshes->len - 1);
  if (error)
    g_task_return_error (task, error);
  else
    g_task_return_boolean (task, TRUE);
}
/* Ends a test's refreshes: any still held is answered cancelled, as EDS
 * answers one cancelled; that late answer must change nothing. */
static void
refresh_reset (void)
{
  while (held_refreshes && held_refreshes->len)
    answer_refresh (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Fixture refresh cancelled"));
  drain ();
  g_clear_pointer (&held_refreshes, g_ptr_array_unref);
  g_clear_pointer (&now_connected, g_hash_table_unref);
  refresh_held = FALSE;
  refresh_callbacks = refreshes = connected_reads = 0;
}

typedef struct
{
  const char *offline, *unconnected;
  /* Backend of the source and of the destination calendar. */
  const char *source_backend, *destination_backend;
  /* The snapshot still repeats. */
  gboolean repeating;
  /* 0: created in the destination, then removed from the source; else
   * nothing sent, this G_IO_ERROR. */
  gint error;
  /* The calendar asked to connect, for a later try, or NULL. */
  const char *refreshed;
} MoveCase;
static const MoveCase move_cases[] = {
  /* 0-2 (#26): a series made single and moved needs both calendars to reach
   * their servers. */
  { "source", NULL, "caldav", "caldav", FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, NULL },
  { "destination", NULL, "caldav", "caldav", FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, NULL },
  { NULL, "destination", "caldav", "caldav", FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, "destination" },
  /* 3: both connected: moved. */
  { NULL, NULL, "caldav", "caldav", FALSE, 0, NULL },
  /* 4-5: a local calendar is always reachable; the other one still counts. */
  { "destination", NULL, "caldav", "local", FALSE, 0, NULL },
  { "destination", NULL, "local", "caldav", FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, NULL },
  /* 6: a move that still repeats stays unsupported, offline too. */
  { "source", NULL, "caldav", "caldav", TRUE, G_IO_ERROR_NOT_SUPPORTED, NULL },
};

/* #26: a move to another calendar, sent online only, is not left for EDS to
 * send later by either calendar. */
static void
online_move_needs_both_calendars (gconstpointer data)
{
  const MoveCase *c = &move_cases[GPOINTER_TO_UINT (data)];
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) source = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (model), 1);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (ECalComponent) event = e_cal_component_new_from_string (c->repeating
    ? "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\n"
      "DTEND:20261116T130000Z\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nSUMMARY:Moved\r\nEND:VEVENT\r\n"
    : "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\n"
      "DTEND:20261116T130000Z\r\nSUMMARY:Moved\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source), E_SOURCE_EXTENSION_CALENDAR), c->source_backend);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (destination), E_SOURCE_EXTENSION_CALENDAR), c->destination_backend);
  gcal_calendar_write_backend_set_reconnect_bounds (writer, 200, 50);
  calendar_online = calendar_connected = TRUE;
  offline_calendar = c->offline; unconnected_calendar = c->unconnected;
  refreshes = 0; g_clear_pointer (&refreshed_calendar, g_free);
  gcal_calendar_write_backend_run_online_async (writer, GCAL_CALENDAR_WRITE_MOVE, source, gcal_calendar_get_source (destination),
                                                event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  g_assert_cmpuint (refreshes, ==, c->refreshed ? 1 : 0);
  g_assert_cmpstr (refreshed_calendar, ==, c->refreshed);
  /* #49: not connected, the move waits for that calendar to connect, which
   * fails here (the fixture's refresh). */
  if (c->error)
    {
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
      g_assert_null (receipt);
      g_assert_error (error, G_IO_ERROR, c->error);
      g_assert_cmpuint (refresh_callbacks, ==, c->refreshed ? 1 : 0);
      g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.removes, ==, 0);
    }
  else
    {
      g_assert_null (pending);
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
      g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
      gcal_test_calendar_complete_create ("destination-event@example.org");
      drain ();
      g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
      gcal_test_calendar_complete_remove (TRUE);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, NULL);
      g_assert_nonnull (receipt);
      g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
      g_assert_cmpstr (receipt->destination_uid, ==, "destination");
    }
  calendar_online = calendar_connected = FALSE;
  offline_calendar = unconnected_calendar = NULL;
  g_clear_pointer (&refreshed_calendar, g_free);
  refresh_reset ();
  gcal_test_calendar_transport_clear ();
}

/* #22, #26: which writes go out online only. */
static void
needs_online_kinds (void)
{
  g_autoptr (ECalComponent) series = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:series@example.org\r\n"
    "DTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nEND:VEVENT\r\n");
  g_autoptr (ECalComponent) single = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:series@example.org\r\n"
    "DTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nEND:VEVENT\r\n");
  g_assert_true (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_MOVE, series, single));
  g_assert_true (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_MOVE, single, series));
  g_assert_true (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_MOVE, NULL, series));
  g_assert_false (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_MOVE, single, single));
  g_assert_true (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_UPDATE, series, single));
  g_assert_false (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_UPDATE, single, single));
  g_assert_false (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_CREATE, NULL, series));
  g_assert_false (gcal_calendar_write_backend_needs_online (GCAL_CALENDAR_WRITE_REMOVE, series, series));
}

/* #20, end to end: a plain "this and future" change saved through the one
 * save path, on a CalDAV calendar offline (0) or online but not connected
 * (1). The series is read; then nothing is sent, and the save says why. */
static void
event_save_split_not_sent (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  calendar_online = mode == 1; calendar_connected = FALSE; refreshes = 0;
  gcal_calendar_write_backend_set_reconnect_bounds (writer, 200, 50);
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (manager)), calendar);
  const char *master_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Weekly\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) occurrence = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\n"
    "RECURRENCE-ID:20261116T120000Z\r\nSUMMARY:Weekly\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) original = gcal_event_new (calendar, occurrence, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Future meetings");
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_NONE };
  GAsyncResult *pending = NULL;
  gcal_event_save_async (manager, NULL, original, edited, calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, completed, &pending);
  drain ();
  g_autoptr (GTask) read = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
  g_assert_nonnull (read);
  g_task_return_pointer (read, g_slist_prepend (NULL, e_cal_component_new_from_string (master_ics)), free_components);
  drain ();
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  gboolean committed = TRUE;
  g_autoptr (GcalConferenceOperation) op = gcal_event_save_finish (result, &committed, &error);
  g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
  g_assert_false (committed);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  /* Online but not connected, the save waits for EDS to connect, which
   * fails here (#49). */
  g_assert_cmpuint (refreshes, ==, mode == 1 ? 1 : 0);
  g_assert_cmpuint (refresh_callbacks, ==, mode == 1 ? 1 : 0);
  calendar_online = calendar_connected = FALSE;
  refresh_reset ();
  gcal_test_calendar_transport_clear ();
}

/* #22, end to end: a change to one meeting (MOD_THIS_ONLY) or to the whole
 * series (MOD_ALL) of a repeating event, saved through the one save path.
 * @data: mod * 10 + mode; mode 0: CalDAV offline, 1: CalDAV online but not
 * connected (nothing is sent, the save says why); 2: a local calendar
 * offline (sent as before). */
static void
event_save_series_change_not_sent (gconstpointer data)
{
  GcalRecurrenceModType mod = GPOINTER_TO_UINT (data) / 10;
  guint mode = GPOINTER_TO_UINT (data) % 10;
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR),
                                     mode == 2 ? "local" : "caldav");
  calendar_online = mode == 1; calendar_connected = FALSE; refreshes = 0;
  gcal_calendar_write_backend_set_reconnect_bounds (writer, 200, 50);
  g_autoptr (GcalManager) manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", writer, NULL);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (manager)), calendar);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (mod == GCAL_RECURRENCE_MOD_ALL ?
    "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261102T120000Z\r\nDTEND:20261102T130000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Weekly\r\nEND:VEVENT\r\n" :
    "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\n"
    "DTEND:20261116T130000Z\r\nRECURRENCE-ID:20261116T120000Z\r\nSUMMARY:Weekly\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) original = gcal_event_new (calendar, component, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (original);
  gcal_event_set_summary (edited, "Changed");
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_NONE };
  GAsyncResult *pending = NULL;
  gcal_event_save_async (manager, NULL, original, edited, calendar, &choice, mod, NULL, completed, &pending);
  drain ();
  if (mode == 2)
    gcal_test_calendar_complete_update (TRUE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  gboolean committed = !(mode == 2);
  g_autoptr (GcalConferenceOperation) op = gcal_event_save_finish (result, &committed, &error);
  if (mode == 2)
    {
      g_assert_no_error (error);
      g_assert_true (committed);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
    }
  else
    {
      g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
      g_assert_false (committed);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
    }
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  /* Online but not connected, the save waits for EDS to connect, which
   * fails here (#49). */
  g_assert_cmpuint (refreshes, ==, mode == 1 ? 1 : 0);
  g_assert_cmpuint (refresh_callbacks, ==, mode == 1 ? 1 : 0);
  calendar_online = calendar_connected = FALSE;
  refresh_reset ();
  gcal_test_calendar_transport_clear ();
}

/* #19: what is left when the new series cannot be put back in its zone at
 * once, and the later try (Retry) of it. A series found by search alone is
 * no proof it is the new one: it is never written nor its UID reported (#29
 * R1). A UID is known when given (journaled), or (#47) when it is the only
 * recurring master at the edited meeting that was not there just before the
 * split's own confirmed write. After a confirmed split, the before read
 * empty unless said: 0: the new series identified, offline by then; 1: as 0
 * online, its write refused as changed since read; 2: none found; 3: two
 * new UTC candidates; 4: another new meeting there too, with another
 * summary; 8: the edited series' own UID there too, not a candidate: the new
 * one identified and written; 11: an unrelated UTC series with the new one's
 * summary, start and meetings in both reads, and the real new series already
 * in its zone; 12: as 11, the edit changing the rule (no expected meetings);
 * 13: the one new series identified and put back; 14: two new series, the
 * real one zoned and an unrelated UTC match; 15: the before read failing;
 * 16: the unrelated UTC match in both reads, and nothing new; 17: cancelled
 * during the before read, nothing sent. Later tries: 5: by UID, a series
 * already back in its zone; 6: by UID, still in UTC; 7: without the UID (its
 * receipt lost), the new series found by search; 9: by UID, but the legacy
 * expected meetings differ; 10: as 7, the only match an unrelated series
 * with another rule (R1's reproduction). */
static void
native_rezone_left (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  calendar_online = calendar_connected = TRUE;
  const char *master_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART;TZID=Europe/London:20261102T120000\r\nDTEND;TZID=Europe/London:20261102T130000\r\nRRULE:FREQ=MONTHLY;COUNT=6\r\n"
    "SUMMARY:Monthly\r\nEND:VEVENT\r\n";
  g_autofree char *occurrence_ics = g_strdup_printf ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART;TZID=Europe/London:20261202T120000\r\nDTEND;TZID=Europe/London:20261202T130000\r\n"
    "RRULE:FREQ=MONTHLY;COUNT=%u\r\nRECURRENCE-ID:20261202T120000Z\r\nSUMMARY:Edited\r\nEND:VEVENT\r\n", mode == 12 ? 5 : 6);
  g_autoptr (ECalComponent) occurrence = e_cal_component_new_from_string (occurrence_ics);
  g_autoptr (ICalComponent) master = i_cal_component_new_from_string (master_ics);
  g_autoptr (ICalComponent) future = NULL;
  g_autoptr (ICalComponent) past = series_backend_meta_split (master, e_cal_component_get_icalcomponent (occurrence), &future);
  g_assert_nonnull (future);
  i_cal_component_set_uid (future, "native-future@example.org");
  g_autofree char *stored = i_cal_component_as_ical_string (future);
  g_autoptr (ICalComponent) other = i_cal_component_clone (future);
  i_cal_component_set_uid (other, "other@example.org");
  if (mode == 4) i_cal_component_set_summary (other, "Another meeting");
  if (mode == 8) i_cal_component_set_uid (other, "requested-event@example.org");
  if (mode == 10)
    {
      /* An existing series of its own, nothing to do with the split. */
      g_clear_object (&other);
      other = i_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:unrelated-existing-series\r\nDTSTAMP:20200101T000000Z\r\n"
        "DTSTART:20261202T120000Z\r\nDTEND:20261202T130000Z\r\nRRULE:FREQ=WEEKLY;COUNT=52\r\nSUMMARY:Edited\r\nEND:VEVENT\r\n");
    }
  g_autofree char *stored_other = i_cal_component_as_ical_string (other);
  /* The real new series, as another client or the server zoned it. */
  g_autoptr (ECalComponent) stored_component = e_cal_component_new_from_string (stored);
  g_autoptr (ECalComponent) zoned_future = gcal_conference_series_split_rezone_future (stored_component, "Europe/London", NULL, NULL);
  g_autofree char *stored_zoned = e_cal_component_get_as_string (zoned_future);
  GAsyncResult *pending = NULL;
  gboolean split = mode < 5 || mode == 8 || mode >= 11;
  g_autoptr (GCancellable) cancellable = g_cancellable_new ();
  const char *none[] = { NULL }, *one[] = { stored, NULL }, *two[] = { stored, stored_other, NULL }, *unrelated[] = { stored_other, NULL };
  const char *zoned_and_unrelated[] = { stored_zoned, stored_other, NULL };

  if (split)
    {
      gcal_calendar_write_backend_run_async (writer, GCAL_CALENDAR_WRITE_UPDATE, calendar, NULL, occurrence,
        GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, cancellable, completed, &pending);
      drain ();
      g_autoptr (GTask) read = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
      g_task_return_pointer (read, g_slist_prepend (NULL, e_cal_component_new_from_string (master_ics)), free_components);
      drain ();
      /* #47: what is at the edited meeting is read before the split is sent,
       * with the query that looks for the new series after it. */
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_nonnull (gcal_test_calendar_transport.query_task);
      g_assert_nonnull (strstr (gcal_test_calendar_transport.last_query, "20261202T120000Z"));
      g_autofree char *before_query = g_strdup (gcal_test_calendar_transport.last_query);
      if (mode == 17)
        {
          g_cancellable_cancel (cancellable);
          gcal_test_calendar_complete_query (none);
          drain ();
          g_autoptr (GAsyncResult) result = await_result (&pending);
          g_autoptr (GError) error = NULL;
          g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
          g_assert_null (receipt);
          g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
          g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
          calendar_online = calendar_connected = FALSE;
          gcal_test_calendar_transport_clear ();
          return;
        }
      if (mode == 15)
        {
          g_autoptr (GTask) query = g_steal_pointer (&gcal_test_calendar_transport.query_task);
          g_task_return_new_error (query, G_IO_ERROR, G_IO_ERROR_FAILED, "Calendar backend unreachable");
        }
      else
        gcal_test_calendar_complete_query (mode == 11 || mode == 12 || mode == 16 ? unrelated : none);
      drain ();
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      g_assert_null (gcal_test_calendar_transport.query_task);
      gcal_test_calendar_complete_update (TRUE);
      drain ();
      g_assert_cmpstr (gcal_test_calendar_transport.last_query, ==, before_query);
    }
  else
    {
      /* Mode 6 retries a journal written before expected meetings were hashed. */
      const char *expected = mode == 6 ?
        "20261202T120000Z 20270102T120000Z 20270202T120000Z 20270302T120000Z 20270402T110000Z" :
        mode == 9 ? "20261202T120000Z" : NULL;
      gcal_calendar_write_backend_rezone_future_async (writer, calendar, mode == 7 || mode == 10 ? NULL : "native-future@example.org", occurrence,
        expected, NULL, completed, &pending);
      drain ();
    }
  if (mode == 5 || mode == 6 || mode == 9)
    {
      g_assert_cmpstr (gcal_test_calendar_transport.last_lookup_uid, ==, "native-future@example.org");
      g_autoptr (ECalComponent) found = e_cal_component_new_from_string (stored);
      if (mode == 5)
        {
          /* As an earlier try wrote it. */
          g_autoptr (ECalComponent) zoned = gcal_conference_series_split_rezone_future (found, "Europe/London", NULL, NULL);
          g_set_object (&found, zoned);
        }
      g_autoptr (GTask) read = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
      g_task_return_pointer (read, g_slist_prepend (NULL, g_object_ref (found)), free_components);
    }
  else
    {
      if (mode == 0) calendar_online = FALSE;
      gcal_test_calendar_complete_query (mode == 2 ? none : mode == 3 || mode == 4 || mode == 8 ? two : mode == 10 || mode == 16 ? unrelated :
                                         mode == 11 || mode == 12 || mode == 14 ? zoned_and_unrelated : one);
    }
  drain ();
  gboolean written = mode == 1 || mode == 6 || mode == 8 || mode == 13;
  gboolean known = mode == 0 || written || mode == 5 || mode == 9;
  if (gcal_test_calendar_transport.updates > (split ? 1 : 0))
    g_test_message ("Rezone written to %s", i_cal_component_get_uid (gcal_test_calendar_transport.updated_component));
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, (split ? 1 : 0) + (written ? 1 : 0));
  if (written)
    {
      g_assert_cmpstr (i_cal_component_get_uid (gcal_test_calendar_transport.updated_component), ==, "native-future@example.org");
      g_assert_cmpint (gcal_test_calendar_transport.last_update_flags, ==, E_CAL_OPERATION_FLAG_CONFLICT_FAIL);
      g_assert_cmpint (gcal_test_calendar_transport.last_update_mod, ==, E_CAL_OBJ_MOD_ALL);
      /* Back in the edit's zone. */
      ICalProperty *start = i_cal_component_get_first_property (gcal_test_calendar_transport.updated_component, I_CAL_DTSTART_PROPERTY);
      ICalParameter *tzid = i_cal_property_get_first_parameter (start, I_CAL_TZID_PARAMETER);
      g_assert_nonnull (tzid);
      g_assert_cmpstr (i_cal_parameter_get_tzid (tzid), ==, "Europe/London");
      g_object_unref (tzid); g_object_unref (start);
      if (mode == 1) gcal_test_calendar_fail_update (E_CLIENT_ERROR, E_CLIENT_ERROR_OUT_OF_SYNC);
      else gcal_test_calendar_complete_update (TRUE);
    }
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
  g_assert_no_error (error);
  /* The split stands either way; what is left is reported beside it. */
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  /* Only a UID it was given, or the one that appeared, is ever reported. */
  g_assert_cmpstr (receipt->future_event_uid, ==, known ? "native-future@example.org" : NULL);
  switch (mode)
    {
    case 0: g_assert_error (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE); break;
    case 1: g_assert_error (receipt->future_zone_pending, E_CLIENT_ERROR, E_CLIENT_ERROR_OUT_OF_SYNC); break;
    case 2: g_assert_error (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_NOT_FOUND); break;
    case 9: g_assert_error (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED); break;
    case 5: case 6: case 8: case 13: g_assert_null (receipt->future_zone_pending); break;
    default: g_assert_error (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_EXISTS);
    }
  calendar_online = calendar_connected = FALSE;
  gcal_test_calendar_transport_clear ();
}


typedef enum { WRITE_PLAIN, WRITE_GUARDED, WRITE_ONLINE } WriteMode;
typedef struct
{
  WriteMode mode;
  const char *backend;
  gboolean online, connected;
  /* 0: written, with these flags; else: nothing sent, this G_IO_ERROR. */
  gint error;
  ECalOperationFlags flags;
  /* EDS asked to connect, for a later try. */
  guint refreshes;
  /* Not connected: how (DISCONNECTED unless set). */
  ESourceConnectionStatus status;
} OnlineCase;
static const OnlineCase online_cases[] = {
  /* #11: a write guarded against a change made elsewhere since the last read
   * reaches EDS with CONFLICT_FAIL (CalDAV's If-Match). */
  { WRITE_GUARDED, "caldav", TRUE, TRUE, 0, E_CAL_OPERATION_FLAG_CONFLICT_FAIL, 0 },
  { WRITE_GUARDED, "caldav", FALSE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 0 },
  /* A local calendar has no server copy to guard against, nor a server to reach. */
  { WRITE_GUARDED, "local", FALSE, FALSE, 0, E_CAL_OPERATION_FLAG_NONE, 0 },
  /* A plain write is as before: EDS may queue it. */
  { WRITE_PLAIN, "caldav", FALSE, FALSE, 0, E_CAL_OPERATION_FLAG_NONE, 0 },
  { WRITE_GUARDED, "ews", TRUE, TRUE, G_IO_ERROR_NOT_SUPPORTED, 0, 0 },
  /* #17: online but not connected, EDS would connect while taking the write
   * and queue it when that fails: not sent; EDS is asked to connect. */
  { WRITE_GUARDED, "caldav", TRUE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 1 },
  { WRITE_ONLINE, "caldav", TRUE, TRUE, 0, E_CAL_OPERATION_FLAG_NONE, 0 },
  { WRITE_ONLINE, "caldav", FALSE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 0 },
  { WRITE_ONLINE, "caldav", FALSE, TRUE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 0 },
  { WRITE_ONLINE, "caldav", TRUE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 1 },
  /* Any server calendar queues offline, not only CalDAV. */
  { WRITE_ONLINE, "ews", FALSE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 0 },
  { WRITE_ONLINE, "ews", TRUE, TRUE, 0, E_CAL_OPERATION_FLAG_NONE, 0 },
  { WRITE_ONLINE, "local", FALSE, FALSE, 0, E_CAL_OPERATION_FLAG_NONE, 0 },
  /* #18 M1: online, and not connected in any other way, is not connected
   * either: EDS would connect while taking the write. */
  { WRITE_ONLINE, "caldav", TRUE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 1, E_SOURCE_CONNECTION_STATUS_AWAITING_CREDENTIALS },
  { WRITE_ONLINE, "caldav", TRUE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 1, E_SOURCE_CONNECTION_STATUS_SSL_FAILED },
  { WRITE_ONLINE, "caldav", TRUE, FALSE, G_IO_ERROR_NETWORK_UNREACHABLE, 0, 1, E_SOURCE_CONNECTION_STATUS_CONNECTING },
  /* 16 (#49): a plain write never waits for a connection, nor asks for one. */
  { WRITE_PLAIN, "caldav", TRUE, FALSE, 0, E_CAL_OPERATION_FLAG_NONE, 0 },
};

/* #49: whether @c's write waits for its calendar to connect (asking EDS to
 * connect, with a callback): an online-only server write, online, only
 * disconnected or connecting. Connecting fails at once here, so it is still
 * not sent. Waiting does not help one awaiting credentials or a trusted
 * certificate: asked to connect without a callback, it fails at once. */
static gboolean
online_case_waits (const OnlineCase *c)
{
  return c->mode != WRITE_PLAIN && g_strcmp0 (c->backend, "local") && c->online && !c->connected &&
         (c->status == E_SOURCE_CONNECTION_STATUS_DISCONNECTED || c->status == E_SOURCE_CONNECTION_STATUS_CONNECTING);
}

/* #24: can_send_now answers what run_online_async would do, without writing:
 * every online case above, checked alone. */
static void
can_send_now_matches_online_write (gconstpointer data)
{
  const OnlineCase *c = &online_cases[GPOINTER_TO_UINT (data)];
  g_assert_cmpint (c->mode, ==, WRITE_ONLINE);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GError) error = NULL;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), c->backend);
  calendar_online = c->online; calendar_connected = c->connected; refreshes = 0;
  calendar_unconnected_status = c->status;
  gboolean can = gcal_calendar_write_backend_can_send_now (writer, calendar, &error);
  if (c->error)
    {
      g_assert_false (can);
      g_assert_error (error, G_IO_ERROR, c->error);
      g_assert_cmpstr (error->message, ==, c->online ? "This calendar is not connected" : "This calendar is offline");
    }
  else
    {
      g_assert_true (can);
      g_assert_no_error (error);
    }
  g_assert_cmpuint (refreshes, ==, c->refreshes);
  /* #49: the check itself never waits. */
  g_assert_cmpuint (refresh_callbacks, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  calendar_online = calendar_connected = FALSE;
  calendar_unconnected_status = E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  gcal_test_calendar_transport_clear ();
}

/* A backend without the check (can_send_now NULL) is never refused up front:
 * its own online-only write still decides. */
static void
can_send_now_defaults_to_true (void)
{
  GType type = g_type_register_static_simple (GCAL_TYPE_CALENDAR_WRITE_BACKEND, "NoCheckBackend",
                                              sizeof (GcalCalendarWriteBackendClass), NULL,
                                              sizeof (GcalCalendarWriteBackend), NULL, 0);
  GcalCalendarWriteBackendClass *klass = g_type_class_ref (type);
  klass->can_send_now = NULL;
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = g_object_new (type, NULL);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  calendar_online = calendar_connected = FALSE; refreshes = 0;
  g_assert_true (gcal_calendar_write_backend_can_send_now (writer, calendar, NULL));
  g_assert_cmpuint (refreshes, ==, 0);
  g_type_class_unref (klass);
}

/* Where EDS cannot send a write now (offline, not connected: the write would
 * be queued and replayed with KEEP_SERVER), or cannot honor a guard (another
 * server), nothing is written and the caller learns it. */
static void
write_needs_an_online_server (gconstpointer data)
{
  const OnlineCase *c = &online_cases[GPOINTER_TO_UINT (data)];
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (ECalComponent) event = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:guarded@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nSUMMARY:Carried\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), c->backend);
  calendar_online = c->online; calendar_connected = c->connected; refreshes = 0;
  calendar_unconnected_status = c->status;
  gcal_calendar_write_backend_set_reconnect_bounds (writer, 200, 50);
  (c->mode == WRITE_PLAIN ? gcal_calendar_write_backend_run_async
   : c->mode == WRITE_GUARDED ? gcal_calendar_write_backend_run_guarded_async : gcal_calendar_write_backend_run_online_async)
    (writer, GCAL_CALENDAR_WRITE_UPDATE, calendar, NULL, event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  g_assert_cmpuint (refreshes, ==, c->refreshes);
  if (c->error)
    {
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_assert_cmpuint (refresh_callbacks, ==, online_case_waits (c) ? 1 : 0);
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
      g_assert_null (receipt);
      /* Offline is its own refusal: the split pauses rather than overwrite. */
      g_assert_error (error, G_IO_ERROR, c->error);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
    }
  else
    {
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      g_assert_cmpint (gcal_test_calendar_transport.last_update_flags, ==, c->flags);
      gcal_test_calendar_complete_update (TRUE);
      drain ();
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, NULL);
      g_assert_nonnull (receipt);
      g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
      g_assert_cmpuint (refresh_callbacks, ==, 0);
    }
  calendar_online = calendar_connected = FALSE;
  calendar_unconnected_status = E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  refresh_reset ();
  gcal_test_calendar_transport_clear ();
}

/* #49: after a suspend or a Wi-Fi drop, a server calendar reads online but
 * disconnected until EDS reconnects. An online-only write then asks EDS to
 * connect and waits, for one bound, rather than fail at once. */
typedef enum
{
  RECONNECT_AFTER_REFRESH,     /* 1: refresh done, then CONNECTED: sent. */
  RECONNECT_BEFORE_REFRESH,    /* 2: CONNECTED before the refresh answers. */
  RECONNECT_REFRESH_FAILS,     /* 3: connecting fails: not connected, at once. */
  RECONNECT_SETTLE_EXPIRES,    /* 4: refresh done, still disconnected, silent. */
  RECONNECT_DISCONNECTED,      /* 5: refresh done, then DISCONNECTED notified. */
  RECONNECT_NEVER_ANSWERED,    /* 6: the refresh never answers. */
  RECONNECT_GOES_OFFLINE,      /* 7: offline during the wait. */
  RECONNECT_CANCELLED,         /* 8: the caller cancels during the wait. */
  RECONNECT_FROM_CONNECTING,   /* 9: as 1, connecting at the start. */
  RECONNECT_RECHECK_FAILS,     /* 11: connected at the wait, not at the re-check. */
} ReconnectMode;
typedef struct
{
  ReconnectMode mode;
  gboolean guarded;
} ReconnectCase;
static const ReconnectCase reconnect_cases[] = {
  { RECONNECT_AFTER_REFRESH, FALSE }, { RECONNECT_AFTER_REFRESH, TRUE },
  { RECONNECT_BEFORE_REFRESH, FALSE }, { RECONNECT_BEFORE_REFRESH, TRUE },
  { RECONNECT_REFRESH_FAILS, FALSE }, { RECONNECT_REFRESH_FAILS, TRUE },
  { RECONNECT_SETTLE_EXPIRES, FALSE }, { RECONNECT_DISCONNECTED, FALSE },
  { RECONNECT_NEVER_ANSWERED, FALSE }, { RECONNECT_NEVER_ANSWERED, TRUE },
  { RECONNECT_GOES_OFFLINE, FALSE }, { RECONNECT_CANCELLED, FALSE }, { RECONNECT_CANCELLED, TRUE },
  { RECONNECT_FROM_CONNECTING, FALSE }, { RECONNECT_FROM_CONNECTING, TRUE },
  { RECONNECT_RECHECK_FAILS, FALSE },
};
static const char *const reconnect_names[] = {
  "online/refresh-then-connected-sent", "guarded/refresh-then-connected-sent",
  "online/connected-before-refresh-sent-once", "guarded/connected-before-refresh-sent-once",
  "online/refresh-fails-not-sent", "guarded/refresh-fails-not-sent",
  "online/still-disconnected-after-settle-not-sent", "online/disconnected-notify-not-sent",
  "online/refresh-never-answers-not-sent", "guarded/refresh-never-answers-not-sent",
  "online/offline-during-wait-not-sent", "online/cancelled-during-wait-not-sent", "guarded/cancelled-during-wait-not-sent",
  "online/connecting-then-connected-sent", "guarded/connecting-then-connected-sent",
  "online/not-connected-at-recheck-not-sent",
};
G_STATIC_ASSERT (G_N_ELEMENTS (reconnect_names) == G_N_ELEMENTS (reconnect_cases));

static void
notify_status (GcalCalendar *calendar)
{
  g_object_notify (G_OBJECT (gcal_calendar_get_source (calendar)), "connection-status");
}

/* Drains for @ms, then says whether @pending is still unset. */
static gboolean
still_waiting_after (GAsyncResult **pending, guint ms)
{
  gint64 until = g_get_monotonic_time () + ms * G_TIME_SPAN_MILLISECOND;
  while (!*pending && g_get_monotonic_time () < until)
    {
      drain ();
      g_usleep (500);
    }
  return *pending == NULL;
}

static void
online_write_waits_for_reconnect (gconstpointer data)
{
  const ReconnectCase *c = &reconnect_cases[GPOINTER_TO_UINT (data)];
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (GCancellable) cancellable = g_cancellable_new ();
  g_autoptr (ECalComponent) event = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:guarded@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nSUMMARY:Carried\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  /* The bound that ends the case is short; the other one never interferes. */
  guint total = c->mode == RECONNECT_NEVER_ANSWERED ? 100 : 5000;
  guint settle = c->mode == RECONNECT_SETTLE_EXPIRES ? 50 : 4000;
  gcal_calendar_write_backend_set_reconnect_bounds (writer, total, settle);
  calendar_online = TRUE; calendar_connected = FALSE; refreshes = 0;
  calendar_unconnected_status = c->mode == RECONNECT_FROM_CONNECTING ? E_SOURCE_CONNECTION_STATUS_CONNECTING
                                                                       : E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  refresh_held = TRUE;
  (c->guarded ? gcal_calendar_write_backend_run_guarded_async : gcal_calendar_write_backend_run_online_async)
    (writer, GCAL_CALENDAR_WRITE_UPDATE, calendar, NULL, event, GCAL_RECURRENCE_MOD_ALL, cancellable, completed, &pending);
  drain ();
  /* Not refused at once: EDS is asked to connect, and the write waits. */
  g_assert_null (pending);
  g_assert_cmpuint (refreshes, ==, 1);
  g_assert_cmpuint (refresh_callbacks, ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  GCancellable *refresh_cancel = g_task_get_cancellable (held_refresh ());
  g_assert_nonnull (refresh_cancel);
  g_object_ref (refresh_cancel);
  gboolean sent = FALSE;
  const char *message = "This calendar is not connected";
  gint code = G_IO_ERROR_NETWORK_UNREACHABLE;

  switch (c->mode)
    {
    case RECONNECT_AFTER_REFRESH:
    case RECONNECT_FROM_CONNECTING:
      answer_refresh (NULL);
      drain ();
      /* Its status reaches this process after the refresh's answer. */
      g_assert_null (pending);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      calendar_connected = TRUE;
      notify_status (calendar);
      drain ();
      sent = TRUE;
      break;
    case RECONNECT_BEFORE_REFRESH:
      calendar_connected = TRUE;
      notify_status (calendar);
      drain ();
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      /* The refresh's answer, late, changes nothing. */
      answer_refresh (NULL);
      drain ();
      sent = TRUE;
      break;
    case RECONNECT_REFRESH_FAILS:
      answer_refresh (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND, "Fixture host not found"));
      drain ();
      /* At once, not at a bound. */
      g_assert_nonnull (pending);
      break;
    case RECONNECT_SETTLE_EXPIRES:
      answer_refresh (NULL);
      drain ();
      g_assert_null (pending);
      break;
    case RECONNECT_DISCONNECTED:
      answer_refresh (NULL);
      drain ();
      g_assert_null (pending);
      notify_status (calendar);
      drain ();
      /* At that notify, long before the settle bound. */
      g_assert_nonnull (pending);
      break;
    case RECONNECT_NEVER_ANSWERED:
      break;
    case RECONNECT_GOES_OFFLINE:
      calendar_online = FALSE;
      g_object_notify (G_OBJECT (gcal_calendar_get_client (calendar)), "online");
      drain ();
      g_assert_nonnull (pending);
      message = "This calendar is offline";
      break;
    case RECONNECT_CANCELLED:
      g_cancellable_cancel (cancellable);
      drain ();
      g_assert_nonnull (pending);
      code = G_IO_ERROR_CANCELLED;
      message = NULL;
      break;
    case RECONNECT_RECHECK_FAILS:
      answer_refresh (NULL);
      drain ();
      /* The wait reads it connected; the write's own check, right after,
       * does not. */
      connected_reads = 1;
      notify_status (calendar);
      drain ();
      g_assert_nonnull (pending);
      break;
    }

  if (sent)
    {
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      g_assert_cmpint (gcal_test_calendar_transport.last_update_flags, ==,
                       c->guarded ? E_CAL_OPERATION_FLAG_CONFLICT_FAIL : E_CAL_OPERATION_FLAG_NONE);
      gcal_test_calendar_complete_update (TRUE);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
      g_assert_no_error (error);
      g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
    }
  else
    {
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
      g_assert_null (receipt);
      g_assert_error (error, G_IO_ERROR, code);
      if (message)
        g_assert_cmpstr (error->message, ==, message);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
    }
  /* Every way out but a done refresh drops the refresh still running. */
  if (c->mode == RECONNECT_NEVER_ANSWERED || c->mode == RECONNECT_GOES_OFFLINE || c->mode == RECONNECT_CANCELLED)
    g_assert_true (g_cancellable_is_cancelled (refresh_cancel));
  g_object_unref (refresh_cancel);
  /* Nothing is left to fire: no second answer, nothing sent, no new ask. */
  g_assert_true (still_waiting_after (&pending, 300));
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, sent ? 1 : 0);
  g_assert_cmpuint (refreshes, ==, 1);
  refresh_reset ();
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, sent ? 1 : 0);
  calendar_online = calendar_connected = FALSE;
  calendar_unconnected_status = E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  gcal_test_calendar_transport_clear ();
}

/* #49, a move between two server calendars (#26): 0, both disconnected, each
 * connects in turn and the move goes out; 1, the destination offline fails at
 * once, without waiting for the source; 2, both wait under one deadline: the
 * source connects late, the destination never, and the move fails at the
 * deadline counted from the start. */
static void
online_move_waits_for_both (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) source = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (model), 1);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (ECalComponent) event = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nSUMMARY:Moved\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (destination), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  gcal_calendar_write_backend_set_reconnect_bounds (writer, mode == 2 ? 2000 : 5000, 4000);
  refresh_held = TRUE;
  now_connected = g_hash_table_new (g_str_hash, g_str_equal);
  if (mode == 1)
    {
      offline_calendar = "destination"; unconnected_calendar = "source";
    }
  else
    {
      calendar_online = TRUE; calendar_connected = FALSE;
    }
  gint64 start = g_get_monotonic_time ();
  gcal_calendar_write_backend_run_online_async (writer, GCAL_CALENDAR_WRITE_MOVE, source, gcal_calendar_get_source (destination),
                                                event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  if (mode == 1)
    {
      g_assert_nonnull (pending);
      g_autoptr (GAsyncResult) result = g_steal_pointer (&pending);
      g_autoptr (GError) error = NULL;
      g_assert_null (gcal_calendar_write_backend_run_finish (writer, result, &error));
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE);
      g_assert_cmpstr (error->message, ==, "This calendar is offline");
      g_assert_cmpuint (refreshes, ==, 0);
    }
  else
    {
      g_assert_null (pending);
      g_assert_cmpuint (refreshes, ==, 1);
      g_assert_cmpstr (refreshed_calendar, ==, "source");
      if (mode == 2)
        g_assert_true (still_waiting_after (&pending, 800));
      answer_refresh (NULL);
      g_hash_table_add (now_connected, (gpointer) "source");
      notify_status (source);
      drain ();
      /* Then the destination, under the same deadline. */
      g_assert_null (pending);
      g_assert_cmpuint (refreshes, ==, 2);
      g_assert_cmpstr (refreshed_calendar, ==, "destination");
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
      if (mode == 2)
        {
          gint64 deadline = start + 3500 * G_TIME_SPAN_MILLISECOND;
          while (!pending && g_get_monotonic_time () < deadline)
            {
              drain ();
              g_usleep (500);
            }
          g_assert_nonnull (pending);
          /* Its own bound would have ended it 2000 ms after its start, past 2800 ms. */
          g_assert_cmpint (g_get_monotonic_time () - start, <, 2700 * G_TIME_SPAN_MILLISECOND);
          g_autoptr (GAsyncResult) result = g_steal_pointer (&pending);
          g_autoptr (GError) error = NULL;
          g_assert_null (gcal_calendar_write_backend_run_finish (writer, result, &error));
          g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE);
        }
      else
        {
          answer_refresh (NULL);
          g_hash_table_add (now_connected, (gpointer) "destination");
          notify_status (destination);
          drain ();
          g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
          gcal_test_calendar_complete_create ("destination-event@example.org");
          drain ();
          g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
          gcal_test_calendar_complete_remove (TRUE);
          g_autoptr (GAsyncResult) result = await_result (&pending);
          g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, NULL);
          g_assert_nonnull (receipt);
          g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
        }
    }
  if (mode != 0)
    g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.removes, ==, 0);
  calendar_online = calendar_connected = FALSE;
  offline_calendar = unconnected_calendar = NULL;
  g_clear_pointer (&refreshed_calendar, g_free);
  refresh_reset ();
  gcal_test_calendar_transport_clear ();
}

/* #49, #19: putting a split's new series back in its zone by its known UID,
 * on a calendar that reads disconnected and then connects: it is written. */
static void
rezone_waits_for_reconnect (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  gcal_calendar_write_backend_set_reconnect_bounds (writer, 5000, 4000);
  const char *master_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART;TZID=Europe/London:20261102T120000\r\nDTEND;TZID=Europe/London:20261102T130000\r\nRRULE:FREQ=MONTHLY;COUNT=6\r\n"
    "SUMMARY:Monthly\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) occurrence = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nDTSTART;TZID=Europe/London:20261202T120000\r\nDTEND;TZID=Europe/London:20261202T130000\r\n"
    "RRULE:FREQ=MONTHLY;COUNT=6\r\nRECURRENCE-ID:20261202T120000Z\r\nSUMMARY:Edited\r\nEND:VEVENT\r\n");
  g_autoptr (ICalComponent) master = i_cal_component_new_from_string (master_ics);
  g_autoptr (ICalComponent) future = NULL;
  g_autoptr (ICalComponent) past = series_backend_meta_split (master, e_cal_component_get_icalcomponent (occurrence), &future);
  i_cal_component_set_uid (future, "native-future@example.org");
  g_autofree char *stored = i_cal_component_as_ical_string (future);
  GAsyncResult *pending = NULL;
  calendar_online = TRUE; calendar_connected = FALSE; refreshes = 0;
  refresh_held = TRUE;
  gcal_calendar_write_backend_rezone_future_async (writer, calendar, "native-future@example.org", occurrence,
    "20261202T120000Z 20270102T120000Z 20270202T120000Z 20270302T120000Z 20270402T110000Z", NULL, completed, &pending);
  drain ();
  g_autoptr (GTask) read = g_steal_pointer (&gcal_test_calendar_transport.lookup_task);
  g_assert_nonnull (read);
  g_task_return_pointer (read, g_slist_prepend (NULL, e_cal_component_new_from_string (stored)), free_components);
  drain ();
  g_assert_null (pending);
  g_assert_cmpuint (refresh_callbacks, ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  answer_refresh (NULL);
  calendar_connected = TRUE;
  notify_status (calendar);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  g_assert_cmpstr (i_cal_component_get_uid (gcal_test_calendar_transport.updated_component), ==, "native-future@example.org");
  g_assert_cmpint (gcal_test_calendar_transport.last_update_flags, ==, E_CAL_OPERATION_FLAG_CONFLICT_FAIL);
  gcal_test_calendar_complete_update (TRUE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  g_assert_null (receipt->future_zone_pending);
  calendar_online = calendar_connected = FALSE;
  refresh_reset ();
  gcal_test_calendar_transport_clear ();
}

static void
floating_stored_rid_under_utc_lookup (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  ECalClient *client = gcal_calendar_get_client (calendar);
  ICalTimezone *ny = i_cal_timezone_get_builtin_timezone ("America/New_York");
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;

  e_cal_client_set_default_timezone (client, ny);
  /* Floating RECURRENCE-ID 20261116T100000 in America/New_York == 20261116T150000Z. */
  gcal_calendar_write_backend_lookup_async (writer, calendar, "requested-event@example.org", "20261116T150000Z",
                                            NULL, completed, &pending);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.uid_set_lookups, ==, 1);
  gcal_test_calendar_complete_lookup (
    "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n"
    "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID:20261116T100000\r\n"
    "DTSTART:20261116T100000\r\nDTEND:20261116T110000\r\nSUMMARY:Floating\r\nEND:VEVENT\r\n"
    "END:VCALENDAR\r\n");

  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (ICalComponent) found = gcal_calendar_write_backend_lookup_finish (writer, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (found);
  g_assert_cmpstr (i_cal_component_get_summary (found), ==, "Floating");

  e_cal_client_set_default_timezone (client, i_cal_timezone_get_utc_timezone ());
  gcal_test_calendar_transport_clear ();
}

static void
same_calendar_move_preserves_flags (void)
{
  g_autoptr (GListStore) model = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) source = g_list_model_get_item (G_LIST_MODEL (model), 0);
  g_autoptr (GcalCalendarWriteBackend) writer = gcal_calendar_write_backend_new (G_LIST_MODEL (model));
  g_autoptr (ECalComponent) event = e_cal_component_new_from_string (
    "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261101T000000Z\r\n"
    "DTSTART:20261116T120000Z\r\nDTEND:20261116T130000Z\r\nSUMMARY:Same Cal\r\nEND:VEVENT\r\n");
  GAsyncResult *pending = NULL;

  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  calendar_online = TRUE;
  calendar_connected = TRUE;

  gcal_calendar_write_backend_run_guarded_async (writer, GCAL_CALENDAR_WRITE_MOVE, source,
                                                 gcal_calendar_get_source (source), event,
                                                 GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.last_update_flags & E_CAL_OPERATION_FLAG_CONFLICT_FAIL, !=, 0);
  gcal_test_calendar_complete_update (TRUE);

  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (writer, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (receipt);
  g_assert_cmpint (receipt->outcome, ==, GCAL_CALENDAR_WRITE_CONFIRMED);
  g_assert_cmpstr (receipt->destination_event_uid, ==, "requested-event@example.org");

  calendar_online = calendar_connected = FALSE;
  gcal_test_calendar_transport_clear ();
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  for (guint i = 0; i < G_N_ELEMENTS (future_split_cases); i++)
    {
      g_autofree char *name = g_strdup_printf ("/calendar-write/native-future-split/%u", i);
      g_test_add_data_func (name, GUINT_TO_POINTER (i), native_future_split_keeps_zone);
    }
  g_test_add_func ("/calendar-write/stored-exception-only-this", stored_exception_remove_uses_only_this);
  g_test_add_func ("/calendar-write/series-miss-is-not-found", series_miss_is_not_found);
  for (guint i = 0; i < G_N_ELEMENTS (occurrence_cases); i++)
    {
      g_autofree char *name = g_strdup_printf ("/calendar-write/check-occurrences/%s", occurrence_cases[i].name);
      g_test_add_data_func (name, &occurrence_cases[i], check_occurrences);
    }
  g_test_add_data_func ("/calendar-write/event-save/split-offline-not-sent", GUINT_TO_POINTER (0), event_save_split_not_sent);
  g_test_add_data_func ("/calendar-write/event-save/split-not-connected-not-sent", GUINT_TO_POINTER (1), event_save_split_not_sent);
  for (guint i = 0; i < 6; i++)
    {
      static const char *const scopes[] = { "one-meeting", "whole-series" };
      static const char *const modes[] = { "offline-not-sent", "not-connected-not-sent", "local-offline-sent" };
      GcalRecurrenceModType mod = i < 3 ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL;
      g_autofree char *name = g_strdup_printf ("/calendar-write/event-save/%s-%s", scopes[i / 3], modes[i % 3]);
      g_test_add_data_func (name, GUINT_TO_POINTER (mod * 10 + i % 3), event_save_series_change_not_sent);
    }
  for (guint mode = 0; mode <= 17; mode++)
    {
      static const char *const names[] = { "identified-offline-not-written", "identified-changed-refused", "not-found", "ambiguous", "other-summary-not-written", "retry-already-zoned", "retry-by-uid-legacy", "retry-by-search-not-written", "edited-uid-not-a-candidate", "retry-legacy-mismatch", "unrelated-by-search-not-written", "confirmed-unrelated-not-written", "confirmed-changed-rule-unrelated-not-written", "confirmed-new-series-rezoned", "two-new-not-written", "before-read-failed-not-written", "unrelated-in-both-reads-not-written", "cancelled-before-split" };
      G_STATIC_ASSERT (G_N_ELEMENTS (names) == 18);
      g_autofree char *name = g_strdup_printf ("/calendar-write/rezone/%s", names[mode]);
      g_test_add_data_func (name, GUINT_TO_POINTER (mode), native_rezone_left);
    }
  G_STATIC_ASSERT (G_N_ELEMENTS (online_cases) == 17);
  g_test_add_data_func ("/calendar-write/guarded/caldav-online-sends-conflict-fail", GUINT_TO_POINTER (0), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/guarded/caldav-offline-not-sent", GUINT_TO_POINTER (1), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/guarded/local-sent-unguarded", GUINT_TO_POINTER (2), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/guarded/unguarded-write-unchanged", GUINT_TO_POINTER (3), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/guarded/other-server-not-sent", GUINT_TO_POINTER (4), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/guarded/caldav-not-connected-not-sent", GUINT_TO_POINTER (5), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-online-sent", GUINT_TO_POINTER (6), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-offline-not-sent", GUINT_TO_POINTER (7), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-offline-while-connected-not-sent", GUINT_TO_POINTER (8), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-not-connected-not-sent", GUINT_TO_POINTER (9), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/other-server-offline-not-sent", GUINT_TO_POINTER (10), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/other-server-online-sent", GUINT_TO_POINTER (11), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/local-always-sent", GUINT_TO_POINTER (12), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-awaiting-credentials-not-sent", GUINT_TO_POINTER (13), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-ssl-failed-not-sent", GUINT_TO_POINTER (14), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/online/caldav-connecting-not-sent", GUINT_TO_POINTER (15), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/plain/caldav-not-connected-sent-without-wait", GUINT_TO_POINTER (16), write_needs_an_online_server);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-awaiting-credentials", GUINT_TO_POINTER (13), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-ssl-failed", GUINT_TO_POINTER (14), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-connecting", GUINT_TO_POINTER (15), can_send_now_matches_online_write);
  static const char *const move_names[] = { "source-offline-not-sent", "destination-offline-not-sent",
    "destination-not-connected-not-sent", "both-connected-moved", "local-destination-moved",
    "local-source-destination-offline-not-sent", "repeating-offline-unsupported" };
  G_STATIC_ASSERT (G_N_ELEMENTS (move_names) == G_N_ELEMENTS (move_cases));
  for (guint i = 0; i < G_N_ELEMENTS (move_cases); i++)
    {
      g_autofree char *name = g_strdup_printf ("/calendar-write/online/move/%s", move_names[i]);
      g_test_add_data_func (name, GUINT_TO_POINTER (i), online_move_needs_both_calendars);
    }
  g_test_add_func ("/calendar-write/online/needs-online-kinds", needs_online_kinds);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-connected", GUINT_TO_POINTER (6), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-offline", GUINT_TO_POINTER (7), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-offline-while-connected", GUINT_TO_POINTER (8), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/caldav-not-connected-refreshes", GUINT_TO_POINTER (9), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/other-server-offline", GUINT_TO_POINTER (10), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/other-server-connected", GUINT_TO_POINTER (11), can_send_now_matches_online_write);
  g_test_add_data_func ("/calendar-write/can-send-now/local-always", GUINT_TO_POINTER (12), can_send_now_matches_online_write);
  g_test_add_func ("/calendar-write/can-send-now/no-check-defaults-true", can_send_now_defaults_to_true);
  g_test_add_func ("/calendar-write/complete-uid-set", complete_uid_set_preserves_detached);
  for (guint mode = 0; mode <= 10; mode++)
    {
      g_autofree char *name = g_strdup_printf ("/calendar-write/generated-revision/%u", mode);
      g_test_add_data_func (name, GUINT_TO_POINTER (mode), generated_occurrence_revision_lookup);
    }
  g_test_add_func ("/calendar-write/confirmed-create-and-snapshot", confirmed_create_and_snapshot);
  g_test_add_func ("/calendar-write/unknown-create-and-lookup", unknown_create_and_lookup);
  g_test_add_data_func ("/calendar-write/cancel-before-dispatch", GINT_TO_POINTER (TRUE), cancelled_write_is_not_confirmed);
  g_test_add_data_func ("/calendar-write/cancel-after-dispatch", GINT_TO_POINTER (FALSE), cancelled_write_is_not_confirmed);
  g_test_add_func ("/calendar-write/update-remove-completion", update_and_remove_wait_for_completion);
  g_test_add_data_func ("/calendar-write/confirmed-move", GINT_TO_POINTER (TRUE), move_only_deletes_after_destination_confirmation);
  g_test_add_data_func ("/calendar-write/partial-move", GINT_TO_POINTER (FALSE), move_only_deletes_after_destination_confirmation);
  g_test_add_data_func ("/calendar-write/unknown-destination", GINT_TO_POINTER (FALSE), unconfirmed_move_preserves_original);
  g_test_add_data_func ("/calendar-write/missing-destination-uid", GINT_TO_POINTER (TRUE), unconfirmed_move_preserves_original);
  g_test_add_func ("/calendar-write/recurring-move", recurring_move_is_rejected_before_dispatch);
  for (guint i = 0; i < G_N_ELEMENTS (reconnect_cases); i++)
    {
      g_autofree char *name = g_strdup_printf ("/calendar-write/reconnect/%s", reconnect_names[i]);
      g_test_add_data_func (name, GUINT_TO_POINTER (i), online_write_waits_for_reconnect);
    }
  g_test_add_data_func ("/calendar-write/reconnect/move-both-connect-moved", GUINT_TO_POINTER (0), online_move_waits_for_both);
  g_test_add_data_func ("/calendar-write/reconnect/move-destination-offline-at-once", GUINT_TO_POINTER (1), online_move_waits_for_both);
  g_test_add_data_func ("/calendar-write/reconnect/move-one-deadline", GUINT_TO_POINTER (2), online_move_waits_for_both);
  g_test_add_func ("/calendar-write/reconnect/rezone-by-uid-written", rezone_waits_for_reconnect);
  g_test_add_func ("/calendar-write/floating-stored-rid-under-utc-lookup", floating_stored_rid_under_utc_lookup);
  g_test_add_func ("/calendar-write/same-calendar-move-preserves-flags", same_calendar_move_preserves_flags);
  return g_test_run ();
}
