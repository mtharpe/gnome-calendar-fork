/* SPDX-License-Identifier: GPL-3.0-or-later */
#define G_LOG_DOMAIN "GcalEventSave"

#include "gcal-event-save.h"
#include "gcal-application-lifetime.h"
#include "gcal-conference-series-split.h"
#include "gcal-event-organizer.h"
#include "gcal-utils.h"

#include <glib/gi18n.h>
#include <libecal/libecal.h>
#include <libical/ical.h>

/* The one save path shared by the event editor and the views. It decides the
 * recurring scope against the stored series, settles SEQUENCE once, and writes
 * through the conference manager (or the calendar write backend without one). */
struct _GcalEventSave
{
  GObject parent_instance;
  GcalManager *manager;
  GcalConferenceManager *conference_manager;
  GcalEvent *original, *edited;
  GcalCalendar *target;
  GcalConferenceChoice *choice;
  GcalRecurrenceModType mod;
  /* A drag in the views: its refusal says the event was not moved (#23). */
  gboolean moving;
  GApplication *application;
  /* After a native split from a later meeting: the past series' UID and when
   * its last meeting ends. Its fixed-time reminders dated later move to the
   * future series once the split is saved. */
  char *past_uid;
  gint64 past_cutoff;
  GHashTable *moved_alarms;
  /* The save's result, held while those reminders are removed. */
  GcalConferenceOperation *saved_operation;
  gboolean saved_committed;
  GSList *past_updates;
  /* A plain save's confirmed split left its new series in UTC (#47). */
  gboolean future_left_in_utc;
};

/* A past record read after the split, and the same record without its moved
 * fixed-time reminders. */
typedef struct
{
  char *rid, *read;
  ECalComponent *record;
} PastUpdate;

static void
past_update_free (PastUpdate *update)
{
  g_free (update->rid); g_free (update->read);
  g_clear_object (&update->record);
  g_free (update);
}
G_DEFINE_FINAL_TYPE (GcalEventSave, gcal_event_save, G_TYPE_OBJECT)
G_DEFINE_QUARK (gcal-event-save-error-quark, gcal_event_save_error)

typedef struct
{
  GcalConferenceOperation *operation;
  gboolean committed;
} SaveResult;

static void
save_result_free (SaveResult *result)
{
  g_clear_object (&result->operation);
  g_free (result);
}

static void
release_application (GcalEventSave *self)
{
  if (!self->application) return;
  gcal_application_operation_release (self->application);
  g_clear_object (&self->application);
}

static void
finalize (GObject *object)
{
  GcalEventSave *self = GCAL_EVENT_SAVE (object);
  g_clear_object (&self->manager);
  g_clear_object (&self->conference_manager);
  g_clear_object (&self->original);
  g_clear_object (&self->edited);
  g_clear_object (&self->target);
  g_clear_pointer (&self->choice, gcal_conference_choice_free);
  g_clear_pointer (&self->past_uid, g_free);
  g_clear_pointer (&self->moved_alarms, g_hash_table_unref);
  g_clear_object (&self->saved_operation);
  g_slist_free_full (self->past_updates, (GDestroyNotify) past_update_free);
  release_application (self);
  G_OBJECT_CLASS (gcal_event_save_parent_class)->finalize (object);
}

static void
gcal_event_save_class_init (GcalEventSaveClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}

static void
gcal_event_save_init (GcalEventSave *self)
{
}

static void
return_error (GTask *task, GError *error)
{
  release_application (g_task_get_source_object (task));
  g_task_return_error (task, error);
}

static void
return_result (GTask *task, GcalConferenceOperation *operation, gboolean committed)
{
  SaveResult *result = g_new0 (SaveResult, 1);
  result->operation = operation;
  result->committed = committed;
  release_application (g_task_get_source_object (task));
  g_task_return_pointer (task, result, (GDestroyNotify) save_result_free);
}

static gboolean
return_if_cancelled (GTask *task)
{
  GError *error = NULL;
  if (!g_cancellable_set_error_if_cancelled (g_task_get_cancellable (task), &error)) return FALSE;
  return_error (task, error);
  return TRUE;
}

/*
 * Interim whole-series edit (All Future Events from the first meeting): the
 * edit of one occurrence is applied to the stored master. The in-place
 * rewrite of the master and its stored exceptions replaces this later.
 */
static gint
calendar_day_difference (GDateTime *before, GDateTime *after)
{
  GDate a, b;
  g_date_clear (&a, 1); g_date_clear (&b, 1);
  g_date_set_dmy (&a, g_date_time_get_day_of_month (before), g_date_time_get_month (before), g_date_time_get_year (before));
  g_date_set_dmy (&b, g_date_time_get_day_of_month (after), g_date_time_get_month (after), g_date_time_get_year (after));
  return (gint) g_date_get_julian (&b) - (gint) g_date_get_julian (&a);
}

