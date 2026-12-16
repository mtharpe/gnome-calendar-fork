/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-calendar-write.h"
#include "gcal-calendar-write-private.h"
#include "gcal-conference-series-split.h"
#include "gcal-reminders.h"

typedef struct
{
  GListModel *calendars;
  guint reconnect_total_ms, reconnect_settle_ms;
} GcalCalendarWriteBackendPrivate;

typedef struct
{
  GcalCalendarWriteKind kind;
  GcalRecurrenceModType mod;
  ECalComponent *snapshot;
  ECalClient *source_client;
  ECalClient *destination_client;
  char *source_uid;
  char *source_event_uid;
  char *destination_uid;
  char *destination_event_uid;
  ECalOperationFlags flags;
  /* A split sent with its UTC RECURRENCE-ID: the zone its new series goes
   * back to (#19), the calendar, and what was found of that series. */
  char *rezone_tzid;
  GcalCalendar *calendar;
  char *future_event_uid;
  GError *future_zone_pending;
  /* Its meetings as the stored series showed them, when it was read. */
  char *expected_meetings;
  /* The UIDs found at the edited meeting just before the split was sent
   * (#47), or NULL when not read: what EDS made is what appeared since. */
  GHashTable *before_uids;
} PendingWrite;

G_DEFINE_TYPE_WITH_PRIVATE (GcalCalendarWriteBackend, gcal_calendar_write_backend, G_TYPE_OBJECT)
G_DEFINE_BOXED_TYPE (GcalCalendarWriteResult, gcal_calendar_write_result, gcal_calendar_write_result_copy, gcal_calendar_write_result_free)

GcalCalendarWriteResult *
gcal_calendar_write_result_copy (const GcalCalendarWriteResult *result)
{
  GcalCalendarWriteResult *copy = g_new0 (GcalCalendarWriteResult, 1);

  copy->outcome = result->outcome;
  copy->source_uid = g_strdup (result->source_uid);
  copy->source_event_uid = g_strdup (result->source_event_uid);
  copy->destination_uid = g_strdup (result->destination_uid);
  copy->destination_event_uid = g_strdup (result->destination_event_uid);
  copy->diagnostic = result->diagnostic ? g_error_copy (result->diagnostic) : NULL;
  copy->future_event_uid = g_strdup (result->future_event_uid);
  copy->future_zone_pending = result->future_zone_pending ? g_error_copy (result->future_zone_pending) : NULL;
  copy->future_expected = g_strdup (result->future_expected);
  return copy;
}

void
gcal_calendar_write_result_free (GcalCalendarWriteResult *result)
{
  if (!result)
    return;
  g_free (result->source_uid);
  g_free (result->source_event_uid);
  g_free (result->destination_uid);
  g_free (result->destination_event_uid);
  g_clear_error (&result->diagnostic);
  g_free (result->future_event_uid);
  g_clear_error (&result->future_zone_pending);
  g_free (result->future_expected);
  g_free (result);
}

static void
pending_write_free (PendingWrite *write)
{
  g_clear_object (&write->snapshot);
  g_clear_object (&write->source_client);
  g_clear_object (&write->destination_client);
  g_free (write->source_uid);
  g_free (write->source_event_uid);
  g_free (write->destination_uid);
  g_free (write->destination_event_uid);
  g_free (write->rezone_tzid);
  g_clear_object (&write->calendar);
  g_free (write->future_event_uid);
  g_clear_error (&write->future_zone_pending);
  g_free (write->expected_meetings);
  g_clear_pointer (&write->before_uids, g_hash_table_unref);
  g_free (write);
}

static void
complete_write (GTask                    *task,
                GcalCalendarWriteOutcome outcome,
                GError                  *diagnostic)
{
  PendingWrite *write = g_task_get_task_data (task);
  GcalCalendarWriteResult *result = g_new0 (GcalCalendarWriteResult, 1);

  result->outcome = outcome;
  result->source_uid = g_strdup (write->source_uid);
  result->source_event_uid = g_strdup (write->source_event_uid);
  result->destination_uid = g_strdup (write->destination_uid);
  result->destination_event_uid = g_strdup (write->destination_event_uid);
  result->diagnostic = diagnostic;
  result->future_event_uid = g_strdup (write->future_event_uid);
  result->future_zone_pending = write->future_zone_pending ? g_error_copy (write->future_zone_pending) : NULL;
  result->future_expected = g_strdup (write->expected_meetings);
  g_task_return_pointer (task, result, (GDestroyNotify) gcal_calendar_write_result_free);
}

static gint64
snapshot_occurrence_start (ECalClient    *client,
                           ECalComponent *snapshot)
{
  ICalComponent *ical;
  ICalTime *when = NULL;
  ICalProperty *prop = NULL;
  ICalParameter *tzid_param = NULL;
  ICalTimezone *zone = NULL;
  gint64 start = 0;

  if (!snapshot)
    return 0;

  ical = e_cal_component_get_icalcomponent (snapshot);
  if (!ical)
    return 0;

  when = i_cal_component_get_recurrenceid (ical);
  if (when && !i_cal_time_is_null_time (when))
    prop = i_cal_component_get_first_property (ical, I_CAL_RECURRENCEID_PROPERTY);
  else
    {
      g_clear_object (&when);
      when = i_cal_component_get_dtstart (ical);
      prop = i_cal_component_get_first_property (ical, I_CAL_DTSTART_PROPERTY);
    }

  if (when && !i_cal_time_is_null_time (when))
    {
      if (i_cal_time_is_utc (when))
        zone = i_cal_timezone_get_utc_timezone ();
      else if (!i_cal_time_is_date (when))
        {
          tzid_param = prop ? i_cal_property_get_first_parameter (prop, I_CAL_TZID_PARAMETER) : NULL;
          if (tzid_param)
            {
              const gchar *tzid = i_cal_parameter_get_tzid (tzid_param);
              zone = i_cal_timezone_get_builtin_timezone (tzid);
              if (!zone)
                zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
              if (!zone && client)
                zone = e_cal_client_tzlookup_cb (tzid, client, NULL, NULL);
            }
          if (!zone)
            zone = i_cal_time_get_timezone (when);
        }
      if (!zone && client)
        zone = e_cal_client_get_default_timezone (client);
      if (!zone)
        zone = i_cal_timezone_get_utc_timezone ();

      start = (gint64) i_cal_time_as_timet_with_zone (when, zone);
    }

  g_clear_object (&tzid_param);
  g_clear_object (&prop);
  g_clear_object (&when);
  return start;
}

static void
on_removed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  PendingWrite *write = g_task_get_task_data (task);

  if (!e_cal_client_remove_object_finish (E_CAL_CLIENT (source), result, &error))
    complete_write (task, write->kind == GCAL_CALENDAR_WRITE_MOVE
                           ? GCAL_CALENDAR_WRITE_PARTIAL_MOVE : GCAL_CALENDAR_WRITE_UNKNOWN,
                     error ? g_steal_pointer (&error)
                           : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Calendar removal was not confirmed"));
  else
    {
      g_autofree char *rid = e_cal_component_get_recurid_as_string (write->snapshot);
      GcalRecurrenceModType withdraw_mod = write->kind == GCAL_CALENDAR_WRITE_REMOVE
                                         ? write->mod
                                         : (rid ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL);
      gint64 occur_start = snapshot_occurrence_start (E_CAL_CLIENT (source), write->snapshot);
      gcal_reminders_withdraw_event (g_application_get_default (), write->source_uid, write->source_event_uid,
                                     rid, occur_start, withdraw_mod);
      complete_write (task, GCAL_CALENDAR_WRITE_CONFIRMED, NULL);
    }
}

static void native_run (GcalCalendarWriteBackend *, GcalCalendarWriteKind, GcalCalendar *, ESource *, ECalComponent *,
                        GcalRecurrenceModType, ECalOperationFlags, gboolean, GCancellable *, GAsyncReadyCallback, gpointer);

/*
 * #19: a "this and future" split EDS made from a UTC RECURRENCE-ID starts its
 * new series in UTC, and its rule then runs there. EDS gives that series a
 * new UID it does not report. Its UID is known when journaled, or (#47) when
 * it is the only one that appeared at the edited meeting across the split's
 * own confirmed write: EDS makes the new series inside that modify
 * (e-cal-meta-backend.c, e_util_generate_uid), so it cannot be there before,
 * while a series that already existed is there both times (#29 R1). That
 * series is then written back in the edit's zone: guarded and online-only, so
 * it never overwrites a change made since, nor is queued to be replayed
 * unguarded. A series found by search alone is never written. The split is
 * the outcome; what is left of this follow-up is reported beside it.
 */
static void
rezone_left (GTask *task, GError *pending)
{
  PendingWrite *write = g_task_get_task_data (task);
  g_clear_error (&write->future_zone_pending);
  write->future_zone_pending = pending;
  complete_write (task, GCAL_CALENDAR_WRITE_CONFIRMED, NULL);
}

static void
on_rezoned (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (receipt && receipt->outcome == GCAL_CALENDAR_WRITE_CONFIRMED)
    rezone_left (task, NULL);
  else if (receipt)
    rezone_left (task, receipt->diagnostic ? g_error_copy (receipt->diagnostic)
                                           : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "The time zone write was not confirmed"));
  else
    rezone_left (task, g_steal_pointer (&error));
}

/* Whether @zoned shows the meetings the series had from the edited one on,
 * as the stored series showed them before the split, when known (#19). Not
 * known (the series unreadable, or its rule edited), a daily or longer rule
 * names the same days and hours in its zone; a finer one cannot be checked,
 * and EDS expands it by wall times across a DST change. */
static gboolean
rezone_keeps_meetings (PendingWrite *write, ECalComponent *zoned)
{
  if (!write->expected_meetings)
    {
      icalproperty *rule = icalcomponent_get_first_property (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (zoned))), ICAL_RRULE_PROPERTY);
      return rule && icalproperty_get_rrule (rule).freq >= ICAL_DAILY_RECURRENCE && icalproperty_get_rrule (rule).freq != ICAL_NO_RECURRENCE;
    }
  ICalTime *from = i_cal_component_get_recurrenceid (e_cal_component_get_icalcomponent (write->snapshot));
  if (!from) return FALSE;

  /* Journals written before digests stored the list itself. */
  g_autofree char *now = g_str_has_prefix (write->expected_meetings, "sha256:") ?
    gcal_conference_series_split_meetings_digest (zoned, from, e_cal_client_tzlookup_cb, write->source_client) :
    gcal_conference_series_split_meetings_from (zoned, from, e_cal_client_tzlookup_cb, write->source_client);
  g_object_unref (from);
  return now && g_str_equal (now, write->expected_meetings);
}

