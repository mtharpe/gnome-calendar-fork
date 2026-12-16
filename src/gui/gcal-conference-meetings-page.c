/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-meetings-page.h"
#include "config.h"
#include "gcal-conference-settings-common.h"
#include "gcal-application-lifetime.h"
#include "gcal-utils.h"
#include <glib/gi18n.h>

/* ------------------------------------------------------------------ */
/* GcalConferenceMeetings: listed records and their calendar checks.  */
/* ------------------------------------------------------------------ */

struct _GcalConferenceMeetings
{
  GObject parent_instance;
  GcalConferenceManager *manager;
  char *uuid;
  GPtrArray *records;
  GHashTable *status, *attempted;
  GQueue queue;
  GCancellable *cancellable;
  gboolean running, load_failed;
};
G_DEFINE_FINAL_TYPE (GcalConferenceMeetings, gcal_conference_meetings, G_TYPE_OBJECT)
static guint meetings_changed_signal;

typedef struct
{
  GcalConferenceMeetings *self;
  char *key;
  GTask *task;
} CheckItem;
static void
check_item_free (CheckItem *item)
{
  g_clear_object (&item->self);
  g_clear_object (&item->task);
  g_free (item->key);
  g_free (item);
}
static char *
owned_key (const GcalConferenceOwned *owned)
{
  return g_strjoin ("\x1f", owned->source_uid, owned->event_uid, owned->recurrence_id,
                    owned->operation_uuid ? owned->operation_uuid : "", owned->resource->remote_id, NULL);
}
/* The meetings the old Managed Zoom Meetings list showed (Zoom, recorded
 * whole meeting or series master with matching scope, not a calendar-side
 * conference), restricted to this identity. */