static GDateTime *
calendar_date_with_time (GDateTime *date, GDateTime *time, gboolean all_day)
{
  GDateTime *result = g_date_time_new (g_date_time_get_timezone (time),
    g_date_time_get_year (date), g_date_time_get_month (date), g_date_time_get_day_of_month (date),
    all_day ? 0 : g_date_time_get_hour (time), all_day ? 0 : g_date_time_get_minute (time),
    all_day ? 0 : g_date_time_get_second (time));
  if (result && !all_day &&
      (g_date_time_get_hour (result) != g_date_time_get_hour (time) ||
       g_date_time_get_minute (result) != g_date_time_get_minute (time) ||
       g_date_time_get_second (result) != g_date_time_get_second (time)))
    g_clear_pointer (&result, g_date_time_unref);
  return result;
}

static gboolean
apply_event_properties_to_template_event (GcalEvent *template_event,
                                          GcalEvent *before,
                                          GcalEvent *event)
{
  g_autoptr (GDateTime) start_date = NULL;
  g_autoptr (GDateTime) end_date = NULL;
  g_autoptr (GPtrArray) alarms = gcal_event_dup_alarms (event);
  GDateTime *template_start_date;
  GDateTime *event_start_date;
  GDateTime *event_end_date;
  gboolean is_all_day;

  is_all_day = gcal_event_get_all_day (event);

  template_start_date = gcal_event_get_date_start (template_event);
  event_start_date = gcal_event_get_date_start (event);
  event_end_date = gcal_event_get_date_end (event);

  if (!template_start_date || !event_start_date || !event_end_date) return FALSE;

  GDateTime *original_start = gcal_event_get_date_start (before);
  if (!original_start) return FALSE;
  /* Civil dates, rather than elapsed 24-hour periods, describe the user's day
   * change even when the edited occurrence crosses a DST transition. */
  gint shift = calendar_day_difference (original_start, event_start_date);
  gint end_offset = calendar_day_difference (event_start_date, event_end_date);
  g_autoptr (GDateTime) shifted_day = g_date_time_add_days (template_start_date, shift);
  g_autoptr (GDateTime) end_day = shifted_day ? g_date_time_add_days (shifted_day, end_offset) : NULL;
  if (!shifted_day || !end_day) return FALSE;
  start_date = calendar_date_with_time (shifted_day, event_start_date, is_all_day);
  end_date = calendar_date_with_time (end_day, event_end_date, is_all_day);
  if (!start_date || !end_date || g_date_time_compare (end_date, start_date) <= 0) return FALSE;

  gcal_event_set_summary (template_event, gcal_event_get_summary (event));
  gcal_event_set_location (template_event, gcal_event_get_location (event));
  gcal_event_set_description (template_event, gcal_event_get_description (event));
  gcal_event_set_all_day (template_event, gcal_event_get_all_day (event));
  gcal_event_set_date_start (template_event, start_date);
  gcal_event_set_date_end (template_event, end_date);

  gcal_event_remove_all_alarms (template_event);
  for (guint i = 0; i < alarms->len; i++)
    {
      ECalComponentAlarm *alarm = g_ptr_array_index (alarms, i);

      if (alarm)
        gcal_event_add_alarm (template_event, alarm);
    }
  return TRUE;
}

static const ICalPropertyKind recurrence_properties[] = {
  I_CAL_RRULE_PROPERTY, I_CAL_EXRULE_PROPERTY, I_CAL_RDATE_PROPERTY, I_CAL_EXDATE_PROPERTY
};

static char *
raw_recurrence (GcalEvent *event)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
  GString *text = g_string_new (NULL);
  for (guint i = 0; i < G_N_ELEMENTS (recurrence_properties); i++)
    for (ICalProperty *p = i_cal_component_get_first_property (ical, recurrence_properties[i]); p;
         g_object_unref (p), p = i_cal_component_get_next_property (ical, recurrence_properties[i]))
      {
        g_autofree char *line = i_cal_property_as_ical_string (p);
        g_string_append (text, line);
      }
  return g_string_free (text, FALSE);
}

static void
apply_raw_recurrence_changes (GcalEvent *master, GcalEvent *before, GcalEvent *edited)
{
  g_autofree char *old_rules = raw_recurrence (before);
  g_autofree char *new_rules = raw_recurrence (edited);
  /* An occurrence can omit the master's exceptions. Unedited recurrence must
   * leave the loaded master intact, including rules the editor cannot model. */
  if (g_str_equal (old_rules, new_rules)) return;
  ICalComponent *target = e_cal_component_get_icalcomponent (gcal_event_get_component (master));
  ICalComponent *source = e_cal_component_get_icalcomponent (gcal_event_get_component (edited));
  for (guint i = 0; i < G_N_ELEMENTS (recurrence_properties); i++)
    {
      ICalProperty *p;
      while ((p = i_cal_component_get_first_property (target, recurrence_properties[i])))
        { i_cal_component_remove_property (target, p); g_object_unref (p); }
      for (p = i_cal_component_get_first_property (source, recurrence_properties[i]); p;
           g_object_unref (p), p = i_cal_component_get_next_property (source, recurrence_properties[i]))
        i_cal_component_take_property (target, i_cal_property_clone (p));
    }
}