/* @future, as the calendar holds it, back in the edit's zone. */
static void
rezone_send (GTask *task, ECalComponent *future)
{
  PendingWrite *write = g_task_get_task_data (task);
  g_free (write->future_event_uid);
  write->future_event_uid = g_strdup (e_cal_component_get_uid (future));
  icalproperty *start = icalcomponent_get_first_property (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (future))), ICAL_DTSTART_PROPERTY);
  if (start && !icaltime_is_utc (icalproperty_get_dtstart (start)))
    {
      /* Already in a zone: an earlier try was written. */
      rezone_left (task, NULL);
      return;
    }
  ECalComponent *zoned = gcal_conference_series_split_rezone_future (future, write->rezone_tzid, e_cal_client_tzlookup_cb, write->source_client);
  if (!zoned) { rezone_left (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The new series cannot be put back in its zone")); return; }
  if (!rezone_keeps_meetings (write, zoned))
    {
      /* EDS would show other meetings than the series had (an hourly rule's
       * hours at a DST change): never written. */
      g_object_unref (zoned);
      rezone_left (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The new series cannot be put back in its zone safely"));
      return;
    }
  native_run (g_task_get_source_object (task), GCAL_CALENDAR_WRITE_UPDATE, write->calendar, NULL, zoned, GCAL_RECURRENCE_MOD_ALL,
              E_CAL_OPERATION_FLAG_CONFLICT_FAIL, TRUE, g_task_get_cancellable (task), on_rezoned, g_object_ref (task));
  g_object_unref (zoned);
}

/* Whether @candidate is the new series EDS split from @edit: another UID,
 * a recurring master starting at the edit's RECURRENCE-ID in UTC, with the
 * edit's summary. */
static gboolean
future_of (ECalComponent *candidate, ECalComponent *edit)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (candidate);
  if (e_cal_component_is_instance (candidate) || !e_cal_component_has_recurrences (candidate) ||
      !g_strcmp0 (e_cal_component_get_uid (candidate), e_cal_component_get_uid (edit)))
    return FALSE;
  icalproperty *start = icalcomponent_get_first_property (i_cal_object_get_native (I_CAL_OBJECT (ical)), ICAL_DTSTART_PROPERTY);
  icalproperty *rid = icalcomponent_get_first_property (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (edit))), ICAL_RECURRENCEID_PROPERTY);
  if (!start || !rid || icalproperty_get_first_parameter (start, ICAL_TZID_PARAMETER)) return FALSE;
  struct icaltimetype at = icalproperty_get_dtstart (start), wanted = icalproperty_get_recurrenceid (rid);
  if (!icaltime_is_utc (at) || !icaltime_is_utc (wanted) || icaltime_compare (at, wanted)) return FALSE;
  return !g_strcmp0 (i_cal_component_get_summary (ical), i_cal_component_get_summary (e_cal_component_get_icalcomponent (edit)));
}

static void
on_future_candidates (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  PendingWrite *write = g_task_get_task_data (task);
  GSList *components = NULL;
  if (!e_cal_client_get_object_list_as_comps_finish (E_CAL_CLIENT (source), result, &components, &error))
    {
      rezone_left (task, error ? g_steal_pointer (&error) : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "The new series was not read"));
      return;
    }
  /* #47: right after the split's own confirmed write, the new series is the
   * one recurring master, in any zone, whose UID was not there just before
   * it. Exactly one, still as EDS started it, is put back; none, or several
   * (another client may have zoned the real one meanwhile), is no proof. */
  /* The reads are not atomic: if the real new series disappears from this
   * read, an unrelated matching series created between reads could be the
   * sole apparent new UID. These guards cannot prove causation. */
  ECalComponent *appeared = NULL;
  guint n_appeared = 0;
  if (write->before_uids)
    for (GSList *item = components; item; item = item->next)
      {
        const char *uid = e_cal_component_get_uid (item->data);
        if (!uid || e_cal_component_is_instance (item->data) || !e_cal_component_has_recurrences (item->data) ||
            !g_strcmp0 (uid, write->source_event_uid) || g_hash_table_contains (write->before_uids, uid))
          continue;
        if (!appeared || g_strcmp0 (uid, e_cal_component_get_uid (appeared)))
          n_appeared++;
        appeared = item->data;
      }
  if (n_appeared == 1 && future_of (appeared, write->snapshot))
    {
      rezone_send (task, appeared);
      g_slist_free_full (components, g_object_unref);
      return;
    }
  gboolean found = FALSE;
  for (GSList *item = components; item && !found; item = item->next)
    found = future_of (item->data, write->snapshot);
  /* Otherwise a series found here, even the only one, is no proof it is
   * the new one: another may share its summary and start, the new one may
   * be zoned already (#29 R1). Its UID is neither written nor reported. */
  if (found) rezone_left (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "A series found may not be the new one"));
  else rezone_left (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The new series was not found"));
  g_slist_free_full (components, g_object_unref);
}

static void
on_future_series (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  GSList *components = NULL;
  if (!e_cal_client_get_objects_for_uid_finish (E_CAL_CLIENT (source), result, &components, &error))
    {
      rezone_left (task, error ? g_steal_pointer (&error) : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "The new series was not read"));
      return;
    }
  ECalComponent *master = NULL;
  for (GSList *item = components; item && !master; item = item->next)
    if (!e_cal_component_is_instance (item->data)) master = item->data;
  if (master) rezone_send (task, master);
  else rezone_left (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The new series was not found"));
  g_slist_free_full (components, g_object_unref);
}

/* What occurs in the second from the edited meeting's RECURRENCE-ID, where
 * EDS starts the new series; NULL without that identity. */
static char *
rezone_query (PendingWrite *write)
{
  ICalTime *from = i_cal_component_get_recurrenceid (e_cal_component_get_icalcomponent (write->snapshot));
  if (!from || i_cal_time_is_null_time (from))
    {
      g_clear_object (&from);
      return NULL;
    }
  ICalTime *to = i_cal_time_clone (from);
  i_cal_time_adjust (to, 0, 0, 0, 1);
  g_autofree char *a = i_cal_time_as_ical_string (from), *b = i_cal_time_as_ical_string (to);
  g_object_unref (from); g_object_unref (to);
  return g_strdup_printf ("(occur-in-time-range? (make-time \"%s\") (make-time \"%s\"))", a, b);
}

static void
rezone_find (GTask *task)
{
  PendingWrite *write = g_task_get_task_data (task);
  GCancellable *cancellable = g_task_get_cancellable (task);
  if (write->future_event_uid)
    {
      e_cal_client_get_objects_for_uid (write->source_client, write->future_event_uid, cancellable, on_future_series, task);
      return;
    }
  g_autofree char *query = rezone_query (write);
  if (!query)
    {
      rezone_left (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The meeting has no recurrence identity"));
      g_object_unref (task);
      return;
    }
  e_cal_client_get_object_list_as_comps (write->source_client, query, cancellable, on_future_candidates, task);
}

static void
on_updated (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  PendingWrite *write = g_task_get_task_data (task);

  if (!e_cal_client_modify_object_finish (E_CAL_CLIENT (source), result, &error))
    complete_write (task, GCAL_CALENDAR_WRITE_UNKNOWN,
                     error ? g_steal_pointer (&error)
                           : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Calendar update was not confirmed"));
  else if (write->rezone_tzid)
    rezone_find (g_steal_pointer (&task));
  else
    complete_write (task, GCAL_CALENDAR_WRITE_CONFIRMED, NULL);
}

static void
on_reply_received (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;

  if (!e_cal_client_receive_objects_finish (E_CAL_CLIENT (source), result, &error))
    complete_write (task, GCAL_CALENDAR_WRITE_UNKNOWN,
                    error ? g_steal_pointer (&error)
                          : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Calendar invitation reply was not confirmed"));
  else
    complete_write (task, GCAL_CALENDAR_WRITE_CONFIRMED, NULL);
}

/* EDS's CalDAV backend, also behind Google calendars (once named "google"),
 * splits a "this and future" modify at the RECURRENCE-ID exactly as sent. A
 * local calendar converts it to the series' zone itself. */
static gboolean
splits_at_sent_rid (GcalCalendar *calendar)
{
  ESource *source = gcal_calendar_get_source (calendar);
  if (!e_source_has_extension (source, E_SOURCE_EXTENSION_CALENDAR)) return FALSE;
  const char *name = e_source_backend_get_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR));
  return !g_strcmp0 (name, "caldav") || !g_strcmp0 (name, "google");
}

static gboolean
source_is_local (ESource *source)
{
  return source && e_source_has_extension (source, E_SOURCE_EXTENSION_CALENDAR) &&
         !g_strcmp0 (e_source_backend_get_backend_name (e_source_get_extension (source, E_SOURCE_EXTENSION_CALENDAR)), "local");
}

static gboolean
is_local (GcalCalendar *calendar)
{
  return source_is_local (gcal_calendar_get_source (calendar));
}

/* A server calendar's backend (e-cal-meta-backend.c) decides per write
 * whether it reaches the server: when it is offline, or connecting fails,
 * the write is kept in its offline cache and reported written, then
 * replayed once connected with KEEP_SERVER, which drops it (a 412 counts as
 * success) over a newer change, unguarded. Such a write is not sent: it
 * needs the calendar online and its backend connected now. Connected, the
 * backend holds a session and sends without connecting again; a failed
 * send is then a failed write, not a queued one. What remains is EDS going
 * offline between this check and the backend taking the write (its online
 * and connection state reach this process a moment later). A local calendar
 * is always reachable. Without a client there is nothing to check: the
 * write itself reports that. This is the synchronous check (can_send_now);
 * the online-only write itself waits, up to its bound (30 s), for a
 * calendar only disconnected or connecting to connect (#49, classify_reach
 * below). */
static gboolean
reaches_server (GcalCalendar *calendar, GError **error)
{
  ECalClient *client = gcal_calendar_get_client (calendar);
  if (!client || is_local (calendar))
    return TRUE;
  gboolean online = e_client_is_online (E_CLIENT (client));
  if (online && e_source_get_connection_status (gcal_calendar_get_source (calendar)) == E_SOURCE_CONNECTION_STATUS_CONNECTED)
    return TRUE;
  /* Online but not connected (after a failed login, or back from offline):
   * connecting is what a refresh starts with, so a later try finds the
   * backend connected. */
  if (online)
    e_client_refresh (E_CLIENT (client), NULL, NULL, NULL);
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE,
                       online ? "This calendar is not connected" : "This calendar is offline");
  return FALSE;
}

static gboolean
native_can_send_now (GcalCalendarWriteBackend *self, GcalCalendar *calendar, GError **error)
{
  return reaches_server (calendar, error);
}

