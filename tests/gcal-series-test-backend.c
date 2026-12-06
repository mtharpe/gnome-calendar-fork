/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-series-test-backend.h"
#include "gcal-calendar.h"
#include "gcal-calendar-write-private.h"

G_DEFINE_TYPE (SeriesBackend, series_backend, GCAL_TYPE_CALENDAR_WRITE_BACKEND)
char *
series_backend_key_for (ECalComponent *component)
{
  g_autofree char *rid = e_cal_component_get_recurid_as_string (component);
  return g_strdup_printf ("%s|%s", e_cal_component_get_uid (component), rid ? rid : "");
}
static ICalTimezone *
builtin_zone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  return i_cal_timezone_get_builtin_timezone (tzid);
}
/* e-cal-backend-file.c / e-cal-meta-backend.c, E_CAL_OBJ_MOD_THIS_AND_FUTURE. */
static gboolean
native_split (SeriesBackend *self, ECalComponent *snapshot)
{
  g_autofree char *master_key = g_strdup_printf ("%s|", e_cal_component_get_uid (snapshot));
  ECalComponent *master = g_hash_table_lookup (self->events, master_key);
  if (!master) return FALSE;
  ICalComponent *icomp = i_cal_component_clone (e_cal_component_get_icalcomponent (snapshot));
  ICalTime *rid = i_cal_component_get_recurrenceid (icomp);
  ICalTime *master_start = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (master));
  gboolean first = !i_cal_time_compare (rid, master_start);
  if (!first)
    {
      ICalProperty *property = i_cal_component_get_first_property (icomp, I_CAL_RECURRENCEID_PROPERTY);
      i_cal_component_remove_property (icomp, property); g_object_unref (property);
      ICalComponent *split = e_cal_util_split_at_instance_ex (icomp, rid, master_start, builtin_zone, NULL);
      g_assert_nonnull (split);
      i_cal_component_set_uid (split, "native-future@example.org");
      g_hash_table_replace (self->events, g_strdup ("native-future@example.org|"), e_cal_component_new_from_icalcomponent (split));
      e_cal_util_remove_instances_ex (e_cal_component_get_icalcomponent (master), rid, E_CAL_OBJ_MOD_THIS_AND_FUTURE, builtin_zone, NULL);
    }
  g_object_unref (icomp); g_object_unref (rid); g_object_unref (master_start);
  return !first;
}
/* The UID's stored records as this computer last read them (or wrote them). */
static void
remember_uid (SeriesBackend *self, const char *uid)
{
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, self->seen);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (g_str_has_prefix (key, uid) && ((const char *) key)[strlen (uid)] == '|') g_hash_table_iter_remove (&iter);
  g_hash_table_iter_init (&iter, self->events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (!g_strcmp0 (e_cal_component_get_uid (value), uid))
      g_hash_table_insert (self->seen, g_strdup (key), e_cal_component_get_as_string (value));
}
static gboolean
changed_since_read (SeriesBackend *self, const char *uid)
{
  guint stored = 0, read = 0;
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, self->events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (!g_strcmp0 (e_cal_component_get_uid (value), uid))
      {
        g_autofree char *text = e_cal_component_get_as_string (value);
        stored++;
        if (g_strcmp0 (text, g_hash_table_lookup (self->seen, key))) return TRUE;
      }
  g_hash_table_iter_init (&iter, self->seen);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (g_str_has_prefix (key, uid) && ((const char *) key)[strlen (uid)] == '|') read++;
  return stored != read;
}
static void run_write (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,
  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
/* Set while a guarded write hands over to run_write: its hook already ran. */
static gboolean hook_ran;
static void
before_write (SeriesBackend *self)
{
  if (!hook_ran && self->outside_edit && self->writes + 1 == self->edit_before_write)
    self->outside_edit (self->events);
  hook_ran = FALSE;
}
static void run_guarded (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,
  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
static void run_online (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,
  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
/* A write held at the native online check (native_gate). */
typedef struct
{
  gboolean guarded;
  GcalCalendarWriteKind kind;
  GcalCalendar *calendar;
  ESource *destination;
  ECalComponent *snapshot;
  GcalRecurrenceModType mod;
  GCancellable *cancel;
  GAsyncReadyCallback callback;
  gpointer data;
} GatedWrite;
/* Set while a gated write that passed the check hands over to its write. */
static gboolean gate_passed;
static void
on_gate (GObject *source, GAsyncResult *result, gpointer data)
{
  GatedWrite *write = data;
  g_autoptr (GError) error = NULL;
  if (!gcal_calendar_write_backend_await_reachable_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error))
    {
      g_autoptr (GTask) task = g_task_new (source, write->cancel, write->callback, write->data);
      g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
      g_task_return_error (task, g_steal_pointer (&error));
    }
  else
    {
      gate_passed = TRUE;
      (write->guarded ? run_guarded : run_online) (GCAL_CALENDAR_WRITE_BACKEND (source), write->kind, write->calendar, write->destination,
                                                   write->snapshot, write->mod, write->cancel, write->callback, write->data);
      gate_passed = FALSE;
    }
  g_clear_object (&write->calendar); g_clear_object (&write->destination); g_clear_object (&write->snapshot); g_clear_object (&write->cancel);
  g_free (write);
}
/* Whether the write was held at the native check (native_gate). */
static gboolean
gated (SeriesBackend *self, gboolean guarded, GcalCalendarWriteKind kind, GcalCalendar *calendar, ESource *destination,
       ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (!self->native_gate || gate_passed)
    return FALSE;
  GatedWrite *write = g_new0 (GatedWrite, 1);
  write->guarded = guarded; write->kind = kind; write->calendar = g_object_ref (calendar);
  write->destination = destination ? g_object_ref (destination) : NULL; write->snapshot = g_object_ref (snapshot);
  write->mod = mod; write->cancel = cancel ? g_object_ref (cancel) : NULL; write->callback = callback; write->data = data;
  gcal_calendar_write_backend_await_reachable_async (GCAL_CALENDAR_WRITE_BACKEND (self), calendar, NULL, cancel, on_gate, write);
  return TRUE;
}
static void run_guarded (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,
  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
  SeriesBackend *self = (SeriesBackend *) backend;
  if (gated (self, TRUE, kind, calendar, destination, snapshot, mod, cancel, callback, data)) return;
  self->guarded++;
  if (self->guard_unsupported || (self->offline && !self->guard_local))
    {
      g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
      g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
      if (!self->guard_unsupported) g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE, "Fixture offline");
      else g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "Fixture cannot guard");
      return;
    }
  before_write (self);
  if (!self->guard_local && changed_since_read (self, e_cal_component_get_uid (snapshot)))
    {
      g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
      g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
      GcalCalendarWriteResult *receipt = g_new0 (GcalCalendarWriteResult, 1);
      self->refused++;
      receipt->outcome = GCAL_CALENDAR_WRITE_UNKNOWN;
      receipt->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
      receipt->source_event_uid = g_strdup (e_cal_component_get_uid (snapshot));
      receipt->diagnostic = g_error_new_literal (E_CLIENT_ERROR, E_CLIENT_ERROR_OUT_OF_SYNC, "Fixture changed since read");
      g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_calendar_write_result_free);
      return;
    }
  hook_ran = TRUE;
  run_write (backend, kind, calendar, destination, snapshot, mod, cancel, callback, data);
}
static void run_write (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,
  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
  SeriesBackend *self = (SeriesBackend *) backend;
  g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
  before_write (self);
  self->writes++;
  self->last_kind = kind; self->last_mod = mod;
  g_free (self->last_destination);
  self->last_destination = kind == GCAL_CALENDAR_WRITE_MOVE && destination ? g_strdup (e_source_get_uid (destination)) : NULL;
  gboolean lost = self->fail_at == self->writes;
  g_autofree char *key = series_backend_key_for (snapshot);
  g_autofree char *rid = e_cal_component_get_recurid_as_string (snapshot);
  if (kind == GCAL_CALENDAR_WRITE_CREATE && rid && *rid)
    g_assert_not_reached (); /* Native EDS requires MODIFY THIS for a new override. */
  gboolean natively_split = (!lost || self->apply_lost) && self->native_future_split && kind == GCAL_CALENDAR_WRITE_UPDATE &&
    mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && rid && *rid && native_split (self, snapshot);
  if (!natively_split && (!lost || self->apply_lost)) {
    if (kind == GCAL_CALENDAR_WRITE_REMOVE) {
      if (mod == GCAL_RECURRENCE_MOD_ALL) {
        GHashTableIter iter; gpointer value;
        g_hash_table_iter_init (&iter, self->events);
        while (g_hash_table_iter_next (&iter, NULL, &value))
          if (!g_strcmp0 (e_cal_component_get_uid (value), e_cal_component_get_uid (snapshot))) g_hash_table_iter_remove (&iter);
      } else g_hash_table_remove (self->events, key);
    } else g_hash_table_replace (self->events, g_strdup (key), e_cal_component_clone (snapshot));
  }
  if (self->native_revisions && (!lost || self->apply_lost))
    {
      g_autofree char *master_key = g_strdup_printf ("%s|", e_cal_component_get_uid (snapshot));
      ECalComponent *master = g_hash_table_lookup (self->events, master_key);
      if (master)
        {
          ICalTime *modified = i_cal_time_new_from_string ("20261121T090000Z");
          e_cal_component_set_sequence (master, MAX (e_cal_component_get_sequence (master), 0) + 1);
          e_cal_component_set_last_modified (master, modified);
          g_object_unref (modified);
        }
    }
  if (!lost || self->apply_lost)
    remember_uid (self, e_cal_component_get_uid (snapshot));
  if (self->outside_edit && self->writes == self->edit_after_write)
    self->outside_edit (self->events);
  if (self->offline_after_write && self->writes == self->offline_after_write)
    self->offline = TRUE;
  GcalCalendarWriteResult *receipt = g_new0 (GcalCalendarWriteResult, 1);
  receipt->outcome = lost ? GCAL_CALENDAR_WRITE_UNKNOWN : GCAL_CALENDAR_WRITE_CONFIRMED;
  receipt->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
  receipt->source_event_uid = g_strdup (e_cal_component_get_uid (snapshot));
  if (natively_split && self->rezone_left_domain)
    {
      receipt->future_event_uid = self->future_uid_known ? g_strdup ("native-future@example.org") : NULL;
      receipt->future_zone_pending = g_error_new_literal (self->rezone_left_domain, self->rezone_left_code, "Fixture new series still in UTC");
    }
  g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_calendar_write_result_free);
}
static void run_online (GcalCalendarWriteBackend *backend, GcalCalendarWriteKind kind, GcalCalendar *calendar,
  ESource *destination, ECalComponent *snapshot, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
  SeriesBackend *self = (SeriesBackend *) backend;
  if (gated (self, FALSE, kind, calendar, destination, snapshot, mod, cancel, callback, data)) return;
  self->online_only++;
  if (self->offline && !self->guard_local)
    {
      g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
      g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE, "Fixture offline");
      return;
    }
  run_write (backend, kind, calendar, destination, snapshot, mod, cancel, callback, data);
}
static void rezone_future (GcalCalendarWriteBackend *backend, GcalCalendar *calendar, const char *future_uid, ECalComponent *edit,
  const char *expected, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
  SeriesBackend *self = (SeriesBackend *) backend;
  g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_run_async);
  self->rezones++;
  GcalCalendarWriteResult *receipt = g_new0 (GcalCalendarWriteResult, 1);
  receipt->outcome = GCAL_CALENDAR_WRITE_CONFIRMED;
  receipt->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
  receipt->source_event_uid = g_strdup (e_cal_component_get_uid (edit));
  /* Not found, or several found: no UID to report. */
  gboolean found = !(self->rezone_left_domain == G_IO_ERROR &&
                     (self->rezone_left_code == G_IO_ERROR_NOT_FOUND || self->rezone_left_code == G_IO_ERROR_EXISTS));
  /* As the native backend (#29 R1): without the new series' UID, a series
   * found by search is never taken for it, nor written. */
  receipt->future_event_uid = found && future_uid ? g_strdup (future_uid) : NULL;
  if (self->rezone_left_domain)
    receipt->future_zone_pending = g_error_new_literal (self->rezone_left_domain, self->rezone_left_code, "Fixture new series still in UTC");
  else if (!future_uid)
    receipt->future_zone_pending = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_EXISTS, "Fixture series found but not identified");
  g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_calendar_write_result_free);
}
static void free_list (gpointer data) { g_slist_free_full (data, g_object_unref); }
static void lookup_series (GcalCalendarWriteBackend *backend, GcalCalendar *calendar, const char *uid,
  GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
  SeriesBackend *self = (SeriesBackend *) backend;
  g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_lookup_series_async);
  GSList *list = NULL; GHashTableIter iter; gpointer value;
  if (self->fail_lookups_from && self->writes >= self->fail_lookups_from)
    { g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED, "Fixture read failed"); return; }
  g_hash_table_iter_init (&iter, self->events);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    if (!g_strcmp0 (e_cal_component_get_uid (value), uid)) list = g_slist_prepend (list, e_cal_component_clone (value));
  remember_uid (self, uid);
  if (self->outside_edit && self->lookups + 1 == self->edit_after_lookup)
    self->outside_edit (self->events);
  if (++self->lookups == self->change_after_lookup)
    {
      g_autofree char *master_key = g_strdup_printf ("%s|", uid);
      ECalComponent *master = g_hash_table_lookup (self->events, master_key);
      if (master) i_cal_component_set_summary (e_cal_component_get_icalcomponent (master), "Changed elsewhere");
    }
  /* As the native lookup (gcal-calendar-write.c): a miss is never EDS's raw
   * OBJECT_NOT_FOUND, which a server calendar also gives for a failed read
   * (#29 R8). */
  if (list) g_task_return_pointer (task, list, free_list);
  else g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Fixture UID absent");
}
static void lookup (GcalCalendarWriteBackend *backend, GcalCalendar *calendar, const char *uid, const char *rid,
  GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
  SeriesBackend *self = (SeriesBackend *) backend;
  g_autoptr (GTask) task = g_task_new (backend, cancel, callback, data);
  g_task_set_source_tag (task, gcal_calendar_write_backend_lookup_async);
  g_autofree char *key = g_strdup_printf ("%s|%s", uid, rid ? rid : "");
  ECalComponent *component = g_hash_table_lookup (self->events, key);
  g_autofree char *master_key = g_strdup_printf ("%s|", uid);
  ECalComponent *master = rid && *rid && !component ? g_hash_table_lookup (self->events, master_key) : NULL;
  if (component) g_task_return_pointer (task, i_cal_component_clone (e_cal_component_get_icalcomponent (component)), g_object_unref);
  else if (master && e_cal_component_has_recurrences (master))
    {
      /* Like the real backend, project a generated UTC occurrence from its master. */
      ICalComponent *projected = i_cal_component_clone (e_cal_component_get_icalcomponent (master));
      ICalTime *start = i_cal_component_get_dtstart (projected), *end = i_cal_component_get_dtend (projected);
      ICalDuration *length = i_cal_time_subtract (end, start);
      ICalTime *requested = i_cal_time_new_from_string (rid), *until = i_cal_time_add (requested, length);
      i_cal_component_set_recurrenceid (projected, requested); i_cal_component_set_dtstart (projected, requested);
      i_cal_component_set_dtend (projected, until);
      g_object_unref (start); g_object_unref (end); g_object_unref (length); g_object_unref (requested); g_object_unref (until);
      g_task_return_pointer (task, projected, g_object_unref);
    }
  else g_task_return_new_error (task, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Fixture component absent");
}
static void finalize (GObject *object) { g_hash_table_unref (((SeriesBackend *) object)->events); g_hash_table_unref (((SeriesBackend *) object)->seen); g_free (((SeriesBackend *) object)->last_destination); G_OBJECT_CLASS (series_backend_parent_class)->finalize (object); }
static gboolean
can_send_now (GcalCalendarWriteBackend *backend, GcalCalendar *calendar, GError **error)
{
  SeriesBackend *self = (SeriesBackend *) backend;
  self->send_checks++;
  if (self->offline && !self->guard_local)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE, "Fixture offline");
      return FALSE;
    }
  if (self->offline_after_send_check && self->send_checks == self->offline_after_send_check)
    self->offline = TRUE;
  return TRUE;
}
static void series_backend_class_init (SeriesBackendClass *klass) { klass->can_send_now = can_send_now; klass->run_async = run_write; klass->run_guarded_async = run_guarded; klass->run_online_async = run_online; klass->rezone_future_async = rezone_future; klass->lookup_series_async = lookup_series; klass->lookup_async = lookup; G_OBJECT_CLASS (klass)->finalize = finalize; }
static void series_backend_init (SeriesBackend *self) { self->events = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref); self->seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free); }