static gboolean
shift_series_weekdays (GcalEvent *master, GcalEvent *original_master, GcalEvent *before, GcalEvent *edited, GError **error)
{
  gint shift = calendar_day_difference (gcal_event_get_date_start (before), gcal_event_get_date_start (edited));
  if (!shift) return TRUE;
  g_autofree char *before_rules = raw_recurrence (before), *edited_rules = raw_recurrence (edited);
  gboolean unchanged_rules = g_str_equal (before_rules, edited_rules);
  icalcomponent *ical = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (master))));
  icalcomponent *original = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (original_master))));
  const icalproperty_kind exceptions[] = { ICAL_RDATE_PROPERTY, ICAL_EXDATE_PROPERTY, ICAL_EXRULE_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (exceptions); i++)
    if (icalcomponent_count_properties (ical, exceptions[i]) || icalcomponent_count_properties (original, exceptions[i]))
      goto unsupported;
  for (icalproperty *p = icalcomponent_get_first_property (ical, ICAL_RRULE_PROPERTY); p;
       p = icalcomponent_get_next_property (ical, ICAL_RRULE_PROPERTY))
    {
      struct icalrecurrencetype rule = icalproperty_get_rrule (p);
      const char *text = icalproperty_get_value_as_string (p);
      if (strstr (text, "BYMONTH") || strstr (text, "BYYEARDAY") || strstr (text, "BYWEEKNO") ||
          strstr (text, "BYSETPOS") || strstr (text, "BYHOUR") || strstr (text, "BYMINUTE") || strstr (text, "BYSECOND"))
        goto unsupported;
      if (rule.freq == ICAL_MONTHLY_RECURRENCE || rule.freq == ICAL_YEARLY_RECURRENCE) goto unsupported;
      if (rule.freq != ICAL_WEEKLY_RECURRENCE)
        {
          if (rule.by_day[0] != ICAL_RECURRENCE_ARRAY_MAX) goto unsupported;
          continue;
        }
      /* Rotate week boundaries too: with INTERVAL > 1, moving BYDAY alone can
       * put a weekday into the wrong alternating week. RFC5545 defaults to MO. */
      gint week_start = rule.week_start == ICAL_NO_WEEKDAY ? ICAL_MONDAY_WEEKDAY : rule.week_start;
      rule.week_start = (week_start - 1 + (shift % 7) + 7) % 7 + 1;
      for (guint i = 0; i < ICAL_BY_DAY_SIZE && rule.by_day[i] != ICAL_RECURRENCE_ARRAY_MAX; i++)
        {
          if (icalrecurrencetype_day_position (rule.by_day[i])) goto unsupported;
          gint day = icalrecurrencetype_day_day_of_week (rule.by_day[i]);
          rule.by_day[i] = (day - 1 + (shift % 7) + 7) % 7 + 1;
        }
      /* COUNT keeps its occurrence count. UNTIL stays the user's inclusive
       * End By cutoff; moving DTSTART may change how many dates fit before it. */
      if (unchanged_rules) icalproperty_set_rrule (p, rule);
    }
  return TRUE;
unsupported:
  g_set_error_literal (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES,
    _("This series has recurrence constraints or exceptions that cannot be shifted safely. Edit one occurrence or review the series rule before changing its day. Your changes are still here."));
  return FALSE;
}


static ICalComponent *
series_dup_master (GSList *components)
{
  for (GSList *item = components; item; item = item->next)
    if (!e_cal_component_is_instance (item->data))
      return i_cal_component_clone (e_cal_component_get_icalcomponent (item->data));
  return NULL;
}

static gboolean
invitees_changed (GcalEvent *before, GcalEvent *edited)
{
  return !gcal_event_invitees_equal (before, edited);
}

/* Turns the occurrence edit into an edit of the stored master. Takes ownership
 * of @ical. On success, the save becomes a MOD_ALL save of the master. */