/* Sends the split, @nullable_zoned or the snapshot. Takes @task. */
static void
split_send (GTask *task, ECalComponent *nullable_zoned)
{
  PendingWrite *write = g_task_get_task_data (task);
  /* EDS copies the component it is given. */
  e_cal_client_modify_object (write->source_client, e_cal_component_get_icalcomponent (nullable_zoned ? nullable_zoned : write->snapshot),
                              (ECalObjModType) write->mod, write->flags,
                              g_task_get_cancellable (task), on_updated, task);
}

static void
on_before_split (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  PendingWrite *write = g_task_get_task_data (task);
  GCancellable *cancellable = g_task_get_cancellable (task);
  GSList *components = NULL;

  /* Unread, the split is still sent; only its new series stays unknown. */
  if (!e_cal_client_get_object_list_as_comps_finish (E_CAL_CLIENT (source), result, &components, &error))
    g_debug ("Series at the edited meeting not read before splitting it: %s", error ? error->message : "unknown");
  else
    {
      /* Every UID there, whatever it is: none of them can be the new series. */
      write->before_uids = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      for (GSList *item = components; item; item = item->next)
        if (e_cal_component_get_uid (item->data))
          g_hash_table_add (write->before_uids, g_strdup (e_cal_component_get_uid (item->data)));
    }
  g_slist_free_full (components, g_object_unref);
  g_clear_error (&error);
  if (cancellable && g_cancellable_set_error_if_cancelled (cancellable, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  split_send (g_steal_pointer (&task), NULL);
}

/* What an online-only write does with a calendar (#49). After a suspend or a
 * dropped network, a server calendar reads online but DISCONNECTED (or
 * CONNECTING) until EDS reconnects, which it does on its own only if no
 * refresh ran in the last hour: such a write asks EDS to connect and waits
 * for it, once. AWAITING_CREDENTIALS and SSL_FAILED need the user (a sign-in,
 * a certificate), so waiting does not help: EDS is asked to connect, for a
 * later try, and the write fails at once, as offline does. */
typedef enum
{
  REACH_NOW,
  REACH_AFTER_WAIT,
  REACH_NEVER,
} Reach;

static Reach
classify_reach (GcalCalendar *calendar, gboolean waited, GError **error)
{
  ECalClient *client = gcal_calendar_get_client (calendar);
  if (!client || is_local (calendar))
    return REACH_NOW;
  gboolean online = e_client_is_online (E_CLIENT (client));
  ESourceConnectionStatus status = e_source_get_connection_status (gcal_calendar_get_source (calendar));
  if (online && status == E_SOURCE_CONNECTION_STATUS_CONNECTED)
    return REACH_NOW;
  if (online && !waited &&
      (status == E_SOURCE_CONNECTION_STATUS_DISCONNECTED || status == E_SOURCE_CONNECTION_STATUS_CONNECTING))
    return REACH_AFTER_WAIT;
  /* Once waited, nothing more is asked of EDS: the wait's refresh was it. */
  if (online && !waited)
    e_client_refresh (E_CLIENT (client), NULL, NULL, NULL);
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE,
                       online ? "This calendar is not connected" : "This calendar is offline");
  return REACH_NEVER;
}

static gboolean
same_calendar (GcalCalendar *a, GcalCalendar *b)
{
  return !g_strcmp0 (e_source_get_uid (gcal_calendar_get_source (a)), e_source_get_uid (gcal_calendar_get_source (b)));
}

/* Both calendars of a move are classified before any wait: either one that
 * can never take the write now fails it at once. FALSE with @error then;
 * else TRUE, and @wait says whether one of them is to be waited for. */
static gboolean
classify_pair (GcalCalendar *calendar, GcalCalendar *target, gboolean waited, gboolean *wait, GError **error)
{
  Reach reach = classify_reach (calendar, waited, error);
  if (reach == REACH_NEVER)
    return FALSE;
  *wait = reach == REACH_AFTER_WAIT;
  if (target && !same_calendar (calendar, target))
    {
      reach = classify_reach (target, waited, error);
      if (reach == REACH_NEVER)
        return FALSE;
      *wait = *wait || reach == REACH_AFTER_WAIT;
    }
  return TRUE;
}

/* A wait for calendars to connect, one at a time, under one deadline. EDS's
 * refresh (e-cal-meta-backend.c, ecmb_refresh_sync) connects first, so its
 * answer comes after the connection attempt; the CONNECTED status reaches
 * this process later, through the registry, and is watched for. Its
 * authentication failure path answers the refresh without an error and
 * never reports CONNECTED, hence the settle bound after the answer.
 * Main thread only. It ends exactly once (task cleared): every way out
 * disconnects, removes its timers and cancels a refresh still running; a
 * refresh answer or a timer firing after that does nothing. */
typedef struct
{
  grefcount ref;
  GTask *task;
  GcalCalendar *calendars[2];
  guint n_calendars, current;
  guint settle_ms;
  /* The calendar being waited for, and its refresh, while watched. */
  ESource *source;
  EClient *client;
  gulong status_handler, online_handler;
  GCancellable *refresh_cancel;
  gboolean refreshed;
  GSource *total_timer, *settle_timer, *cancelled;
} ReconnectWait;

typedef struct
{
  ReconnectWait *wait;
  GCancellable *cancel;
} RefreshReply;

static ReconnectWait *
reconnect_wait_ref (ReconnectWait *wait)
{
  g_ref_count_inc (&wait->ref);
  return wait;
}

static void
reconnect_wait_unref (ReconnectWait *wait)
{
  if (!g_ref_count_dec (&wait->ref))
    return;
  g_assert (!wait->task && !wait->source && !wait->total_timer && !wait->settle_timer && !wait->cancelled);
  for (guint i = 0; i < wait->n_calendars; i++)
    g_clear_object (&wait->calendars[i]);
  g_free (wait);
}

static void
drop_source (GSource **source)
{
  if (!*source)
    return;
  g_source_destroy (*source);
  g_clear_pointer (source, g_source_unref);
}

static GSource *
wait_attach (ReconnectWait *wait, GSource *source, GSourceFunc func)
{
  g_source_set_callback (source, func, reconnect_wait_ref (wait), (GDestroyNotify) reconnect_wait_unref);
  g_source_attach (source, g_task_get_context (wait->task));
  return source;
}

static const char *
wait_calendar_uid (ReconnectWait *wait)
{
  guint at = MIN (wait->current, wait->n_calendars - 1);
  return e_source_get_uid (gcal_calendar_get_source (wait->calendars[at]));
}

/* Stops watching the current calendar, and drops its refresh if running. */
static void
wait_unwatch (ReconnectWait *wait)
{
  if (wait->source)
    {
      g_clear_signal_handler (&wait->status_handler, wait->source);
      g_clear_signal_handler (&wait->online_handler, wait->client);
      g_clear_object (&wait->source);
      g_clear_object (&wait->client);
    }
  drop_source (&wait->settle_timer);
  if (wait->refresh_cancel)
    {
      g_cancellable_cancel (wait->refresh_cancel);
      g_clear_object (&wait->refresh_cancel);
    }
  wait->refreshed = FALSE;
}

/* Ends the wait: connected (@error NULL) or not. Releases the wait's own
 * reference; the caller holds another while it runs. */
static void
wait_end (ReconnectWait *wait, GError *error)
{
  if (!wait->task)
    {
      g_clear_error (&error);
      return;
    }
  g_debug ("Online-only write: calendar %s %s", wait_calendar_uid (wait),
           error ? error->message : "connected");
  wait_unwatch (wait);
  drop_source (&wait->total_timer);
  drop_source (&wait->cancelled);
  g_autoptr (GTask) task = g_steal_pointer (&wait->task);
  if (error)
    g_task_return_error (task, error);
  else
    g_task_return_boolean (task, TRUE);
  reconnect_wait_unref (wait);
}

static void
wait_fail (ReconnectWait *wait, gboolean offline)
{
  wait_end (wait, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE,
                                       offline ? "This calendar is offline" : "This calendar is not connected"));
}

static void wait_next (ReconnectWait *wait);

static void
on_wait_notify (GObject *object, GParamSpec *pspec, gpointer data)
{
  ReconnectWait *wait = reconnect_wait_ref (data);
  /* Read through the getters, never the notified value. */
  if (wait->task && wait->source)
    {
      if (!e_client_is_online (wait->client))
        wait_fail (wait, TRUE);
      else
        {
          ESourceConnectionStatus status = e_source_get_connection_status (wait->source);
          if (status == E_SOURCE_CONNECTION_STATUS_CONNECTED)
            {
              wait_unwatch (wait);
              wait->current++;
              wait_next (wait);
            }
          /* Before the refresh answers, anything else is EDS on its way. */
          else if (wait->refreshed && status != E_SOURCE_CONNECTION_STATUS_CONNECTING)
            wait_fail (wait, FALSE);
        }
    }
  reconnect_wait_unref (wait);
}

static gboolean
on_wait_settled (gpointer data)
{
  ReconnectWait *wait = reconnect_wait_ref (data);
  g_clear_pointer (&wait->settle_timer, g_source_unref);
  wait_fail (wait, FALSE);
  reconnect_wait_unref (wait);
  return G_SOURCE_REMOVE;
}

static gboolean
on_wait_expired (gpointer data)
{
  ReconnectWait *wait = reconnect_wait_ref (data);
  g_clear_pointer (&wait->total_timer, g_source_unref);
  wait_fail (wait, FALSE);
  reconnect_wait_unref (wait);
  return G_SOURCE_REMOVE;
}