static gboolean
is_listed (const GcalConferenceOwned *owned, const char *uuid)
{
  if (!owned->resource || g_strcmp0 (owned->resource->provider_id, "zoom") || !owned->recurrence_id || *owned->recurrence_id ||
      (owned->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) ||
      g_strcmp0 (owned->resource->connection_uuid, uuid))
    return FALSE;
  g_autoptr (ECalComponent) component = owned->revision ? e_cal_component_new_from_string (owned->revision) : NULL;
  return component && !e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (component)) &&
         !!e_cal_component_has_recurrences (component) == !!(owned->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
}
static const GcalConferenceOwned *
find_record (GcalConferenceMeetings *self, const char *key)
{
  for (guint i = 0; i < self->records->len; i++)
    {
      const GcalConferenceOwned *owned = g_ptr_array_index (self->records, i);
      g_autofree char *candidate = owned_key (owned);
      if (!g_strcmp0 (candidate, key))
        return owned;
    }
  return NULL;
}
static void
reload (GcalConferenceMeetings *self)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GPtrArray) all = gcal_conference_store_list_owned (gcal_conference_manager_get_store (self->manager), &error);
  self->load_failed = !all;
  g_ptr_array_set_size (self->records, 0);
  g_autoptr (GHashTable) keep = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  /* Steal listed records out of the store's array; the rest are freed with it. */
  for (guint i = 0; all && i < all->len;)
    {
      GcalConferenceOwned *owned = g_ptr_array_index (all, i);
      if (!is_listed (owned, self->uuid))
        {
          i++;
          continue;
        }
      g_hash_table_add (keep, owned_key (owned));
      g_ptr_array_add (self->records, g_ptr_array_steal_index (all, i));
    }
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init (&iter, self->status);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_hash_table_contains (keep, key))
      g_hash_table_iter_remove (&iter);
  g_signal_emit (self, meetings_changed_signal, 0);
}
static void process_queue (GcalConferenceMeetings *self);
static void
on_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  CheckItem *item = data;
  GcalConferenceMeetings *self = item->self;
  g_autoptr (GError) error = NULL;
  g_autoptr (GObject) component = G_OBJECT (gcal_conference_manager_check_owned_finish (GCAL_CONFERENCE_MANAGER (source), result, &error));
  GcalConferenceMeetingStatus status;
  /* Only check_owned_finish's "not found" is a leftover, and its "not
   * confirmed" unconfirmed; anything else is unreachable. */
  if (component)
    status = GCAL_CONFERENCE_MEETING_PRESENT;
  else if (g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND))
    status = GCAL_CONFERENCE_MEETING_LEFTOVER;
  else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    status = GCAL_CONFERENCE_MEETING_UNCONFIRMED;
  else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
      status = GCAL_CONFERENCE_MEETING_UNCHECKED;
      g_hash_table_remove (self->attempted, item->key);
    }
  else
    status = GCAL_CONFERENCE_MEETING_UNREACHABLE;
  g_hash_table_insert (self->status, g_strdup (item->key), GINT_TO_POINTER (status));
  self->running = FALSE;
  if (item->task)
    {
      if (status == GCAL_CONFERENCE_MEETING_UNCHECKED)
        g_task_return_new_error (item->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Calendar check cancelled");
      else
        g_task_return_int (item->task, status);
    }
  g_signal_emit (self, meetings_changed_signal, 0);
  process_queue (self);
  check_item_free (item);
}
static void
process_queue (GcalConferenceMeetings *self)
{
  while (!self->running && !g_queue_is_empty (&self->queue))
    {
      CheckItem *item = g_queue_pop_head (&self->queue);
      const GcalConferenceOwned *owned = find_record (self, item->key);
      if (!owned)
        {
          if (item->task)
            g_task_return_new_error (item->task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "This meeting is no longer recorded");
          check_item_free (item);
          continue;
        }
      self->running = TRUE;
      g_hash_table_insert (self->status, g_strdup (item->key), GINT_TO_POINTER (GCAL_CONFERENCE_MEETING_CHECKING));
      gcal_conference_manager_check_owned_async (self->manager, owned, self->cancellable, on_checked, item);
      g_signal_emit (self, meetings_changed_signal, 0);
    }
}
static void
enqueue (GcalConferenceMeetings *self, const char *key, GTask *task)
{
  CheckItem *item = g_new0 (CheckItem, 1);
  item->self = g_object_ref (self);
  item->key = g_strdup (key);
  item->task = task ? g_object_ref (task) : NULL;
  g_queue_push_tail (&self->queue, item);
}
void
gcal_conference_meetings_check_all (GcalConferenceMeetings *self)
{
  for (guint i = 0; i < self->records->len; i++)
    {
      g_autofree char *key = owned_key (g_ptr_array_index (self->records, i));
      if (g_hash_table_contains (self->attempted, key))
        continue;
      g_hash_table_add (self->attempted, g_strdup (key));
      enqueue (self, key, NULL);
    }
  process_queue (self);
}
void
gcal_conference_meetings_check_async (GcalConferenceMeetings *self, const GcalConferenceOwned *owned, GCancellable *cancellable,
                                      GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancellable, callback, data);
  g_task_set_source_tag (task, gcal_conference_meetings_check_async);
  g_autofree char *key = owned_key (owned);
  g_hash_table_add (self->attempted, g_strdup (key));
  enqueue (self, key, task);
  process_queue (self);
}
GcalConferenceMeetingStatus
gcal_conference_meetings_check_finish (GcalConferenceMeetings *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), GCAL_CONFERENCE_MEETING_UNCHECKED);
  g_autoptr (GError) local = NULL;
  gssize status = g_task_propagate_int (G_TASK (result), &local);
  if (local)
    {
      g_propagate_error (error, g_steal_pointer (&local));
      return GCAL_CONFERENCE_MEETING_UNCHECKED;
    }
  return status;
}
gboolean
gcal_conference_meetings_is_busy (GcalConferenceMeetings *self)
{
  return self->running || !g_queue_is_empty (&self->queue);
}
void
gcal_conference_meetings_cancel (GcalConferenceMeetings *self)
{
  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  self->cancellable = g_cancellable_new ();
  CheckItem *item;
  while ((item = g_queue_pop_head (&self->queue)))
    {
      g_hash_table_remove (self->attempted, item->key);
      if (item->task)
        g_task_return_new_error (item->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Calendar check cancelled");
      check_item_free (item);
    }
}
GPtrArray *
gcal_conference_meetings_get_records (GcalConferenceMeetings *self)
{
  return self->records;
}
gboolean
gcal_conference_meetings_get_load_failed (GcalConferenceMeetings *self)
{
  return self->load_failed;
}
GcalConferenceMeetingStatus
gcal_conference_meetings_get_status (GcalConferenceMeetings *self, const GcalConferenceOwned *owned)
{
  g_autofree char *key = owned_key (owned);
  return GPOINTER_TO_INT (g_hash_table_lookup (self->status, key));
}
guint
gcal_conference_meetings_count_status (GcalConferenceMeetings *self, GcalConferenceMeetingStatus status)
{
  guint count = 0;
  for (guint i = 0; i < self->records->len; i++)
    count += gcal_conference_meetings_get_status (self, g_ptr_array_index (self->records, i)) == status;
  return count;
}
char *
gcal_conference_meetings_dup_missing_text (GcalConferenceMeetings *self)
{
  guint leftovers = gcal_conference_meetings_count_status (self, GCAL_CONFERENCE_MEETING_LEFTOVER);
  guint unconfirmed = gcal_conference_meetings_count_status (self, GCAL_CONFERENCE_MEETING_UNCONFIRMED);
  guint missing = leftovers + unconfirmed;
  /* Not claimed gone while any of them may still exist (#39). */
  if (unconfirmed)
    return g_strdup_printf (ngettext ("%u not confirmed in your calendars", "%u not confirmed in your calendars", missing), missing);
  if (leftovers)
    return g_strdup_printf (ngettext ("%u not found in your calendars", "%u not found in your calendars", leftovers), leftovers);
  return NULL;
}
static void
gcal_conference_meetings_dispose (GObject *object)
{
  GcalConferenceMeetings *self = GCAL_CONFERENCE_MEETINGS (object);
  if (self->cancellable)
    gcal_conference_meetings_cancel (self);
  if (self->manager)
    g_signal_handlers_disconnect_by_func (gcal_conference_manager_get_store (self->manager), reload, self);
  g_clear_object (&self->cancellable);
  g_clear_object (&self->manager);
  G_OBJECT_CLASS (gcal_conference_meetings_parent_class)->dispose (object);
}
static void
gcal_conference_meetings_finalize (GObject *object)
{
  GcalConferenceMeetings *self = GCAL_CONFERENCE_MEETINGS (object);
  g_clear_pointer (&self->records, g_ptr_array_unref);
  g_clear_pointer (&self->status, g_hash_table_unref);
  g_clear_pointer (&self->attempted, g_hash_table_unref);
  g_free (self->uuid);
  G_OBJECT_CLASS (gcal_conference_meetings_parent_class)->finalize (object);
}
static void
gcal_conference_meetings_class_init (GcalConferenceMeetingsClass *klass)
{
  G_OBJECT_CLASS (klass)->dispose = gcal_conference_meetings_dispose;
  G_OBJECT_CLASS (klass)->finalize = gcal_conference_meetings_finalize;
  meetings_changed_signal = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}
static void
gcal_conference_meetings_init (GcalConferenceMeetings *self)
{
  self->records = g_ptr_array_new_with_free_func ((GDestroyNotify) gcal_conference_owned_free);
  self->status = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->attempted = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_queue_init (&self->queue);
  self->cancellable = g_cancellable_new ();
}
GcalConferenceMeetings *
gcal_conference_meetings_new (GcalConferenceManager *manager, const char *connection_uuid)
{
  g_return_val_if_fail (manager && connection_uuid, NULL);
  GcalConferenceMeetings *self = g_object_new (GCAL_TYPE_CONFERENCE_MEETINGS, NULL);
  self->manager = g_object_ref (manager);
  self->uuid = g_strdup (connection_uuid);
  g_signal_connect_object (gcal_conference_manager_get_store (manager), "changed", G_CALLBACK (reload), self, G_CONNECT_SWAPPED);
  reload (self);
  return self;
}

/* ------------------------------------------------------------------ */
/* GcalConferenceMeetingsPage: the list, Check Calendar and Delete.   */
/* ------------------------------------------------------------------ */

struct _GcalConferenceMeetingsPage
{
  AdwNavigationPage parent_instance;
  AdwPreferencesGroup *meetings_group;
  GcalConferenceManager *manager;
  GcalConferenceMeetings *meetings;
  GPtrArray *rows;
  GCancellable *cancellable;
  gboolean busy;
  guint refresh_source;
};
G_DEFINE_FINAL_TYPE (GcalConferenceMeetingsPage, gcal_conference_meetings_page, ADW_TYPE_NAVIGATION_PAGE)

static void rebuild (GcalConferenceMeetingsPage *self);
static gboolean
refresh_idle (gpointer data)
{
  GcalConferenceMeetingsPage *self = data;
  self->refresh_source = 0;
  rebuild (self);
  return G_SOURCE_REMOVE;
}
/* Rows are rebuilt from idle: a change can arrive inside a row's own handler. */
static void
schedule_refresh (GcalConferenceMeetingsPage *self)
{
  if (!self->refresh_source)
    self->refresh_source = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, refresh_idle, g_object_ref (self), g_object_unref);
}
static void
set_busy (GcalConferenceMeetingsPage *self, gboolean busy)
{
  self->busy = busy;
  gtk_widget_set_sensitive (GTK_WIDGET (self->meetings_group), !busy);
}
static char *
owned_host_name (GcalConferenceMeetingsPage *self, const GcalConferenceOwned *owned)
{
  g_autoptr (GListModel) connections = gcal_conference_store_list_all_connections (gcal_conference_manager_get_store (self->manager), NULL);
  for (guint i = 0; connections && i < g_list_model_get_n_items (connections); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (connections, i);
      if (!g_strcmp0 (gcal_conference_connection_get_uuid (connection), owned->resource->connection_uuid) &&
          !g_strcmp0 (gcal_conference_connection_get_subject (connection), owned->resource->owner_subject) &&
          !g_strcmp0 (gcal_conference_connection_get_issuer (connection), owned->resource->owner_issuer))
        return g_strdup (gcal_conference_connection_get_email (connection));
    }
  return g_strdup (_ ("Original Zoom host"));
}
static char *
owned_account_name (GcalConferenceMeetingsPage *self, const GcalConferenceOwned *owned)
{
  GListModel *calendars = gcal_conference_manager_get_calendars (self->manager);
  for (guint i = 0; calendars && i < g_list_model_get_n_items (calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (calendars, i);
      if (!g_strcmp0 (e_source_get_uid (gcal_calendar_get_source (calendar)), owned->source_uid))
        return gcal_conference_manager_dup_account_name (self->manager, calendar);
    }
  return g_strdup (_ ("Original calendar account unavailable"));
}
static gboolean
is_series (const GcalConferenceOwned *owned)
{
  return (owned->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != 0;
}
/* Resolves a row's record at the moment of use; records are replaced on every store change. */
static const GcalConferenceOwned *
row_record (GcalConferenceMeetingsPage *self, GtkWidget *button)
{
  const char *key = g_object_get_data (G_OBJECT (button), "meeting-key");
  GPtrArray *records = gcal_conference_meetings_get_records (self->meetings);
  for (guint i = 0; key && i < records->len; i++)
    {
      g_autofree char *candidate = owned_key (g_ptr_array_index (records, i));
      if (!g_strcmp0 (candidate, key))
        return g_ptr_array_index (records, i);
    }
  return NULL;
}

typedef struct
{
  GWeakRef page;
  /* A confirmed cleanup: the Settings dialog that shows its result, and the
   * cancellable that only that dialog's destruction cancels. */
  GWeakRef dialog;
  GCancellable *cleanup;
  GcalConferenceManager *manager;
  char *key;
  gboolean series;
  GApplication *application;
} MeetingRequest;
static void
meeting_request_free (MeetingRequest *request)
{
  g_weak_ref_clear (&request->page);
  g_weak_ref_clear (&request->dialog);
  g_clear_object (&request->cleanup);
  g_clear_object (&request->manager);
  g_free (request->key);
  if (request->application)
    gcal_application_operation_release (request->application);
  g_free (request);
}
static MeetingRequest *
meeting_request_new (GcalConferenceMeetingsPage *self, const GcalConferenceOwned *owned)
{
  MeetingRequest *request = g_new0 (MeetingRequest, 1);
  g_weak_ref_init (&request->page, self);
  g_weak_ref_init (&request->dialog, NULL);
  request->manager = g_object_ref (self->manager);
  request->key = owned_key (owned);
  request->series = is_series (owned);
  set_busy (self, TRUE);
  return request;
}
static void
on_cleanup_dialog_destroyed (GCancellable *cleanup)
{
  g_cancellable_cancel (cleanup);
}
static void
on_cleanup_finished (GObject *source, GAsyncResult *result, gpointer data)
{
  MeetingRequest *request = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_cleanup_owned_finish (request->manager, result, &error);
  g_autoptr (GcalConferenceMeetingsPage) self = g_weak_ref_get (&request->page);
  g_autoptr (GtkWidget) dialog = g_weak_ref_get (&request->dialog);
  GtkWidget *target = self && gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_PREFERENCES_DIALOG) ? GTK_WIDGET (self)
                    : dialog ? dialog : GTK_WIDGET (self);
  if (self)
    set_busy (self, FALSE);
  if (target && !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
      if (op && op->state == GCAL_CONFERENCE_OPERATION_DONE)
        gcal_conference_ui_notify (target, request->series ? _ ("Entire Zoom series deleted. Calendar events and notes were not changed.")
                                                           : _ ("Zoom meeting deleted. Calendar events and notes were not changed."));
      else
        gcal_conference_ui_alert (target, _ ("Zoom Cleanup Needs Attention"),
                                  _ ("The meeting could not be confirmed deleted. Its recorded ownership is retained. Review Needs Attention and reconnect the original host if needed."));
    }
  if (self)
    schedule_refresh (self);
  meeting_request_free (request);
}
static void
on_cleanup_confirmed (GObject *source, GAsyncResult *result, gpointer data)
{
  MeetingRequest *request = data;
  const char *response = adw_alert_dialog_choose_finish (ADW_ALERT_DIALOG (source), result);
  g_autoptr (GcalConferenceMeetingsPage) self = g_weak_ref_get (&request->page);
  /* The record is looked up again: only the exact meeting the user confirmed is cleaned up. */
  const GcalConferenceOwned *owned = NULL;
  GPtrArray *records = self ? gcal_conference_meetings_get_records (self->meetings) : NULL;
  for (guint i = 0; records && i < records->len && !owned; i++)
    {
      g_autofree char *candidate = owned_key (g_ptr_array_index (records, i));
      if (!g_strcmp0 (candidate, request->key))
        owned = g_ptr_array_index (records, i);
    }
  if (!self || g_strcmp0 (response, "delete") || !owned)
    {
      if (self)
        set_busy (self, FALSE);
      meeting_request_free (request);
      return;
    }
  /* Once confirmed, cleanup outlives back-navigation: only closing Settings cancels it. */
  GtkWidget *dialog = gtk_widget_get_ancestor (GTK_WIDGET (self), ADW_TYPE_PREFERENCES_DIALOG);
  if (dialog)
    {
      request->cleanup = g_cancellable_new ();
      g_weak_ref_set (&request->dialog, dialog);
      g_signal_connect_object (dialog, "destroy", G_CALLBACK (on_cleanup_dialog_destroyed), request->cleanup, G_CONNECT_SWAPPED);
    }
  request->application = g_application_get_default ();
  if (request->application)
    gcal_application_operation_hold (request->application);
  gcal_conference_manager_cleanup_owned_async (request->manager, owned,
                                               request->cleanup ? request->cleanup : self->cancellable,
                                               on_cleanup_finished, request);
}
static void
on_delete (AdwButtonRow *button, GcalConferenceMeetingsPage *self)
{
  const GcalConferenceOwned *owned = row_record (self, GTK_WIDGET (button));
  if (self->busy || !owned)
    return;
  MeetingRequest *request = meeting_request_new (self, owned);
  g_autofree char *host = owned_host_name (self, owned);
  gboolean series = request->series;
  g_autofree char *body = g_strdup_printf (series
    ? _("Delete the entire recorded Zoom series %s hosted by %s? The Zoom meeting for all occurrences will be deleted. All calendar events and shared links pointing to this series will stop working. Calendar events and notes will be kept. This cannot be undone.")
    : _("Delete the recorded Zoom meeting %s hosted by %s? Any calendar event or shared link still pointing to this meeting will stop working. Calendar events and notes will be kept. This cannot be undone."),
    owned->resource->remote_id, host);
  AdwDialog *dialog = adw_alert_dialog_new (series ? _ ("Delete Entire Zoom Series?") : _ ("Delete Zoom Meeting?"), body);
  adw_alert_dialog_add_responses (ADW_ALERT_DIALOG (dialog), "cancel", _ ("_Cancel"), "delete", series ? _ ("_Delete Entire Zoom Series") : _ ("_Delete Zoom Meeting"), NULL);
  adw_alert_dialog_set_response_appearance (ADW_ALERT_DIALOG (dialog), "delete", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "cancel");
  adw_alert_dialog_choose (ADW_ALERT_DIALOG (dialog), GTK_WIDGET (self), self->cancellable, on_cleanup_confirmed, request);
}
static void
on_checked_manually (GObject *source, GAsyncResult *result, gpointer data)
{
  MeetingRequest *request = data;
  g_autoptr (GError) error = NULL;
  GcalConferenceMeetingStatus status = gcal_conference_meetings_check_finish (GCAL_CONFERENCE_MEETINGS (source), result, &error);
  g_autoptr (GcalConferenceMeetingsPage) self = g_weak_ref_get (&request->page);
  if (self)
    {
      set_busy (self, FALSE);
      if (status == GCAL_CONFERENCE_MEETING_PRESENT)
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Calendar Event Found"),
                                  _ ("The original event is still present in the calendar backend. Deleting this Zoom meeting would break its join link."));
      else if (status == GCAL_CONFERENCE_MEETING_LEFTOVER)
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Calendar Event Not Found"),
                                  _ ("Your calendar doesn’t have this event any more. If you’re sure it was deleted, you can delete this Zoom meeting. If your calendar was offline or recently re-added, check it first."));
      else if (status == GCAL_CONFERENCE_MEETING_UNCONFIRMED)
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Calendar Event Not Confirmed"),
                                  _ ("Your calendar didn’t return this event, but its server may not have answered, so the event may still exist. No meeting was deleted. Check the event in your calendar before deleting this Zoom meeting."));
      else if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        gcal_conference_ui_alert (GTK_WIDGET (self), _ ("Calendar Check Inconclusive"),
                                  _ ("The calendar backend did not return this event. It may be deleted, offline, or unavailable. No meeting was deleted. Check the calendar service before choosing cleanup."));
    }
  meeting_request_free (request);
}
static void
on_check (AdwButtonRow *button, GcalConferenceMeetingsPage *self)
{
  const GcalConferenceOwned *owned = row_record (self, GTK_WIDGET (button));
  if (self->busy || !owned)
    return;
  MeetingRequest *request = meeting_request_new (self, owned);
  gcal_conference_meetings_check_async (self->meetings, owned, self->cancellable, on_checked_manually, request);
}
static const char *
status_text (GcalConferenceMeetingStatus status)
{
  return status == GCAL_CONFERENCE_MEETING_LEFTOVER ? _ ("Not found in calendar")
       : status == GCAL_CONFERENCE_MEETING_UNCONFIRMED ? _ ("Not confirmed in calendar")
       : status == GCAL_CONFERENCE_MEETING_UNREACHABLE ? _ ("Couldn’t check")
       : status == GCAL_CONFERENCE_MEETING_CHECKING ? _ ("Checking…")
       : NULL;
}
static gboolean
has_pending_operation (GcalConferenceMeetingsPage *self, const GcalConferenceOwned *owned)
{
  GListModel *operations = gcal_conference_manager_get_pending_operations (self->manager);
  for (guint j = 0; j < g_list_model_get_n_items (operations); j++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (operations, j);
      if (!g_strcmp0 (op->source_uid, owned->source_uid) && !g_strcmp0 (op->event_uid, owned->event_uid))
        return TRUE;
    }
  return FALSE;
}
/* Rewrites a meeting row's text, status and Delete availability; the row (and whether
 * it is expanded) stays. Records are replaced on every store change, so nothing here
 * keeps a pointer to one. */