static gboolean
apply_to_series (GcalEventSave *self, ICalComponent *ical, GError **error)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (ical);
  g_autoptr (GcalEvent) original = gcal_event_new (gcal_event_get_calendar (self->original), component, NULL);
  g_autoptr (GcalEvent) edited = original ? gcal_event_new_from_event (original) : NULL;
  if (!original || !edited || !apply_event_properties_to_template_event (edited, self->original, self->edited))
    {
      g_set_error_literal (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES,
        _("The recurring series could not be updated with these times. Your changes are still here."));
      return FALSE;
    }
  apply_raw_recurrence_changes (edited, self->original, self->edited);
  if (!shift_series_weekdays (edited, original, self->original, self->edited, error)) return FALSE;
  if (invitees_changed (self->original, self->edited))
    {
      GcalEventOrganizer *organizer = gcal_event_get_organizer (self->edited);
      g_autoptr (GError) local_error = NULL;
      if (!organizer || !gcal_event_apply_invitee_changes (edited, self->original, self->edited,
            gcal_event_organizer_get_uri (organizer), &local_error))
        {
          /* gcal-event.c's reason is one whole sentence, also shown beside
           * the guest list; here it ends as every refusal does (#77). */
          if (local_error)
            /* Translators: %s is a whole sentence saying why the guests could not be changed. */
            g_set_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES, _("%s Your changes are still here."), local_error->message);
          else
            g_set_error_literal (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES,
              _("The organizer identity could not be verified. Your changes are still here."));
          return FALSE;
        }
    }
  /* Raw recurrence copying bypasses the simplified recurrence setter. Rebuild
   * the event so its recurrence cache agrees with the exact component. */
  g_autoptr (GcalEvent) refreshed = gcal_event_new (gcal_event_get_calendar (edited), gcal_event_get_component (edited), NULL);
  if (!refreshed)
    {
      g_set_error_literal (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES,
        _("The recurring series could not be updated. Your changes are still here."));
      return FALSE;
    }
  g_set_object (&self->original, original);
  g_set_object (&self->edited, refreshed);
  self->mod = GCAL_RECURRENCE_MOD_ALL;
  return TRUE;
}

/*
 * Writing
 */

static void
finish_saved (GTask *task)
{
  GcalEventSave *self = g_task_get_source_object (task);
  return_result (task, g_steal_pointer (&self->saved_operation), self->saved_committed);
}

static void update_next_past_record (GTask *task);

static void
on_past_record_updated (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  /* #25: refused because the calendar is offline. Nothing was written, and
   * the next records would only ask EDS to connect again: stop here. */
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE))
    {
      GcalEventSave *self = g_task_get_source_object (task);
      g_message ("The calendar went offline after the split; fixed-time reminders stay on the past series too");
      g_slist_free_full (g_steal_pointer (&self->past_updates), (GDestroyNotify) past_update_free);
      finish_saved (task);
      return;
    }
  /* The split itself is saved, so the save still succeeds: at worst this
   * reminder fires from both series, never from neither. */
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED)
    g_message ("A fixed-time reminder stays on the past series too: %s", error ? error->message : "unknown outcome");
  update_next_past_record (g_steal_pointer (&task));
}

static void
on_past_record_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  GcalEventSave *self = g_task_get_source_object (task);
  PastUpdate *update = self->past_updates->data;
  self->past_updates = g_slist_delete_link (self->past_updates, self->past_updates);
  g_autoptr (GError) error = NULL;
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  gboolean unchanged = FALSE;
  for (GSList *item = components; item; item = item->next)
    {
      g_autofree char *rid = e_cal_component_get_recurid_as_string (item->data);
      if (g_strcmp0 (rid ? rid : "", update->rid)) continue;
      g_autofree char *now = e_cal_component_get_as_string (item->data);
      unchanged = !g_strcmp0 (now, update->read);
    }
  g_slist_free_full (components, g_object_unref);
  /* The calendar has no conditional write. Re-read just before writing, and
   * never replace a record that changed since it was read: keep the reminder
   * there too instead of losing the other change. */
  if (!unchanged)
    {
      g_message ("The past series changed elsewhere; a fixed-time reminder stays on it too");
      past_update_free (update);
      update_next_past_record (task);
      return;
    }
  ECalComponent *record = update->record;
  /* #22, #25: online only. EDS would keep this write while offline and replay
   * it later over whatever changed on the past series meanwhile. */
  gcal_calendar_write_backend_run_online_async (gcal_manager_get_write_backend (self->manager), GCAL_CALENDAR_WRITE_UPDATE,
    self->target, NULL, record, e_cal_component_is_instance (record) ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL,
    NULL, on_past_record_updated, task);
  past_update_free (update);
}

static void
update_next_past_record (GTask *task)
{
  GcalEventSave *self = g_task_get_source_object (task);
  if (!self->past_updates) { finish_saved (task); g_object_unref (task); return; }
  gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (self->manager), self->target,
    self->past_uid, NULL, on_past_record_checked, task);
}

static void
on_past_series_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  GcalEventSave *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (!components)
    g_message ("The past series could not be read to move its fixed-time reminders: %s", error ? error->message : "empty");
  /* Read after the split, so the truncation EDS made is kept. */
  for (GSList *item = components; item; item = item->next)
    {
      g_autofree char *read = e_cal_component_get_as_string (item->data);
      if (!gcal_conference_series_split_strip_later_fixed_alarms (item->data, self->past_cutoff, self->moved_alarms)) continue;
      PastUpdate *update = g_new0 (PastUpdate, 1);
      g_autofree char *rid = e_cal_component_get_recurid_as_string (item->data);
      update->rid = g_strdup (rid ? rid : "");
      update->read = g_steal_pointer (&read);
      update->record = g_object_ref (item->data);
      self->past_updates = g_slist_prepend (self->past_updates, update);
    }
  g_slist_free_full (components, g_object_unref);
  update_next_past_record (task);
}