static gboolean
on_wait_cancelled (GCancellable *cancellable, gpointer data)
{
  ReconnectWait *wait = reconnect_wait_ref (data);
  GError *error = NULL;
  g_clear_pointer (&wait->cancelled, g_source_unref);
  g_cancellable_set_error_if_cancelled (cancellable, &error);
  wait_end (wait, error ? error : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Operation was cancelled"));
  reconnect_wait_unref (wait);
  return G_SOURCE_REMOVE;
}

static void
on_wait_refreshed (GObject *source, GAsyncResult *result, gpointer data)
{
  RefreshReply *reply = data;
  ReconnectWait *wait = reply->wait;
  g_autoptr (GError) error = NULL;
  gboolean done = e_client_refresh_finish (E_CLIENT (source), result, &error);
  /* Dropped (the wait moved on or ended): nothing to do. */
  if (wait->task && !g_cancellable_is_cancelled (reply->cancel))
    {
      if (!done)
        {
          /* Power saver, a metered network, a host not found: EDS will not
           * connect now. */
          g_debug ("Online-only write: calendar %s did not connect: %s", wait_calendar_uid (wait),
                   error ? error->message : "unknown error");
          wait_fail (wait, FALSE);
        }
      else if (!e_client_is_online (wait->client))
        wait_fail (wait, TRUE);
      else if (e_source_get_connection_status (wait->source) == E_SOURCE_CONNECTION_STATUS_CONNECTED)
        {
          wait_unwatch (wait);
          wait->current++;
          wait_next (wait);
        }
      else
        {
          /* Its status may still be on its way through the registry. */
          wait->refreshed = TRUE;
          wait->settle_timer = wait_attach (wait, g_timeout_source_new (wait->settle_ms), on_wait_settled);
        }
    }
  g_object_unref (reply->cancel);
  reconnect_wait_unref (wait);
  g_free (reply);
}

/* Waits for the next calendar not connected, or ends connected. */
static void
wait_next (ReconnectWait *wait)
{
  for (; wait->current < wait->n_calendars; wait->current++)
    {
      GcalCalendar *calendar = wait->calendars[wait->current];
      ECalClient *client = gcal_calendar_get_client (calendar);
      if (!client || is_local (calendar))
        continue;
      if (!e_client_is_online (E_CLIENT (client)))
        {
          wait_fail (wait, TRUE);
          return;
        }
      ESourceConnectionStatus status = e_source_get_connection_status (gcal_calendar_get_source (calendar));
      if (status == E_SOURCE_CONNECTION_STATUS_CONNECTED)
        continue;
      if (status != E_SOURCE_CONNECTION_STATUS_DISCONNECTED && status != E_SOURCE_CONNECTION_STATUS_CONNECTING)
        {
          wait_fail (wait, FALSE);
          return;
        }
      wait->source = g_object_ref (gcal_calendar_get_source (calendar));
      wait->client = E_CLIENT (g_object_ref (client));
      wait->status_handler = g_signal_connect (wait->source, "notify::connection-status", G_CALLBACK (on_wait_notify), wait);
      wait->online_handler = g_signal_connect (wait->client, "notify::online", G_CALLBACK (on_wait_notify), wait);
      wait->refresh_cancel = g_cancellable_new ();
      RefreshReply *reply = g_new0 (RefreshReply, 1);
      reply->wait = reconnect_wait_ref (wait);
      reply->cancel = g_object_ref (wait->refresh_cancel);
      g_debug ("Online-only write: waiting for calendar %s to connect", e_source_get_uid (wait->source));
      e_client_refresh (wait->client, wait->refresh_cancel, on_wait_refreshed, reply);
      return;
    }
  wait_end (wait, NULL);
}

/* Takes @task. */
static void
reconnect_wait_start (GTask *task, GcalCalendar *calendar, GcalCalendar *target)
{
  GcalCalendarWriteBackendPrivate *priv = gcal_calendar_write_backend_get_instance_private (g_task_get_source_object (task));
  GCancellable *cancellable = g_task_get_cancellable (task);
  ReconnectWait *wait = g_new0 (ReconnectWait, 1);

  g_ref_count_init (&wait->ref);
  wait->task = task;
  wait->settle_ms = priv->reconnect_settle_ms;
  wait->calendars[wait->n_calendars++] = g_object_ref (calendar);
  if (target && !same_calendar (calendar, target))
    wait->calendars[wait->n_calendars++] = g_object_ref (target);
  wait->total_timer = wait_attach (wait, g_timeout_source_new (priv->reconnect_total_ms), on_wait_expired);
  if (cancellable)
    wait->cancelled = wait_attach (wait, g_cancellable_source_new (cancellable), (GSourceFunc) on_wait_cancelled);
  /* The wait's own reference is released when it ends. */
  ReconnectWait *running = reconnect_wait_ref (wait);
  wait_next (running);
  reconnect_wait_unref (running);
}

static void
on_series_read (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  ECalComponent *zoned = NULL;
  PendingWrite *write = g_task_get_task_data (task);
  GCancellable *cancellable = g_task_get_cancellable (task);
  GSList *components = NULL;

  /* The stored series as the backend splits it. Unreadable, the meeting is
   * sent with its UTC RECURRENCE-ID, as when the zoned form is unsafe. */
  if (!e_cal_client_get_objects_for_uid_finish (E_CAL_CLIENT (source), result, &components, &error))
    g_debug ("Series not read before splitting it: %s", error ? error->message : "unknown");
  ECalComponent *master = NULL;
  for (GSList *item = components; item && !master; item = item->next)
    if (!e_cal_component_is_instance (item->data)) master = item->data;
  if (master)
    zoned = gcal_conference_series_split_zoned_future (master, write->snapshot, e_cal_client_tzlookup_cb, source);
  /* Then the new series may start in UTC: put it back in the edit's zone
   * once saved, where its rule's days and hours are wall times. From the
   * first meeting EDS edits the whole series instead. */
  icalproperty *start = icalcomponent_get_first_property (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (write->snapshot))), ICAL_DTSTART_PROPERTY);
  ICalTime *rid = i_cal_component_get_recurrenceid (e_cal_component_get_icalcomponent (write->snapshot));
  if (!zoned && gcal_conference_series_split_future_starts_in_utc (write->snapshot) &&
      !(master && e_cal_util_is_first_instance (master, rid, e_cal_client_tzlookup_cb, source)))
    {
      write->rezone_tzid = g_strdup (icalparameter_get_tzid (icalproperty_get_first_parameter (start, ICAL_TZID_PARAMETER)));
      /* What the series showed from the edited meeting on, before it is
       * split, when the edit keeps its recurrence. */
      if (master && gcal_conference_series_split_keeps_recurrence (master, write->snapshot, e_cal_client_tzlookup_cb, source))
        write->expected_meetings = gcal_conference_series_split_meetings_digest (master, rid, e_cal_client_tzlookup_cb, source);
    }
  g_clear_object (&rid);
  g_slist_free_full (components, g_object_unref);
  g_clear_error (&error);
  if (cancellable && g_cancellable_set_error_if_cancelled (cancellable, &error))
    {
      g_clear_object (&zoned);
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  /* Sent in UTC (no zoned form): what is at the edited meeting before the
   * split (#47). */
  g_autofree char *query = write->rezone_tzid && !zoned ? rezone_query (write) : NULL;
  if (query)
    {
      e_cal_client_get_object_list_as_comps (E_CAL_CLIENT (source), query, cancellable, on_before_split, g_steal_pointer (&task));
      return;
    }
  split_send (g_steal_pointer (&task), zoned);
  g_clear_object (&zoned);
}