SeriesBackend *
series_backend_new (void)
{
  return g_object_new (series_backend_get_type (), NULL);
}

void
series_backend_put (SeriesBackend *self, ECalComponent *component)
{
  g_hash_table_replace (self->events, series_backend_key_for (component), e_cal_component_clone (component));
}

ICalComponent *
series_backend_meta_split (ICalComponent *master, ICalComponent *sent, ICalComponent **future)
{
  /* Over D-Bus the component travels as text: a RECURRENCE-ID with a TZID
   * then reads back as a floating time. */
  g_autofree char *text = i_cal_component_as_ical_string (sent);
  ICalComponent *icomp = i_cal_component_new_from_string (text);
  ECalComponent *past = e_cal_component_new_from_icalcomponent (i_cal_component_clone (master));
  ICalTime *rid = i_cal_component_get_recurrenceid (icomp);
  ICalComponent *result = NULL;
  *future = NULL;
  if (!e_cal_util_is_first_instance (past, rid, builtin_zone, NULL))
    {
      ICalProperty *property = i_cal_component_get_first_property (icomp, I_CAL_RECURRENCEID_PROPERTY);
      i_cal_component_remove_property (icomp, property); g_object_unref (property);
      ICalTime *master_start = i_cal_component_get_dtstart (e_cal_component_get_icalcomponent (past));
      *future = e_cal_util_split_at_instance_ex (icomp, rid, master_start, builtin_zone, NULL);
      if (*future)
        {
          e_cal_util_remove_instances_ex (e_cal_component_get_icalcomponent (past), rid, E_CAL_OBJ_MOD_THIS_AND_FUTURE, builtin_zone, NULL);
          result = i_cal_component_clone (e_cal_component_get_icalcomponent (past));
        }
      g_object_unref (master_start);
    }
  g_object_unref (rid); g_object_unref (icomp); g_object_unref (past);
  return result;
}

static gboolean
add_meeting (ICalComponent *component, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  ICalTime *utc = i_cal_time_convert_to_zone (start, i_cal_timezone_get_utc_timezone ());
  g_ptr_array_add (data, i_cal_time_as_ical_string (utc));
  g_object_unref (utc);
  return TRUE;
}

static gint
compare_text (gconstpointer a, gconstpointer b)
{
  return g_strcmp0 (*(const char **) a, *(const char **) b);
}

char *
series_backend_meetings (ICalComponent *component)
{
  g_autoptr (GPtrArray) starts = g_ptr_array_new_with_free_func (g_free);
  ICalTime *from = i_cal_time_new_from_string ("20260101T000000Z"), *to = i_cal_time_new_from_string ("20280101T000000Z");
  e_cal_recur_generate_instances_sync (component, from, to, add_meeting, starts, builtin_zone, NULL,
    i_cal_timezone_get_utc_timezone (), NULL, NULL);
  g_object_unref (from); g_object_unref (to);
  g_ptr_array_sort (starts, compare_text);
  g_ptr_array_add (starts, NULL);
  return g_strjoinv (" ", (char **) starts->pdata);
}