static void
update_meeting_row (GcalConferenceMeetingsPage *self, GtkWidget *row, const GcalConferenceOwned *owned)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (owned->revision);
  gboolean series = is_series (owned);
  ECalComponentText *summary = component ? e_cal_component_get_summary (component) : NULL;
  adw_preferences_row_set_title (ADW_PREFERENCES_ROW (row), summary && e_cal_component_text_get_value (summary) ? e_cal_component_text_get_value (summary) : _ ("Zoom Meeting"));
  if (summary)
    e_cal_component_text_free (summary);
  g_autofree char *host = owned_host_name (self, owned);
  g_autofree char *account = owned_account_name (self, owned);
  g_autofree char *subtitle = g_strdup_printf (series ? _("Zoom series %s · All occurrences · %s · %s") : _("Zoom meeting %s · %s · %s"), owned->resource->remote_id, host, account);
  adw_expander_row_set_subtitle (ADW_EXPANDER_ROW (row), subtitle);
  GcalConferenceMeetingStatus status = gcal_conference_meetings_get_status (self->meetings, owned);
  GtkWidget *label = g_object_get_data (G_OBJECT (row), "status-label");
  const char *text = status_text (status);
  gtk_label_set_text (GTK_LABEL (label), text ? text : "");
  gtk_widget_set_visible (label, text != NULL);
  gcal_conference_ui_set_warning_description (row, text);
  /* Keyboard focus, and so a screen reader, lands on the expander's header row. */
  GtkWidget *header = GTK_WIDGET (gtk_widget_get_template_child (row, ADW_TYPE_EXPANDER_ROW, "action_row"));
  if (header)
    gcal_conference_ui_set_warning_description (header, text);
  if (status == GCAL_CONFERENCE_MEETING_LEFTOVER || status == GCAL_CONFERENCE_MEETING_UNCONFIRMED)
    {
      gtk_widget_remove_css_class (label, "dim-label");
      gtk_widget_add_css_class (label, "warning");
    }
  else
    {
      gtk_widget_remove_css_class (label, "warning");
      gtk_widget_add_css_class (label, "dim-label");
    }
  gtk_widget_set_sensitive (g_object_get_data (G_OBJECT (row), "delete-row"), !has_pending_operation (self, owned) && owned->account_key);
}
static GtkWidget *
new_meeting_row (GcalConferenceMeetingsPage *self, const GcalConferenceOwned *owned)
{
  gboolean series = is_series (owned);
  GtkWidget *row = adw_expander_row_new ();
  adw_preferences_row_set_use_markup (ADW_PREFERENCES_ROW (row), FALSE);
  g_object_set (row, "subtitle-lines", 0, NULL);
  g_object_set_data_full (G_OBJECT (row), "meeting-key", owned_key (owned), g_free);
  GtkWidget *label = gtk_label_new (NULL);
  gtk_widget_set_valign (label, GTK_ALIGN_CENTER);
  adw_expander_row_add_suffix (ADW_EXPANDER_ROW (row), label);
  g_object_set_data (G_OBJECT (row), "status-label", label);
  for (guint j = 0; j < 2; j++)
    {
      GtkWidget *button = adw_button_row_new ();
      adw_preferences_row_set_title (ADW_PREFERENCES_ROW (button), j ? (series ? _ ("Delete Series…") : _ ("Delete Meeting…")) : _ ("Check Calendar"));
      g_object_set_data_full (G_OBJECT (button), "meeting-key", owned_key (owned), g_free);
      if (j)
        {
          gtk_widget_add_css_class (button, "destructive-action");
          g_object_set_data (G_OBJECT (row), "delete-row", button);
        }
      g_signal_connect_object (button, "activated", j ? G_CALLBACK (on_delete) : G_CALLBACK (on_check), self, 0);
      adw_expander_row_add_row (ADW_EXPANDER_ROW (row), button);
    }
  update_meeting_row (self, row, owned);
  return row;
}
/* Leftovers and unconfirmed meetings first, then the rest; store order within each. */
static GPtrArray *
ordered_records (GcalConferenceMeetingsPage *self)
{
  GPtrArray *records = gcal_conference_meetings_get_records (self->meetings);
  GPtrArray *ordered = g_ptr_array_new ();
  for (guint pass = 0; pass < 2; pass++)
    for (guint i = 0; i < records->len; i++)
      {
        const GcalConferenceOwned *owned = g_ptr_array_index (records, i);
        GcalConferenceMeetingStatus status = gcal_conference_meetings_get_status (self->meetings, owned);
        gboolean leftover = status == GCAL_CONFERENCE_MEETING_LEFTOVER || status == GCAL_CONFERENCE_MEETING_UNCONFIRMED;
        if (leftover == (pass == 0))
          g_ptr_array_add (ordered, (gpointer) owned);
      }
  return ordered;
}
static GtkWidget *
row_for_key (GcalConferenceMeetingsPage *self, const char *key)
{
  for (guint i = 0; i < self->rows->len; i++)
    if (!g_strcmp0 (g_object_get_data (g_ptr_array_index (self->rows, i), "meeting-key"), key))
      return g_ptr_array_index (self->rows, i);
  return NULL;
}
/* Rows are created only for new records and removed only for records that went away.
 * A status change updates its row in place; when it changes the order (a leftover
 * moves first), the same rows are put back in the new order. */