static void
on_created (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autofree char *uid = NULL;
  g_autofree char *rid = NULL;
  PendingWrite *write = g_task_get_task_data (task);
  GCancellable *cancellable = g_task_get_cancellable (task);

  if (!e_cal_client_create_object_finish (E_CAL_CLIENT (source), result, &uid, &error) || !uid || !*uid)
    {
      complete_write (task, GCAL_CALENDAR_WRITE_UNKNOWN,
                       error ? g_steal_pointer (&error)
                             : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Calendar did not confirm the created event ID"));
      return;
    }
  if (write->kind != GCAL_CALENDAR_WRITE_MOVE)
    {
      g_free (write->source_event_uid);
      write->source_event_uid = g_steal_pointer (&uid);
      complete_write (task, GCAL_CALENDAR_WRITE_CONFIRMED, NULL);
      return;
    }

  write->destination_event_uid = g_steal_pointer (&uid);
  if (cancellable && g_cancellable_set_error_if_cancelled (cancellable, &error))
    {
      complete_write (task, GCAL_CALENDAR_WRITE_PARTIAL_MOVE, g_steal_pointer (&error));
      return;
    }
  /* The original remains untouched until a concrete destination UID is known. */
  rid = e_cal_component_get_recurid_as_string (write->snapshot);
  e_cal_client_remove_object (write->source_client, write->source_event_uid, rid,
                              E_CAL_OBJ_MOD_THIS, E_CAL_OPERATION_FLAG_NONE, cancellable,
                              on_removed, g_object_ref (task));
}

static GcalCalendar *
find_calendar (GcalCalendarWriteBackend *self, ESource *source)
{
  GcalCalendarWriteBackendPrivate *priv = gcal_calendar_write_backend_get_instance_private (self);

  if (!priv->calendars)
    return NULL;
  for (guint i = 0; i < g_list_model_get_n_items (priv->calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (priv->calendars, i);

      if (g_strcmp0 (e_source_get_uid (source), e_source_get_uid (gcal_calendar_get_source (calendar))) == 0)
        return g_steal_pointer (&calendar);
    }
  return NULL;
}

/* A write between its call and its dispatch: what it was asked for. */
typedef struct
{
  GTask *task;
  GcalCalendarWriteKind kind;
  GcalCalendar *calendar;
  ESource *destination;
  ECalComponent *snapshot;
  GcalRecurrenceModType mod;
  ECalOperationFlags flags;
  gboolean online_only;
} WriteRequest;

static void
write_request_free (WriteRequest *request)
{
  g_clear_object (&request->task);
  g_clear_object (&request->calendar);
  g_clear_object (&request->destination);
  g_clear_object (&request->snapshot);
  g_free (request);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (WriteRequest, write_request_free)

static void native_preflight (WriteRequest *request, gboolean waited);

static void
on_reachable (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (WriteRequest) request = data;
  g_autoptr (GError) error = NULL;

  if (!gcal_calendar_write_backend_await_reachable_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error))
    {
      g_task_return_error (request->task, g_steal_pointer (&error));
      return;
    }
  /* Connected now: every check again, once, then sent or refused. */
  native_preflight (g_steal_pointer (&request), TRUE);
}

static void
native_run (GcalCalendarWriteBackend *self,
            GcalCalendarWriteKind     kind,
            GcalCalendar             *calendar,
            ESource                  *destination,
            ECalComponent            *snapshot,
            GcalRecurrenceModType     mod,
            ECalOperationFlags        flags,
            gboolean                  online_only,
            GCancellable             *cancellable,
            GAsyncReadyCallback       callback,
            gpointer                  data)
{
  WriteRequest *request = g_new0 (WriteRequest, 1);

  request->task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (request->task, gcal_calendar_write_backend_run_async);
  g_task_set_check_cancellable (request->task, FALSE);
  request->kind = kind;
  request->calendar = g_object_ref (calendar);
  request->destination = destination ? g_object_ref (destination) : NULL;
  request->snapshot = g_object_ref (snapshot);
  request->mod = mod;
  request->flags = flags;
  request->online_only = online_only;
  native_preflight (request, FALSE);
}

/* Takes @request. @waited: run again after a wait for a connection, which
 * never waits again. */
static void
native_preflight (WriteRequest *request, gboolean waited)
{
  /* Its fields stay borrowed below until the write holds its own. */
  g_autoptr (WriteRequest) owned = request;
  GcalCalendarWriteBackend *self = g_task_get_source_object (request->task);
  GCancellable *cancellable = g_task_get_cancellable (request->task);
  GcalCalendarWriteKind kind = request->kind;
  GcalCalendar *calendar = request->calendar;
  ESource *destination = request->destination;
  ECalComponent *snapshot = request->snapshot;
  GcalRecurrenceModType mod = request->mod;
  ECalOperationFlags flags = request->flags;
  g_autoptr (GTask) task = g_object_ref (request->task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendar) target = NULL;
  g_autofree char *rid = NULL;
  ECalClient *client = gcal_calendar_get_client (calendar);
  ECalClient *target_client = NULL;
  PendingWrite *write;
  gboolean wait = FALSE;

  if (cancellable && g_cancellable_set_error_if_cancelled (cancellable, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (kind < GCAL_CALENDAR_WRITE_CREATE || kind > GCAL_CALENDAR_WRITE_RECEIVE_REPLY)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Unknown calendar write operation");
      return;
    }
  if (!client)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "Calendar is not connected");
      return;
    }
  if (e_client_is_readonly (E_CLIENT (client)))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                               "Calendar is read-only");
      return;
    }
  if (!e_cal_component_get_uid (snapshot) || !*e_cal_component_get_uid (snapshot))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Event has no stable ID");
      return;
    }
  if (kind == GCAL_CALENDAR_WRITE_MOVE && destination &&
      g_strcmp0 (e_source_get_uid (destination), e_source_get_uid (gcal_calendar_get_source (calendar))) &&
      (e_cal_component_has_recurrences (snapshot) || e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (snapshot))))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "Moving recurring events requires preserving the complete series and its exceptions");
      return;
    }
  if (kind == GCAL_CALENDAR_WRITE_MOVE)
    {
      target = destination ? find_calendar (self, destination) : NULL;
      target_client = target ? gcal_calendar_get_client (target) : NULL;
      if (!target_client || e_client_is_readonly (E_CLIENT (target_client)))
        {
          g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                   "Destination calendar is unavailable or read-only");
          return;
        }
    }

  if ((flags & E_CAL_OPERATION_FLAG_CONFLICT_FAIL) && is_local (calendar))
    /* A calendar on this computer has no server copy that could change
     * behind the read: nothing to refuse, so nothing to guard. */
    flags &= ~E_CAL_OPERATION_FLAG_CONFLICT_FAIL;
  else if ((flags & E_CAL_OPERATION_FLAG_CONFLICT_FAIL) && !splits_at_sent_rid (calendar))
    {
      /* Other servers' backends are not known to refuse a write over a change
       * not yet read. */
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                               "This calendar cannot refuse a write over a change made elsewhere");
      return;
    }
  /* A move to another calendar writes both: each must reach its server
   * (#26). Either one only waiting to connect is waited for (#49). */
  if (request->online_only && !classify_pair (calendar, target, waited, &wait, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (wait)
    {
      gcal_calendar_write_backend_await_reachable_async (self, calendar, target, cancellable, on_reachable, g_steal_pointer (&owned));
      return;
    }

  write = g_new0 (PendingWrite, 1);
  write->kind = kind;
  write->mod = mod;
  write->flags = flags;
  write->snapshot = g_object_ref (snapshot);
  write->source_client = g_object_ref (client);
  write->calendar = g_object_ref (calendar);
  write->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
  write->source_event_uid = g_strdup (e_cal_component_get_uid (snapshot));
  if (target)
    {
      write->destination_client = g_object_ref (target_client);
      write->destination_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (target)));
    }
  g_task_set_task_data (task, write, (GDestroyNotify) pending_write_free);

  switch (kind)
    {
    case GCAL_CALENDAR_WRITE_CREATE:
      e_cal_client_create_object (client, e_cal_component_get_icalcomponent (snapshot),
                                  flags, cancellable, on_created, g_object_ref (task));
      break;
    case GCAL_CALENDAR_WRITE_MOVE:
      if (!g_str_equal (write->source_uid, write->destination_uid))
        {
          e_cal_client_create_object (write->destination_client, e_cal_component_get_icalcomponent (snapshot),
                                      E_CAL_OPERATION_FLAG_NONE, cancellable, on_created, g_object_ref (task));
          break;
        }
      write->destination_event_uid = g_strdup (write->source_event_uid);
      G_GNUC_FALLTHROUGH;
    case GCAL_CALENDAR_WRITE_UPDATE:
      /* Only what is sent changes: the snapshot and its identity stay. */
      if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && e_cal_component_is_instance (snapshot) && splits_at_sent_rid (calendar))
        {
          e_cal_client_get_objects_for_uid (client, write->source_event_uid, cancellable, on_series_read, g_object_ref (task));
          break;
        }
      e_cal_client_modify_object (client, e_cal_component_get_icalcomponent (snapshot),
                                  (ECalObjModType) mod, flags,
                                  cancellable, on_updated, g_object_ref (task));
      break;
    case GCAL_CALENDAR_WRITE_REMOVE:
      rid = mod == GCAL_RECURRENCE_MOD_ALL ? NULL : e_cal_component_get_recurid_as_string (snapshot);
      e_cal_client_remove_object (client, write->source_event_uid, rid, (ECalObjModType) mod,
                                  flags, cancellable, on_removed, g_object_ref (task));
      break;
    case GCAL_CALENDAR_WRITE_RECEIVE_REPLY:
      {
        /* EWS and Microsoft 365 backends deliver meeting responses via iTIP
         * METHOD:REPLY passed to e_cal_client_receive_objects(). */
        ICalComponent *vcal = i_cal_component_new_vcalendar ();
        ICalComponent *vevent = i_cal_component_clone (e_cal_component_get_icalcomponent (snapshot));

        i_cal_component_set_method (vcal, I_CAL_METHOD_REPLY);
        i_cal_component_take_component (vcal, vevent);
        e_cal_client_receive_objects (client, vcal, flags, cancellable, on_reply_received, g_object_ref (task));
        g_object_unref (vcal);
      }
      break;
    }
}

static void
native_run_async (GcalCalendarWriteBackend *self, GcalCalendarWriteKind kind, GcalCalendar *calendar,
                  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod,
                  GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  native_run (self, kind, calendar, destination, snapshot, mod, E_CAL_OPERATION_FLAG_NONE, FALSE, cancellable, callback, data);
}

static void
native_run_guarded_async (GcalCalendarWriteBackend *self, GcalCalendarWriteKind kind, GcalCalendar *calendar,
                          ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod,
                          GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  /* CalDAV then sends If-Match and reports 412 as E_CLIENT_ERROR_OUT_OF_SYNC
   * (e-cal-backend-caldav.c); a forced write is the KEEP_LOCAL default. A
   * queued write would be replayed without it. */
  native_run (self, kind, calendar, destination, snapshot, mod, E_CAL_OPERATION_FLAG_CONFLICT_FAIL, TRUE, cancellable, callback, data);
}

static void
native_run_online_async (GcalCalendarWriteBackend *self, GcalCalendarWriteKind kind, GcalCalendar *calendar,
                         ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod,
                         GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  native_run (self, kind, calendar, destination, snapshot, mod, E_CAL_OPERATION_FLAG_NONE, TRUE, cancellable, callback, data);
}

static void
native_rezone_future_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar, const char *future_uid, ECalComponent *edit,
                            const char *expected, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  ECalClient *client = gcal_calendar_get_client (calendar);
  g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
  g_task_set_check_cancellable (task, FALSE);
  if (!client)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "Calendar is not connected");
      return;
    }
  icalproperty *start = icalcomponent_get_first_property (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (edit))), ICAL_DTSTART_PROPERTY);
  icalparameter *tzid = start ? icalproperty_get_first_parameter (start, ICAL_TZID_PARAMETER) : NULL;
  PendingWrite *write = g_new0 (PendingWrite, 1);
  write->kind = GCAL_CALENDAR_WRITE_UPDATE;
  write->mod = GCAL_RECURRENCE_MOD_THIS_AND_FUTURE;
  write->snapshot = g_object_ref (edit);
  write->source_client = g_object_ref (client);
  write->calendar = g_object_ref (calendar);
  write->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
  write->source_event_uid = g_strdup (e_cal_component_get_uid (edit));
  write->future_event_uid = g_strdup (future_uid);
  write->expected_meetings = g_strdup (expected);
  write->rezone_tzid = tzid ? g_strdup (icalparameter_get_tzid (tzid)) : NULL;
  g_task_set_task_data (task, write, (GDestroyNotify) pending_write_free);
  if (!write->rezone_tzid || !g_strcmp0 (write->rezone_tzid, "UTC"))
    {
      /* Nothing to put back: the edit has no zone. */
      complete_write (task, GCAL_CALENDAR_WRITE_CONFIRMED, NULL);
      return;
    }
  rezone_find (g_steal_pointer (&task));
}

static void
on_lookup (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  ICalComponent *component = NULL;

  if (!e_cal_client_get_object_finish (E_CAL_CLIENT (source), result, &component, &error))
    g_task_return_error (task, error ? g_steal_pointer (&error)
                                    : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "Calendar lookup failed"));
  else
    g_task_return_pointer (task, component, g_object_unref);
}

/* An expanded recurrence is a projection, not necessarily a stored object.
 * Resolve it from an authoritative UID set rather than a GetObject(uid, rid)
 * miss. This mirrors libecal's add_instance_cb used by Calendar's monitor. */
typedef struct
{
  ECalClient *client;
  char *uid, *rid;
  GSList *components;
  ICalTimezone *default_zone;
  ICalTimezone *zone;
  ICalTime *requested;
  ICalComponent *found;
  guint matches;
  /* check_occurrences (#38): the scope removed, @requested as a time, the
   * RECURRENCE-IDs of the stored occurrences, and whether one is left. */
  GcalRecurrenceModType mod;
  gint64 at;
  GArray *stored;
  gboolean present;
} InstanceLookup;

static void
instance_lookup_free (InstanceLookup *lookup)
{
  g_clear_object (&lookup->client);
  g_clear_object (&lookup->requested);
  g_clear_object (&lookup->found);
  g_clear_pointer (&lookup->stored, g_array_unref);
  g_slist_free_full (lookup->components, g_object_unref);
  g_free (lookup->uid); g_free (lookup->rid); g_free (lookup);
}