/* EDS's native split leaves every reminder on the past master. Only now that
 * the future series is saved with its copies, remove the later fixed-time
 * ones from the past: a crash in between can make one fire twice, never lose it. */
static void
saved (GTask *task, GcalConferenceOperation *operation, gboolean committed)
{
  GcalEventSave *self = g_task_get_source_object (task);
  self->saved_operation = operation;
  self->saved_committed = committed;
  if (!committed || !self->past_uid) { finish_saved (task); return; }
  gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (self->manager), self->target,
    self->past_uid, NULL, on_past_series_loaded, g_object_ref (task));
}

/* #20, #22: EDS keeps a change to a repeating event it cannot send at once
 * and replays it later over whatever changed meanwhile, so it is not sent
 * while the calendar cannot reach its server: nothing is saved, and the edit
 * stays for the user to save again. */
static GError *
not_sent (GcalEventSave *self, GError *error)
{
  if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE)) return error;
  g_error_free (error);
  const char *message;
  if (self->moving && self->mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
    message = _("This and future meetings were not moved: the calendar cannot reach its server right now. Try again once it is back online.");
  else if (self->moving && self->mod == GCAL_RECURRENCE_MOD_THIS_ONLY)
    message = _("This meeting was not moved: the calendar cannot reach its server right now. Try again once it is back online.");
  else if (self->moving)
    message = _("All meetings in this series were not moved: the calendar cannot reach its server right now. Try again once it is back online.");
  else if (self->mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
    message = _("This change to this and future meetings was not saved: the calendar cannot reach its server right now. Your changes are still here. Save again once it is back online.");
  else if (self->mod == GCAL_RECURRENCE_MOD_THIS_ONLY)
    message = _("This change to this meeting was not saved: the calendar cannot reach its server right now. Your changes are still here. Save again once it is back online.");
  else
    message = _("This change to all meetings in this series was not saved: the calendar cannot reach its server right now. Your changes are still here. Save again once it is back online.");
  return g_error_new_literal (GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE, message);
}

static void
on_conference_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GError *error = NULL;
  GcalConferenceOperation *operation = gcal_conference_manager_save_finish (GCAL_CONFERENCE_MANAGER (source), result, &error);
  if (!operation)
    {
      /* The check behind a confirmed refusal goes on beside it (#59). */
      gcal_conference_task_set_refusal (task, gcal_conference_result_get_refusal (result, error));
      return_error (task, not_sent (g_task_get_source_object (task), error));
    }
  else saved (task, operation, operation->calendar_committed);
}

static void
on_calendar_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GError *error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (error) { return_error (task, not_sent (g_task_get_source_object (task), error)); return; }
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED)
    {
      GError *diagnostic = receipt && receipt->diagnostic
        ? g_error_copy (receipt->diagnostic)
        : g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED, "The calendar write was not confirmed");
      return_error (task, not_sent (g_task_get_source_object (task), diagnostic));
      return;
    }
  /* Without the conference journal nothing can pause and retry it (#19):
   * the user is told instead (#47, gcal_event_save_left_future_in_utc). */
  if (receipt->future_zone_pending)
    {
      GcalEventSave *self = g_task_get_source_object (task);
      self->future_left_in_utc = TRUE;
      g_message ("The series was split, but its future meetings stay in UTC: %s", receipt->future_zone_pending->message);
    }
  saved (task, NULL, TRUE);
}

static void
dispatch (GTask *task)
{
  GcalEventSave *self = g_task_get_source_object (task);
  if (return_if_cancelled (task)) { g_object_unref (task); return; }
  /* Exactly once per save, after any change of what is being saved. */
  gcal_event_settle_sequence (self->edited, self->original);
  GCancellable *cancellable = g_task_get_cancellable (task);
  if (self->conference_manager)
    {
      gcal_conference_manager_save_async (self->conference_manager, self->original, self->edited, self->target,
        self->choice, self->mod, cancellable, on_conference_saved, task);
      return;
    }
  GcalCalendar *source = self->original ? gcal_event_get_calendar (self->original) : self->target;
  GcalCalendarWriteKind kind = !self->original ? GCAL_CALENDAR_WRITE_CREATE :
    source == self->target ? GCAL_CALENDAR_WRITE_UPDATE : GCAL_CALENDAR_WRITE_MOVE;
  g_autoptr (ECalComponent) snapshot = e_cal_component_clone (gcal_event_get_component (self->edited));
  /* A change to a server calendar's repeating event is never queued by EDS
   * (#20, #22). */
  (gcal_calendar_write_backend_needs_online (kind, self->original ? gcal_event_get_component (self->original) : NULL, snapshot)
     ? gcal_calendar_write_backend_run_online_async : gcal_calendar_write_backend_run_async) (gcal_manager_get_write_backend (self->manager), kind, source,
    kind == GCAL_CALENDAR_WRITE_MOVE ? gcal_calendar_get_source (self->target) : NULL,
    snapshot, self->mod, cancellable, on_calendar_saved, task);
}