static void
rebuild (GcalConferenceMeetingsPage *self)
{
  g_autoptr (GPtrArray) ordered = ordered_records (self);
  g_autoptr (GPtrArray) rows = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < ordered->len; i++)
    {
      const GcalConferenceOwned *owned = g_ptr_array_index (ordered, i);
      g_autofree char *key = owned_key (owned);
      GtkWidget *row = row_for_key (self, key);
      if (row)
        {
          update_meeting_row (self, row, owned);
          g_ptr_array_add (rows, g_object_ref (row));
        }
      else
        g_ptr_array_add (rows, g_object_ref_sink (new_meeting_row (self, owned)));
    }
  gboolean same = rows->len == self->rows->len;
  for (guint i = 0; same && i < rows->len; i++)
    same = g_ptr_array_index (rows, i) == g_ptr_array_index (self->rows, i);
  if (same)
    return;
  /* Re-adding a row drops its keyboard focus; a row that is kept gets it back. */
  GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
  GtkWidget *focus = root ? gtk_root_get_focus (root) : NULL;
  GtkWidget *focused_row = NULL;
  for (guint i = 0; focus && !focused_row && i < rows->len; i++)
    {
      GtkWidget *row = g_ptr_array_index (rows, i);
      if (focus == row || gtk_widget_is_ancestor (focus, row))
        focused_row = row;
    }
  g_autoptr (GtkWidget) kept_focus = focused_row ? g_object_ref (focus) : NULL;
  gcal_conference_ui_clear_rows (self->meetings_group, self->rows);
  for (guint i = 0; i < rows->len; i++)
    gcal_conference_ui_add_row (self->meetings_group, self->rows, g_ptr_array_index (rows, i));
  if (kept_focus && gtk_widget_is_ancestor (kept_focus, GTK_WIDGET (self)))
    gtk_widget_grab_focus (kept_focus);
}
static void
gcal_conference_meetings_page_dispose (GObject *object)
{
  GcalConferenceMeetingsPage *self = GCAL_CONFERENCE_MEETINGS_PAGE (object);
  if (self->cancellable)
    g_cancellable_cancel (self->cancellable);
  if (self->refresh_source)
    g_source_remove (self->refresh_source);
  self->refresh_source = 0;
  if (self->meetings)
    g_signal_handlers_disconnect_by_func (self->meetings, schedule_refresh, self);
  if (self->manager)
    g_signal_handlers_disconnect_by_func (gcal_conference_manager_get_pending_operations (self->manager), schedule_refresh, self);
  g_clear_pointer (&self->rows, g_ptr_array_unref);
  g_clear_object (&self->meetings);
  g_clear_object (&self->manager);
  g_clear_object (&self->cancellable);
  gtk_widget_dispose_template (GTK_WIDGET (self), GCAL_TYPE_CONFERENCE_MEETINGS_PAGE);
  G_OBJECT_CLASS (gcal_conference_meetings_page_parent_class)->dispose (object);
}
static void
gcal_conference_meetings_page_class_init (GcalConferenceMeetingsPageClass *klass)
{
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS (klass);
  G_OBJECT_CLASS (klass)->dispose = gcal_conference_meetings_page_dispose;
  gtk_widget_class_set_template_from_resource (widget_class, "/org/gnome/calendar/ui/gui/gcal-conference-meetings-page.ui");
  gtk_widget_class_bind_template_child (widget_class, GcalConferenceMeetingsPage, meetings_group);
}
static void
gcal_conference_meetings_page_init (GcalConferenceMeetingsPage *self)
{
  self->rows = g_ptr_array_new_with_free_func (g_object_unref);
  self->cancellable = g_cancellable_new ();
  gtk_widget_init_template (GTK_WIDGET (self));
}
GtkWidget *
gcal_conference_meetings_page_new (GcalConferenceManager *manager, GcalConferenceMeetings *meetings)
{
  g_return_val_if_fail (manager && meetings, NULL);
  GcalConferenceMeetingsPage *self = g_object_new (GCAL_TYPE_CONFERENCE_MEETINGS_PAGE, NULL);
  self->manager = g_object_ref (manager);
  self->meetings = g_object_ref (meetings);
  g_signal_connect_object (meetings, "changed", G_CALLBACK (schedule_refresh), self, G_CONNECT_SWAPPED);
  g_signal_connect_object (gcal_conference_manager_get_pending_operations (manager), "items-changed", G_CALLBACK (schedule_refresh), self, G_CONNECT_SWAPPED);
  rebuild (self);
  return GTK_WIDGET (self);
}