static ICalTimezone *
instance_timezone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  InstanceLookup *lookup = data;
  if (!tzid || !*tzid) return lookup->default_zone;
  if (g_str_equal (tzid, "UTC")) return i_cal_timezone_get_utc_timezone ();
  ICalTimezone *zone = i_cal_timezone_get_builtin_timezone (tzid);
  if (!zone) zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
  if (!zone && lookup->client) zone = e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (lookup->client), tzid);
  if (!zone) g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "The recurrence timezone could not be verified");
  return zone;
}

static gboolean
instance_matches (InstanceLookup *lookup, ICalComponent *component, GError **error)
{
  ICalProperty *property = i_cal_component_get_first_property (component, I_CAL_RECURRENCEID_PROPERTY);
  if (!property) return FALSE;
  ICalTime *rid = i_cal_property_get_recurrenceid (property);
  gboolean same = FALSE;
  if (!rid || !i_cal_time_is_valid_time (rid) || i_cal_time_is_null_time (rid))
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "The occurrence identity is invalid");
  else if (i_cal_time_is_date (rid) == i_cal_time_is_date (lookup->requested))
    {
      if (i_cal_time_is_date (rid))
        same = i_cal_time_get_year (rid) == i_cal_time_get_year (lookup->requested) &&
               i_cal_time_get_month (rid) == i_cal_time_get_month (lookup->requested) &&
               i_cal_time_get_day (rid) == i_cal_time_get_day (lookup->requested);
      else
        {
          ICalParameter *tz = i_cal_property_get_first_parameter (property, I_CAL_TZID_PARAMETER);
          ICalTimezone *zone = i_cal_time_is_utc (rid) ? i_cal_timezone_get_utc_timezone () :
            instance_timezone (tz ? i_cal_parameter_get_tzid (tz) : NULL, lookup, NULL, error);
          if (zone)
            same = i_cal_time_as_timet_with_zone (rid, zone) == i_cal_time_as_timet_with_zone (lookup->requested, lookup->zone);
          g_clear_object (&tz);
        }
    }
  g_clear_object (&rid); g_object_unref (property);
  return same;
}

static gboolean
project_generated_instance (ICalComponent *component, ICalTime *start, ICalTime *end,
                            gpointer data, GCancellable *cancel, GError **error)
{
  InstanceLookup *lookup = data;
  ECalComponent *instance = e_cal_component_new_from_icalcomponent (i_cal_component_clone (component));
  ECalComponentDateTime *date = e_cal_component_datetime_new (start, i_cal_time_get_tzid (start));
  e_cal_component_set_dtstart (instance, date);
  if (!i_cal_time_is_date (start) && i_cal_time_get_tzid (start))
    {
      ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
      ICalTime *in_utc = i_cal_time_convert_to_zone (start, utc);
      i_cal_time_set_timezone (in_utc, utc);
      e_cal_component_datetime_take_value (date, in_utc);
      e_cal_component_datetime_set_tzid (date, "UTC");
    }
  ECalComponentRange *range = e_cal_component_range_new (E_CAL_COMPONENT_RANGE_SINGLE, date);
  e_cal_component_set_recurid (instance, range);
  e_cal_component_range_free (range); e_cal_component_datetime_free (date);
  date = e_cal_component_datetime_new (end, i_cal_time_get_tzid (end));
  e_cal_component_set_dtend (instance, date); e_cal_component_datetime_free (date);
  ICalComponent *projected = e_cal_component_get_icalcomponent (instance);
  gboolean match = instance_matches (lookup, projected, error);
  if (match) { lookup->matches++; g_set_object (&lookup->found, projected); }
  g_object_unref (instance);
  return !match && !(error && *error);
}

static void
resolve_instance_thread (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  InstanceLookup *lookup = data;
  g_autoptr (GError) error = NULL;
  ECalComponent *master = NULL;
  guint masters = 0;
  lookup->requested = i_cal_time_new_from_string (lookup->rid);
  if (!lookup->requested || !i_cal_time_is_valid_time (lookup->requested) || i_cal_time_is_null_time (lookup->requested))
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid recurrence identity"); return; }
  ICalTimezone *default_zone = e_cal_client_get_default_timezone (lookup->client);
  if (!default_zone) default_zone = i_cal_timezone_get_utc_timezone ();
  lookup->default_zone = default_zone;
  lookup->zone = default_zone;
  for (GSList *l = lookup->components; l; l = l->next)
    {
      ECalComponent *event = l->data;
      if (g_strcmp0 (e_cal_component_get_uid (event), lookup->uid))
        { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The series identity changed"); return; }
      if (!e_cal_component_is_instance (event)) { master = event; masters++; }
      else
        {
          ECalComponentRange *range = e_cal_component_get_recurid (event);
          gboolean single = range && e_cal_component_range_get_kind (range) == E_CAL_COMPONENT_RANGE_SINGLE;
          e_cal_component_range_free (range);
          if (!single)
            { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Range-based recurrence overrides cannot be verified safely"); return; }
        }
    }
  if (masters > 1)
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The series master is ambiguous"); return; }
  if (!i_cal_time_is_utc (lookup->requested) && master)
    {
      ECalComponentDateTime *date = e_cal_component_get_dtstart (master);
      const char *tzid = date ? e_cal_component_datetime_get_tzid (date) : NULL;
      if (tzid) lookup->zone = instance_timezone (tzid, lookup, cancel, &error);
      e_cal_component_datetime_free (date);
      if (!lookup->zone) { g_task_return_error (task, g_steal_pointer (&error)); return; }
    }
  if (i_cal_time_is_utc (lookup->requested)) lookup->zone = i_cal_timezone_get_utc_timezone ();
  for (GSList *l = lookup->components; l; l = l->next)
    {
      ICalComponent *component = e_cal_component_get_icalcomponent (l->data);
      if (instance_matches (lookup, component, &error))
        { lookup->matches++; g_set_object (&lookup->found, component); }
      if (error) { g_task_return_error (task, g_steal_pointer (&error)); return; }
    }
  if (!lookup->matches && master && e_cal_component_has_recurrences (master))
    {
      time_t anchor = i_cal_time_as_timet_with_zone (lookup->requested, lookup->zone);
      ICalTime *from = i_cal_time_new_from_timet_with_zone (anchor, FALSE, i_cal_timezone_get_utc_timezone ());
      ICalTime *to = i_cal_time_new_from_timet_with_zone (anchor + 1, FALSE, i_cal_timezone_get_utc_timezone ());
      gboolean ok = e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (master), from, to,
        project_generated_instance, lookup, instance_timezone, lookup, default_zone, cancel, &error);
      g_object_unref (from); g_object_unref (to);
      if (!ok && error) { g_task_return_error (task, g_steal_pointer (&error)); return; }
    }
  if (g_task_return_error_if_cancelled (task)) return;
  ICalProperty *status = lookup->found ? i_cal_component_get_first_property (lookup->found, I_CAL_STATUS_PROPERTY) : NULL;
  gboolean cancelled = status && i_cal_property_get_status (status) == I_CAL_STATUS_CANCELLED;
  g_clear_object (&status);
  if (lookup->matches != 1 || cancelled)
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The recurring occurrence could not be verified"); return; }
  g_task_return_pointer (task, g_steal_pointer (&lookup->found), g_object_unref);
}

static void
on_instance_set (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  InstanceLookup *lookup = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  if (!e_cal_client_get_objects_for_uid_finish (lookup->client, result, &lookup->components, &error))
    {
      /* EDS may collapse a failed remote reload into OBJECT_NOT_FOUND. This
       * read cannot establish absence and must never authorize remote cleanup. */
      if (!error || g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND))
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "The recurring series could not be verified");
      else g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_task_run_in_thread (task, resolve_instance_thread);
}

static void
native_lookup_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                     const char *uid, const char *rid, GCancellable *cancellable,
                     GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, cancellable, callback, data);
  ECalClient *client = gcal_calendar_get_client (calendar);

  g_task_set_source_tag (task, gcal_calendar_write_backend_lookup_async);
  if (!client || !uid || !*uid)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "Calendar lookup is unavailable");
      g_object_unref (task);
      return;
    }
  if (rid && *rid)
    {
      InstanceLookup *lookup = g_new0 (InstanceLookup, 1);
      lookup->client = g_object_ref (client); lookup->uid = g_strdup (uid); lookup->rid = g_strdup (rid);
      g_task_set_task_data (task, lookup, (GDestroyNotify) instance_lookup_free);
      e_cal_client_get_objects_for_uid (client, uid, cancellable, on_instance_set, task);
    }
  else e_cal_client_get_object (client, uid, rid, cancellable, on_lookup, task);
}

static void
component_set_free (gpointer data)
{
  g_slist_free_full (data, g_object_unref);
}

static void
on_series_lookup (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  GSList *components = NULL;
  if (!e_cal_client_get_objects_for_uid_finish (E_CAL_CLIENT (source), result, &components, &error) || !components)
    {
      component_set_free (components);
      /* A miss: never EDS's raw OBJECT_NOT_FOUND, which a server calendar's
       * meta backend also gives after a failed read (#29 R8). */
      if (!error || g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND))
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The calendar has no such recurring series");
      else g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_task_return_pointer (task, components, component_set_free);
}

static void
native_lookup_series_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar, const char *uid,
                            GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, cancel, callback, data);
  ECalClient *client = gcal_calendar_get_client (calendar);
  g_task_set_source_tag (task, gcal_calendar_write_backend_lookup_series_async);
  if (!client || !uid || !*uid)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "Series lookup is unavailable");
      g_object_unref (task); return;
    }
  e_cal_client_get_objects_for_uid (client, uid, cancel, on_series_lookup, task);
}

/*
 * #38: what a removal of occurrences left in its series. A lookup of the
 * RECURRENCE-ID alone cannot tell an occurrence that is gone (an EXDATE, a
 * cut rule, a cancelled override) from one it cannot read, so the series is
 * read whole and judged here. What cannot be judged is NOT_SUPPORTED, never
 * a guess either way.
 */
static gboolean
component_cancelled (ICalComponent *component)
{
  ICalProperty *status = component ? i_cal_component_get_first_property (component, I_CAL_STATUS_PROPERTY) : NULL;
  gboolean cancelled = status && i_cal_property_get_status (status) == I_CAL_STATUS_CANCELLED;
  g_clear_object (&status);
  return cancelled;
}