static void
on_timed_until_written (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  /* Nothing of the edit is saved yet, and either stored rule shows the same
   * meetings: on any doubt, stop before the split rather than duplicate. */
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED)
    {
      return_error (task, error ? not_sent (g_task_get_source_object (task), g_steal_pointer (&error)) :
        g_error_new_literal (GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES, _("The repeating event could not be prepared for this change. Try again.")));
      g_object_unref (task);
      return;
    }
  dispatch (task);
}

/*
 * All Future Events: first meeting or later meeting
 */

/* EDS's own identity test: whether @occurrence's RECURRENCE-ID is the first
 * instance generated by the stored master. */
static gboolean
is_first_instance (GSList *components, ECalComponent *occurrence, ECalClient *client)
{
  ECalComponent *master = NULL;
  for (GSList *item = components; item; item = item->next)
    if (!e_cal_component_is_instance (item->data)) master = item->data;
  ECalComponentRange *range = e_cal_component_get_recurid (occurrence);
  ECalComponentDateTime *date = range ? e_cal_component_range_get_datetime (range) : NULL;
  ICalTime *value = date ? e_cal_component_datetime_get_value (date) : NULL;
  gboolean first = FALSE;
  if (master && value)
    {
      g_autoptr (ICalTime) rid = i_cal_time_clone (value);
      const char *tzid = e_cal_component_datetime_get_tzid (date);
      if (tzid && !i_cal_time_is_date (rid) && !i_cal_time_is_utc (rid))
        {
          ICalTimezone *zone = e_cal_client_tzlookup_cb (tzid, client, NULL, NULL);
          if (zone) i_cal_time_set_timezone (rid, zone);
        }
      first = e_cal_util_is_first_instance (master, rid, e_cal_client_tzlookup_cb, client);
    }
  g_clear_pointer (&range, e_cal_component_range_free);
  return first;
}

static ICalTimezone *
resolve_recurid_zone (ECalComponentDateTime *dt,
                      ICalTime              *val,
                      ECalClient            *client,
                      ICalTimezone          *default_zone)
{
  const char *tzid;
  ICalTimezone *zone = NULL;

  if (i_cal_time_is_utc (val))
    return i_cal_timezone_get_utc_timezone ();

  tzid = e_cal_component_datetime_get_tzid (dt);
  if (tzid && *tzid)
    {
      if (g_strcmp0 (tzid, "UTC") == 0)
        return i_cal_timezone_get_utc_timezone ();
      zone = i_cal_timezone_get_builtin_timezone (tzid);
      if (!zone)
        zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
      if (!zone && client)
        zone = e_cal_client_tzlookup_cb (tzid, client, NULL, NULL);
    }
  if (!zone)
    zone = i_cal_time_get_timezone (val);
  return zone ?: default_zone;
}

static gboolean
same_recurrence_id (ECalComponent *a,
                    ECalComponent *b,
                    ECalClient    *client)
{
  ECalComponentRange *ra = e_cal_component_get_recurid (a);
  ECalComponentRange *rb = e_cal_component_get_recurid (b);
  ECalComponentDateTime *da = ra ? e_cal_component_range_get_datetime (ra) : NULL;
  ECalComponentDateTime *db = rb ? e_cal_component_range_get_datetime (rb) : NULL;
  ICalTime *va = da ? e_cal_component_datetime_get_value (da) : NULL;
  ICalTime *vb = db ? e_cal_component_datetime_get_value (db) : NULL;
  gboolean same = FALSE;

  if (va && vb && !i_cal_time_is_null_time (va) && !i_cal_time_is_null_time (vb) &&
      !!i_cal_time_is_date (va) == !!i_cal_time_is_date (vb))
    {
      if (i_cal_time_is_date (va))
        {
          same = i_cal_time_compare_date_only (va, vb) == 0;
        }
      else
        {
          ICalTimezone *default_zone = client ? e_cal_client_get_default_timezone (client) : NULL;
          ICalTimezone *za;
          ICalTimezone *zb;

          if (!default_zone)
            default_zone = i_cal_timezone_get_utc_timezone ();
          za = resolve_recurid_zone (da, va, client, default_zone);
          zb = resolve_recurid_zone (db, vb, client, default_zone);
          same = i_cal_time_as_timet_with_zone (va, za) == i_cal_time_as_timet_with_zone (vb, zb);
        }
    }

  g_clear_pointer (&ra, e_cal_component_range_free);
  g_clear_pointer (&rb, e_cal_component_range_free);
  return same;
}