/* When @component's RECURRENCE-ID falls, as @lookup reads @requested. */
static gboolean
recurrence_time (InstanceLookup *lookup, ICalComponent *component, gint64 *at, GError **error)
{
  ICalProperty *property = i_cal_component_get_first_property (component, I_CAL_RECURRENCEID_PROPERTY);
  ICalTime *rid = property ? i_cal_property_get_recurrenceid (property) : NULL;
  gboolean known = FALSE;
  if (!rid || !i_cal_time_is_valid_time (rid) || i_cal_time_is_null_time (rid) ||
      i_cal_time_is_date (rid) != i_cal_time_is_date (lookup->requested))
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "The occurrence identity is invalid");
  else
    {
      ICalParameter *tz = i_cal_property_get_first_parameter (property, I_CAL_TZID_PARAMETER);
      ICalTimezone *zone = i_cal_time_is_utc (rid) ? i_cal_timezone_get_utc_timezone () :
        i_cal_time_is_date (rid) ? lookup->zone : instance_timezone (tz ? i_cal_parameter_get_tzid (tz) : NULL, lookup, NULL, error);
      if (zone)
        {
          *at = i_cal_time_as_timet_with_zone (rid, zone);
          known = TRUE;
        }
      g_clear_object (&tz);
    }
  g_clear_object (&rid);
  g_clear_object (&property);
  return known;
}

/* Generation callback: the first meeting the master still makes at or after
 * the removed one, unless a stored occurrence replaces it (judged itself). */
static gboolean
find_later_instance (ICalComponent *component, ICalTime *start, ICalTime *end,
                     gpointer data, GCancellable *cancel, GError **error)
{
  InstanceLookup *lookup = data;
  ICalTimezone *zone = i_cal_time_is_date (start) ? lookup->zone : (i_cal_time_get_timezone (start) ?: lookup->default_zone);
  gint64 at = i_cal_time_as_timet_with_zone (start, zone);
  if (at < lookup->at)
    return TRUE;
  for (guint i = 0; i < lookup->stored->len; i++)
    if (g_array_index (lookup->stored, gint64, i) == at)
      return TRUE;
  lookup->present = TRUE;
  return FALSE;
}

/* Whether every rule of @master ends by itself (COUNT or UNTIL): generating
 * it to libical's last year then stops at its end. */
static gboolean
rules_bounded (ICalComponent *master)
{
  gboolean bounded = TRUE;
  ICalProperty *property = i_cal_component_get_first_property (master, I_CAL_RRULE_PROPERTY);
  while (property)
    {
      ICalRecurrence *rule = i_cal_property_get_rrule (property);
      ICalTime *until = rule ? i_cal_recurrence_get_until (rule) : NULL;
      bounded = rule && (i_cal_recurrence_get_count (rule) > 0 || (until && !i_cal_time_is_null_time (until)));
      g_clear_object (&until);
      g_clear_object (&rule);
      g_object_unref (property);
      property = bounded ? i_cal_component_get_next_property (master, I_CAL_RRULE_PROPERTY) : NULL;
    }
  return bounded;
}

static gboolean
generate_from (InstanceLookup *lookup, ICalComponent *master, gint64 to, ICalTimezone *default_zone,
               GCancellable *cancel, GError **error)
{
  ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
  ICalTime *from = i_cal_time_new_from_timet_with_zone (lookup->at, FALSE, utc);
  ICalTime *until = i_cal_time_new_from_timet_with_zone (to, FALSE, utc);
  gboolean ok = e_cal_recur_generate_instances_sync (master, from, until, find_later_instance, lookup,
                                                     instance_timezone, lookup, default_zone, cancel, error);
  g_object_unref (from);
  g_object_unref (until);
  return ok || !(error && *error);
}

/* THIS_AND_FUTURE: a stored occurrence at or after the removed one that is not
 * cancelled, or one the master still makes. EDS walks a rule from its start
 * to the end of the interval asked, keeping every meeting in it, so the
 * search widens step by step: the meeting removed is found in the first. */
static gboolean
future_left (InstanceLookup *lookup, ECalComponent *master, ICalTimezone *default_zone,
             GCancellable *cancel, GError **error)
{
  static const gint64 days[] = { 1, 31, 366, 3660, 36600 };
  /* libical generates nothing after 2582. */
  const gint64 last = G_GINT64_CONSTANT (19344441600); /* 2583-01-01T00:00:00Z */
  lookup->stored = g_array_new (FALSE, FALSE, sizeof (gint64));
  for (GSList *l = lookup->components; l; l = l->next)
    {
      if (!e_cal_component_is_instance (l->data))
        continue;
      ICalComponent *stored = e_cal_component_get_icalcomponent (l->data);
      gint64 at;
      if (!recurrence_time (lookup, stored, &at, error))
        return FALSE;
      g_array_append_val (lookup->stored, at);
      if (at >= lookup->at && !component_cancelled (stored))
        lookup->present = TRUE;
    }
  if (lookup->present || !master)
    return TRUE;
  ICalComponent *ical = e_cal_component_get_icalcomponent (master);
  for (guint i = 0; i < G_N_ELEMENTS (days) && !lookup->present; i++)
    if (!generate_from (lookup, ical, MIN (lookup->at + days[i] * 24 * 60 * 60, last), default_zone, cancel, error))
      return FALSE;
  if (lookup->present)
    return TRUE;
  if (!rules_bounded (ical))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The series repeats without end but shows no later meeting");
      return FALSE;
    }
  return lookup->at >= last || generate_from (lookup, ical, last, default_zone, cancel, error);
}

/* THIS_ONLY: the stored occurrence with that RECURRENCE-ID, else the
 * master's projection, as resolve_instance_thread finds it. A master that no
 * longer repeats still makes its DTSTART (unless an EXDATE takes it), which
 * EDS generates like any other occurrence: never gone because it has no rule. */
static gboolean
single_left (InstanceLookup *lookup, ECalComponent *master, ICalTimezone *default_zone,
             GCancellable *cancel, GError **error)
{
  for (GSList *l = lookup->components; l; l = l->next)
    {
      ICalComponent *component = e_cal_component_get_icalcomponent (l->data);
      if (instance_matches (lookup, component, error))
        { lookup->matches++; g_set_object (&lookup->found, component); }
      if (error && *error)
        return FALSE;
    }
  if (!lookup->matches && master)
    {
      ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
      ICalTime *from = i_cal_time_new_from_timet_with_zone (lookup->at, FALSE, utc);
      ICalTime *to = i_cal_time_new_from_timet_with_zone (lookup->at + 1, FALSE, utc);
      gboolean ok = e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (master), from, to,
        project_generated_instance, lookup, instance_timezone, lookup, default_zone, cancel, error);
      g_object_unref (from); g_object_unref (to);
      if (!ok && error && *error)
        return FALSE;
    }
  if (lookup->matches > 1)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "Several occurrences have this identity");
      return FALSE;
    }
  lookup->present = lookup->matches == 1 && !component_cancelled (lookup->found);
  return TRUE;
}

/* Without a master, a stored RECURRENCE-ID is compared with @requested only
 * when both are the same kind of time: dates with a date, absolute times (UTC,
 * or in a named zone) with a UTC one, floating ones with a floating one. A
 * floating @requested is never given a zone read from today's records: the
 * same occurrence may since have been rewritten in another zone (#38 review
 * M2), so the zone it had cannot be told from them. */
static gboolean
masterless_comparable (InstanceLookup *lookup, GError **error)
{
  gboolean requested_date = i_cal_time_is_date (lookup->requested);
  gboolean requested_utc = !requested_date && i_cal_time_is_utc (lookup->requested);
  gboolean comparable = TRUE;
  for (GSList *l = lookup->components; l && comparable; l = l->next)
    {
      ICalComponent *component = e_cal_component_get_icalcomponent (l->data);
      ICalProperty *property = i_cal_component_get_first_property (component, I_CAL_RECURRENCEID_PROPERTY);
      ICalTime *rid = property ? i_cal_property_get_recurrenceid (property) : NULL;
      ICalParameter *tz = property ? i_cal_property_get_first_parameter (property, I_CAL_TZID_PARAMETER) : NULL;
      const char *tzid = tz ? i_cal_parameter_get_tzid (tz) : NULL;
      gboolean date = rid && i_cal_time_is_date (rid);
      gboolean absolute = rid && !date && (i_cal_time_is_utc (rid) || (tzid && *tzid));
      comparable = rid && !!date == !!requested_date && (requested_date || !!absolute == !!requested_utc);
      g_clear_object (&tz);
      g_clear_object (&rid);
      g_clear_object (&property);
    }
  if (!comparable)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The occurrence identity cannot be compared without its series");
  return comparable;
}