static void
on_series_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  GTask *task = data;
  GcalEventSave *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  /* Declared before the first goto: the exits below jump past their
   * initialization, and the autoptr cleanups run at every exit. */
  g_autofree char *probe = NULL;
  g_autoptr (GError) plan_error = NULL;
  g_autoptr (GcalConferenceSeriesSplit) plan = NULL;
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (return_if_cancelled (task)) goto out_unref;
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) &&
      gcal_calendar_write_backend_absence_is_authoritative (gcal_event_get_calendar (self->original)))
    {
      return_error (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT,
        "The repeating event was deleted elsewhere"));
      goto out_unref;
    }
  ECalClient *client = gcal_calendar_get_client (gcal_event_get_calendar (self->original));
  if (!components || !client)
    {
      /* Undecidable here; the manager plans and validates again. */
      g_debug ("Series lookup unavailable: %s", error ? error->message : "no client");
      dispatch (task);
      goto out;
    }
  /* "First meeting" is the recurrence identity of the chosen occurrence, never
   * its displayed start: the split planner, with no earlier meeting left,
   * reports the whole series. It also validates the opened occurrence against
   * the stored series, projected with the client's zones like the calendar's
   * own generated instances. The probe plans an unchanged occurrence, so the
   * answer depends only on identity, never on whether this edit is plannable. */
  probe = g_uuid_string_random ();
  plan = gcal_conference_series_split_new (components,
    gcal_event_get_component (self->original), gcal_event_get_component (self->original), probe,
    e_cal_client_tzlookup_cb, client, e_cal_client_get_default_timezone (client), &plan_error);
  if (g_error_matches (plan_error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT))
    {
      return_error (task, g_steal_pointer (&plan_error));
      goto out_unref;
    }
  /* Only a series with a room needs the whole-series conversion: there the
   * manager would otherwise split it. Without a room, EDS's native All Future
   * Events saves every rule shape, from the first meeting too. */
  if (!self->conference_manager ||
      !gcal_conference_manager_splits_future (self->conference_manager, self->original, self->choice, NULL))
    {
      /* From a later meeting EDS splits natively: the new series is the saved
       * occurrence with its reminders, while the master keeps its own. A
       * fixed-time reminder fires once per calendar object: one dated after
       * the last past meeting ends moves to the future series, the past keeps
       * the earlier ones. Without a cut-off (a series the planner cannot
       * model, or a move to another calendar) the past keeps them all. From
       * the first meeting EDS saves in place: keep them. */
      ECalComponent *stored_master = NULL;
      for (GSList *item = components; item; item = item->next)
        if (!e_cal_component_is_instance (item->data)) stored_master = item->data;
      if (stored_master && !is_first_instance (components, gcal_event_get_component (self->original), client))
        {
          g_autoptr (ECalComponent) past_master = e_cal_component_clone (stored_master);
          if (plan && plan->has_fixed_alarm_cutoff && !plan->whole_series && gcal_event_get_calendar (self->original) == self->target)
            {
              /* Only what the new series carries, or this edit removed. */
              self->moved_alarms = gcal_conference_series_split_moved_fixed_alarms (gcal_event_get_component (self->edited),
                gcal_event_get_component (self->original), gcal_event_get_component (self->edited));
              gcal_conference_series_split_strip_later_fixed_alarms (past_master, plan->fixed_alarm_cutoff, self->moved_alarms);
              self->past_uid = g_strdup (e_cal_component_get_uid (stored_master));
              self->past_cutoff = plan->fixed_alarm_cutoff;
            }
          gcal_conference_series_split_drop_copied_fixed_alarms (gcal_event_get_component (self->edited), past_master);
          /* EDS truncates by iterating the raw rule, which misses a meeting
           * on a DATE UNTIL day of a timed series and keeps that UNTIL: the
           * last meeting would show in both series (#12). For a split on
           * that day only, store the equivalent DATE-TIME UNTIL first. The
           * series then shows the same meetings, so a crash before the split
           * loses or adds nothing, and EDS truncates it like any timed UNTIL. */
          g_autoptr (ECalComponent) timed = e_cal_component_clone (stored_master);
          if (gcal_conference_series_split_timed_until (timed, gcal_event_get_component (self->original),
                e_cal_client_tzlookup_cb, client, e_cal_client_get_default_timezone (client)))
            {
              /* Part of the split: not queued either (#22). */
              gcal_calendar_write_backend_run_online_async (gcal_manager_get_write_backend (self->manager), GCAL_CALENDAR_WRITE_UPDATE,
                gcal_event_get_calendar (self->original), NULL, timed, GCAL_RECURRENCE_MOD_ALL,
                g_task_get_cancellable (task), on_timed_until_written, task);
              goto out;
            }
        }
      dispatch (task);
      goto out;
    }
  gboolean whole_series = plan && plan->whole_series;
  if (!plan)
    {
      /* A series the planner cannot model (for example an imported rule whose
       * start is not a rule member) still has a first meeting. */
      g_debug ("Series not planned here: %s", plan_error ? plan_error->message : "unknown");
      whole_series = is_first_instance (components, gcal_event_get_component (self->original), client);
    }
  ICalComponent *master = whole_series ? series_dup_master (components) : NULL;
  if (master)
    {
      /* Detached overrides shadow the master for their date. This conversion
       * edits only the master, which would leave them stale and, after a day
       * shift, orphaned. The first occurrence itself may be a stored override;
       * any other stored instance makes this unsafe. */
      ECalComponent *selected_component = gcal_event_get_component (self->original);
      for (GSList *item = components; item; item = item->next)
        {
          if (!e_cal_component_is_instance (item->data))
            continue;

          if (same_recurrence_id (item->data, selected_component, client))
            continue;

          g_object_unref (master);
          return_error (task, g_error_new_literal (GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_SERIES,
            _("This series has a moved occurrence. Edit that occurrence instead, or remove it first.")));
          goto out_unref;
        }

      GError *series_error = NULL;
      if (!apply_to_series (self, master, &series_error))
        {
          return_error (task, series_error);
          goto out_unref;
        }
    }
  dispatch (task);
  goto out;