static void
check_occurrences_thread (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  InstanceLookup *lookup = data;
  g_autoptr (GError) error = NULL;
  ECalComponent *master = NULL;
  guint masters = 0;
  /* @requested in floating time, read in its master's zone. */
  gboolean inferred = FALSE;
  lookup->requested = i_cal_time_new_from_string (lookup->rid);
  if (!lookup->requested || !i_cal_time_is_valid_time (lookup->requested) || i_cal_time_is_null_time (lookup->requested))
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Invalid recurrence identity"); return; }
  ICalTimezone *default_zone = lookup->client ? e_cal_client_get_default_timezone (lookup->client) : NULL;
  if (!default_zone) default_zone = i_cal_timezone_get_utc_timezone ();
  lookup->default_zone = default_zone;
  lookup->zone = default_zone;
  for (GSList *l = lookup->components; l; l = l->next)
    {
      ECalComponent *event = l->data;
      if (g_strcmp0 (e_cal_component_get_uid (event), lookup->uid))
        { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The series identity changed"); return; }
      if (!e_cal_component_is_instance (event)) { master = event; masters++; }
      else
        {
          ECalComponentRange *range = e_cal_component_get_recurid (event);
          gboolean single = range && e_cal_component_range_get_kind (range) == E_CAL_COMPONENT_RANGE_SINGLE;
          e_cal_component_range_free (range);
          if (!single)
            { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Range-based recurrence overrides cannot be verified safely"); return; }
        }
    }
  if (masters > 1)
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The series master is ambiguous"); return; }
  if (master)
    {
      ECalComponentDateTime *date = e_cal_component_get_dtstart (master);
      ICalTime *value = date ? e_cal_component_datetime_get_value (date) : NULL;
      const char *tzid = date ? e_cal_component_datetime_get_tzid (date) : NULL;
      gboolean same_kind = value && !!i_cal_time_is_date (value) == !!i_cal_time_is_date (lookup->requested);
      if (same_kind && tzid && !i_cal_time_is_utc (lookup->requested))
        lookup->zone = instance_timezone (tzid, lookup, cancel, &error);
      inferred = same_kind && !i_cal_time_is_date (lookup->requested) && !i_cal_time_is_utc (lookup->requested) &&
                 ((tzid && *tzid) || i_cal_time_is_utc (value));
      e_cal_component_datetime_free (date);
      if (!same_kind)
        { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The occurrence identity does not fit its series"); return; }
      if (!lookup->zone)
        { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s", error->message); return; }
    }
  else if (!masterless_comparable (lookup, &error))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s", error->message);
      return;
    }
  if (i_cal_time_is_utc (lookup->requested)) lookup->zone = i_cal_timezone_get_utc_timezone ();
  lookup->at = i_cal_time_as_timet_with_zone (lookup->requested, lookup->zone);
  gboolean judged = lookup->mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE
    ? future_left (lookup, master, default_zone, cancel, &error)
    : single_left (lookup, master, default_zone, cancel, &error);
  if (g_task_return_error_if_cancelled (task))
    return;
  if (!judged)
    {
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_task_return_error (task, g_steal_pointer (&error));
      else
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s", error ? error->message : "The occurrences cannot be judged");
      return;
    }
  /* Read in a zone it did not name, @requested may stand for another
   * occurrence than the one removed (#38 review M2): found, the series still
   * has it; not found proves nothing. */
  if (!lookup->present && inferred)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The occurrence's zone cannot be told from its series");
      return;
    }
  g_task_return_int (task, lookup->present ? GCAL_CALENDAR_OCCURRENCES_PRESENT : GCAL_CALENDAR_OCCURRENCES_ABSENT);
}

static void
on_occurrence_set (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  InstanceLookup *lookup = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  lookup->components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (!lookup->components)
    {
      /* Read errors pass through; a miss is lookup_series' NOT_FOUND. */
      g_task_return_error (task, error ? g_steal_pointer (&error)
                                       : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The calendar has no such recurring series"));
      return;
    }
  g_task_run_in_thread (task, check_occurrences_thread);
}

static void
gcal_calendar_write_backend_finalize (GObject *object)
{
  GcalCalendarWriteBackendPrivate *priv = gcal_calendar_write_backend_get_instance_private (GCAL_CALENDAR_WRITE_BACKEND (object));

  g_clear_object (&priv->calendars);
  G_OBJECT_CLASS (gcal_calendar_write_backend_parent_class)->finalize (object);
}

static void
gcal_calendar_write_backend_class_init (GcalCalendarWriteBackendClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_calendar_write_backend_finalize;
  klass->run_async = native_run_async;
  klass->run_guarded_async = native_run_guarded_async;
  klass->run_online_async = native_run_online_async;
  klass->can_send_now = native_can_send_now;
  klass->rezone_future_async = native_rezone_future_async;
  klass->lookup_async = native_lookup_async;
  klass->lookup_series_async = native_lookup_series_async;
}

static void
gcal_calendar_write_backend_init (GcalCalendarWriteBackend *self)
{
  GcalCalendarWriteBackendPrivate *priv = gcal_calendar_write_backend_get_instance_private (self);

  priv->reconnect_total_ms = 30000;
  priv->reconnect_settle_ms = 5000;
}

void
gcal_calendar_write_backend_set_reconnect_bounds (GcalCalendarWriteBackend *self, guint total_ms, guint settle_ms)
{
  GcalCalendarWriteBackendPrivate *priv = gcal_calendar_write_backend_get_instance_private (self);

  priv->reconnect_total_ms = total_ms;
  priv->reconnect_settle_ms = settle_ms;
}

void
gcal_calendar_write_backend_await_reachable_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                                                  GcalCalendar *target, GCancellable *cancellable,
                                                  GAsyncReadyCallback callback, gpointer data)
{
  GTask *task = g_task_new (self, cancellable, callback, data);
  g_autoptr (GError) error = NULL;
  gboolean wait = FALSE;

  g_task_set_source_tag (task, gcal_calendar_write_backend_await_reachable_async);
  g_task_set_check_cancellable (task, FALSE);
  if (cancellable && g_cancellable_set_error_if_cancelled (cancellable, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      g_object_unref (task);
      return;
    }
  if (!classify_pair (calendar, target, FALSE, &wait, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      g_object_unref (task);
      return;
    }
  if (!wait)
    {
      g_task_return_boolean (task, TRUE);
      g_object_unref (task);
      return;
    }
  reconnect_wait_start (task, calendar, target);
}

gboolean
gcal_calendar_write_backend_await_reachable_finish (GcalCalendarWriteBackend *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

GcalCalendarWriteBackend *
gcal_calendar_write_backend_new (GListModel *calendars)
{
  GcalCalendarWriteBackend *self = g_object_new (GCAL_TYPE_CALENDAR_WRITE_BACKEND, NULL);
  GcalCalendarWriteBackendPrivate *priv = gcal_calendar_write_backend_get_instance_private (self);

  priv->calendars = g_object_ref (calendars);
  return self;
}

void
gcal_calendar_write_backend_run_async (GcalCalendarWriteBackend *self, GcalCalendarWriteKind kind,
                                      GcalCalendar *calendar, ESource *destination, ECalComponent *snapshot,
                                      GcalRecurrenceModType mod, GCancellable *cancellable,
                                      GAsyncReadyCallback callback, gpointer data)
{
  GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self)->run_async (self, kind, calendar, destination, snapshot, mod,
                                                         cancellable, callback, data);
}

void
gcal_calendar_write_backend_run_guarded_async (GcalCalendarWriteBackend *self, GcalCalendarWriteKind kind,
                                              GcalCalendar *calendar, ESource *destination, ECalComponent *snapshot,
                                              GcalRecurrenceModType mod, GCancellable *cancellable,
                                              GAsyncReadyCallback callback, gpointer data)
{
  GcalCalendarWriteBackendClass *klass = GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self);
  if (klass->run_guarded_async)
    {
      klass->run_guarded_async (self, kind, calendar, destination, snapshot, mod, cancellable, callback, data);
      return;
    }
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This calendar cannot refuse a write over a change made elsewhere");
}

void
gcal_calendar_write_backend_run_online_async (GcalCalendarWriteBackend *self, GcalCalendarWriteKind kind,
                                             GcalCalendar *calendar, ESource *destination, ECalComponent *snapshot,
                                             GcalRecurrenceModType mod, GCancellable *cancellable,
                                             GAsyncReadyCallback callback, gpointer data)
{
  GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self)->run_online_async (self, kind, calendar, destination, snapshot, mod,
                                                                cancellable, callback, data);
}

gboolean
gcal_calendar_write_backend_can_send_now (GcalCalendarWriteBackend *self, GcalCalendar *calendar, GError **error)
{
  GcalCalendarWriteBackendClass *klass = GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self);
  return !klass->can_send_now || klass->can_send_now (self, calendar, error);
}

static gboolean
repeats (ECalComponent *component)
{
  return component && (e_cal_component_is_instance (component) || e_cal_component_has_recurrences (component));
}

gboolean
gcal_calendar_write_backend_needs_online (GcalCalendarWriteKind kind, ECalComponent *before, ECalComponent *snapshot)
{
  return (kind == GCAL_CALENDAR_WRITE_UPDATE || kind == GCAL_CALENDAR_WRITE_MOVE) &&
         (repeats (snapshot) || repeats (before));
}

gboolean
gcal_calendar_write_backend_absence_is_authoritative (GcalCalendar *calendar)
{
  return calendar && is_local (calendar);
}

gboolean
gcal_calendar_write_source_absence_is_authoritative (ESource *source)
{
  return source_is_local (source);
}

gboolean
gcal_calendar_write_backend_may_rezone (GcalCalendar *calendar, ECalComponent *snapshot, GcalRecurrenceModType mod)
{
  return mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && e_cal_component_is_instance (snapshot) &&
         splits_at_sent_rid (calendar) && gcal_conference_series_split_future_starts_in_utc (snapshot);
}

void
gcal_calendar_write_backend_rezone_future_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                                                const char *future_uid, ECalComponent *edit, const char *expected,
                                                GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  GcalCalendarWriteBackendClass *klass = GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self);
  if (klass->rezone_future_async)
    {
      klass->rezone_future_async (self, calendar, future_uid, edit, expected, cancellable, callback, data);
      return;
    }
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
  g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This calendar cannot put a split series back in its zone");
}

GcalCalendarWriteResult *
gcal_calendar_write_backend_run_finish (GcalCalendarWriteBackend *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_calendar_write_backend_run_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
gcal_calendar_write_backend_lookup_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                                         const char *uid, const char *rid, GCancellable *cancellable,
                                         GAsyncReadyCallback callback, gpointer data)
{
  GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self)->lookup_async (self, calendar, uid, rid, cancellable, callback, data);
}

ICalComponent *
gcal_calendar_write_backend_lookup_finish (GcalCalendarWriteBackend *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_calendar_write_backend_lookup_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
gcal_calendar_write_backend_lookup_series_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                                                const char *uid, GCancellable *cancel,
                                                GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (GCAL_IS_CALENDAR_WRITE_BACKEND (self));
  GCAL_CALENDAR_WRITE_BACKEND_GET_CLASS (self)->lookup_series_async (self, calendar, uid, cancel, callback, data);
}

GSList *
gcal_calendar_write_backend_lookup_series_finish (GcalCalendarWriteBackend *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_calendar_write_backend_lookup_series_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

void
gcal_calendar_write_backend_check_occurrences_async (GcalCalendarWriteBackend *self, GcalCalendar *calendar,
                                                    const char *uid, const char *rid, GcalRecurrenceModType mod,
                                                    GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (GCAL_IS_CALENDAR_WRITE_BACKEND (self));
  GTask *task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_check_occurrences_async);
  if (!uid || !*uid || !rid || !*rid)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Only the occurrences of a series are checked");
      g_object_unref (task);
      return;
    }
  if (mod == GCAL_RECURRENCE_MOD_ALL)
    {
      /* A whole series is looked up as such, not by one occurrence. */
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "A whole series has no occurrences to check");
      g_object_unref (task);
      return;
    }
  ECalClient *client = calendar ? gcal_calendar_get_client (calendar) : NULL;
  InstanceLookup *lookup = g_new0 (InstanceLookup, 1);
  lookup->client = client ? g_object_ref (client) : NULL;
  lookup->uid = g_strdup (uid);
  lookup->rid = g_strdup (rid);
  lookup->mod = mod;
  g_task_set_task_data (task, lookup, (GDestroyNotify) instance_lookup_free);
  gcal_calendar_write_backend_lookup_series_async (self, calendar, uid, cancel, on_occurrence_set, task);
}

gboolean
gcal_calendar_write_backend_check_occurrences_finish (GcalCalendarWriteBackend *self, GAsyncResult *result,
                                                     GcalCalendarOccurrencesState *out_state, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_calendar_write_backend_check_occurrences_async, FALSE);
  gssize state = g_task_propagate_int (G_TASK (result), error);
  if (state < 0)
    return FALSE;
  if (out_state)
    *out_state = (GcalCalendarOccurrencesState) state;
  return TRUE;
}