out_unref:
  g_object_unref (task);
out:
  g_slist_free_full (components, g_object_unref);
}

static void
save_start (GcalManager *manager, GcalConferenceManager *conference_manager, GcalEvent *original,
            GcalEvent *edited, GcalCalendar *target, const GcalConferenceChoice *choice,
            GcalRecurrenceModType mod, gboolean moving, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail (GCAL_IS_MANAGER (manager));
  g_return_if_fail (!conference_manager || GCAL_IS_CONFERENCE_MANAGER (conference_manager));
  g_return_if_fail (!original || GCAL_IS_EVENT (original));
  g_return_if_fail (GCAL_IS_EVENT (edited) && GCAL_IS_CALENDAR (target) && choice);
  g_autoptr (GcalEventSave) self = g_object_new (GCAL_TYPE_EVENT_SAVE, NULL);
  self->manager = g_object_ref (manager);
  self->conference_manager = conference_manager ? g_object_ref (conference_manager) : NULL;
  /* Private copies: SEQUENCE and the whole-series conversion never touch the
   * caller's events. */
  self->original = original ? gcal_event_new_from_event (original) : NULL;
  self->edited = gcal_event_new_from_event (edited);
  self->target = g_object_ref (target);
  self->choice = gcal_conference_choice_copy (choice);
  self->mod = mod;
  self->moving = moving;
  GApplication *application = g_application_get_default ();
  if (application)
    {
      self->application = g_object_ref (application);
      gcal_application_operation_hold (application);
    }
  GTask *task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (task, gcal_event_save_async);
  if (!conference_manager && choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION)
    {
      /* Ordinary events remain writable when conference metadata is unavailable. */
      return_error (task, g_error_new_literal (GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_NO_CONFERENCING,
        _("Conference settings are unavailable. Choose No Video Conference to save an ordinary event.")));
      g_object_unref (task);
      return;
    }
  if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && self->original &&
      e_cal_component_is_instance (gcal_event_get_component (self->original)))
    gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (manager),
      gcal_event_get_calendar (self->original), e_cal_component_get_uid (gcal_event_get_component (self->original)),
      cancellable, on_series_loaded, task);
  else
    dispatch (task);
}

void
gcal_event_save_async (GcalManager *manager, GcalConferenceManager *conference_manager, GcalEvent *original,
                       GcalEvent *edited, GcalCalendar *target, const GcalConferenceChoice *choice,
                       GcalRecurrenceModType mod, GCancellable *cancellable, GAsyncReadyCallback callback, gpointer data)
{
  save_start (manager, conference_manager, original, edited, target, choice, mod, FALSE, cancellable, callback, data);
}

GcalConferenceOperation *
gcal_event_save_finish (GAsyncResult *result, gboolean *committed, GError **error)
{
  g_return_val_if_fail (G_IS_TASK (result) && g_task_get_source_tag (G_TASK (result)) == gcal_event_save_async, NULL);
  SaveResult *save = g_task_propagate_pointer (G_TASK (result), error);
  if (committed) *committed = save && save->committed;
  if (!save) return NULL;
  GcalConferenceOperation *operation = g_steal_pointer (&save->operation);
  save_result_free (save);
  return operation;
}

gboolean
gcal_event_save_left_future_in_utc (GAsyncResult *result)
{
  g_return_val_if_fail (G_IS_TASK (result) && g_task_get_source_tag (G_TASK (result)) == gcal_event_save_async, FALSE);
  GcalEventSave *self = g_task_get_source_object (G_TASK (result));
  return self && self->future_left_in_utc;
}

void
gcal_event_save_move_async (GcalManager *manager, GcalConferenceManager *conference_manager,
                            GcalEvent *original, GcalEvent *edited, GcalRecurrenceModType mod,
                            GAsyncReadyCallback callback, gpointer data)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };

  g_return_if_fail (GCAL_IS_MANAGER (manager));
  g_return_if_fail (GCAL_IS_EVENT (original));
  g_return_if_fail (GCAL_IS_EVENT (edited));

  save_start (manager, conference_manager, original, edited,
              gcal_event_get_calendar (edited), &choice, mod, TRUE, NULL,
              callback, data);
}
