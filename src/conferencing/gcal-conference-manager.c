/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-manager.h"
#include "gcal-conference-accounts.h"
#include "gcal-conference-event.h"
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-series-split.h"
#include "gcal-utils.h"
#include <libical/ical.h>

struct _GcalConferenceManager
{
  GObject parent_instance;
  GcalConferenceStore *store;
  GcalManager *calendar_manager;
  GListModel *sources;
  GListStore *pending;
  GHashTable *providers;
  GHashTable *running;
  GHashTable *connection_requests;
  GcalConferenceOAuth *oauth;
};
typedef struct
{
  GPtrArray *before, *past, *future;
  GHashTable *source_seen, *future_seen;
  /* TZID -> owned icaltimezone for zones only the calendar defines. They are
   * journaled with the plan, so recovery never depends on the client cache. */
  GHashTable *zones;
  ECalClient *client;
  gboolean recovering, checking_future;
  guint future_refresh_attempts;
  /* Writes carrying an edit made elsewhere into the future series, and guarded
   * writes the calendar refused (#11). */
  guint carries;
  /* The action write in flight was sent guarded (CONFLICT_FAIL). */
  gboolean guarded;
  /* The choice write in flight, sent again unguarded where the calendar
   * cannot guard it (the user's explicit overwrite). */
  ECalComponent *choice_component;
  GcalCalendarWriteKind choice_kind;
  GcalRecurrenceModType choice_mod;
  /* That write is undo removing the whole future series (#45). */
  gboolean choice_removes_future;
} SplitRun;

typedef struct
{
  GcalConferenceOperation *op;
  GcalEvent *original;
  GcalEvent *edited;
  GcalCalendar *target;
  GcalConferenceConnection *connection;
  GcalConferenceProvider *provider;
  GcalConferenceChoice *choice;
  GPtrArray *waiters;
  char *key;
  char *intent;
  gulong cancel_id;
  gboolean cleanup_current;
  gboolean completed;
  gboolean retry_write_only;
  /* Started by a save, not by recovery or a retry: nothing of this
   * operation was sent before (#77). */
  gboolean first_attempt;
  /* The calendar of the recovery lookup in flight (recover_saved_write's,
   * then a move's source) was online when the lookup was asked. */
  gboolean lookup_online;
  SplitRun *split;
  /* The check behind the confirmed provider refusal this run returns (#59),
   * set only with that error. Diagnostics: it decides nothing. */
  GcalConferenceRefusal refusal;
} SaveRun;
G_DEFINE_FINAL_TYPE (GcalConferenceManager, gcal_conference_manager, G_TYPE_OBJECT)

static char *
event_key (const char *source, const char *uid, const char *rid)
{
  /* ESource/event IDs may contain delimiters, so use a typed encoding. */
  g_autoptr (GVariant) key = g_variant_ref_sink (g_variant_new ("(sss)", source, uid, rid ? rid : ""));
  return g_variant_print (key, TRUE);
}
static char *
component_string (ICalComponent *component)
{
  /* libical normalizes ordering/parameters without discarding revision fields.
   * A conflicting server edit fails closed, even if only metadata changed. */
  ICalComponent *copy = i_cal_component_clone (component);
  icalcomponent_normalize (i_cal_object_get_native (I_CAL_OBJECT (copy)));
  char *ics = i_cal_component_as_ical_string (copy);
  g_object_unref (copy);
  return ics;
}
static char *
event_string (GcalEvent *event)
{
  return component_string (e_cal_component_get_icalcomponent (gcal_event_get_component (event)));
}
static void
save_run_free (SaveRun *run)
{
  g_clear_object (&run->op);
  g_clear_object (&run->original);
  g_clear_object (&run->edited);
  g_clear_object (&run->target);
  g_clear_object (&run->connection);
  g_clear_object (&run->provider);
  g_clear_pointer (&run->choice, gcal_conference_choice_free);
  g_ptr_array_unref (run->waiters);
  g_free (run->key);
  g_free (run->intent);
  if (run->split)
    {
      g_clear_pointer (&run->split->before, g_ptr_array_unref);
      g_clear_pointer (&run->split->past, g_ptr_array_unref);
      g_clear_pointer (&run->split->future, g_ptr_array_unref);
      g_clear_pointer (&run->split->source_seen, g_hash_table_unref);
      g_clear_pointer (&run->split->future_seen, g_hash_table_unref);
      g_clear_pointer (&run->split->zones, g_hash_table_unref);
      g_clear_object (&run->split->choice_component);
      g_clear_object (&run->split->client);
      g_free (run->split);
    }
  g_free (run);
}
static gboolean
persist_cancellation (gpointer data)
{
  GTask *task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (!run->completed && !run->op->cancel_requested)
    {
      run->op->cancel_requested = TRUE;
      if (!gcal_conference_store_save_operation (self->store, run->op, NULL))
        run->op->reason = GCAL_CONFERENCE_ERROR_STORAGE;
    }
  return G_SOURCE_REMOVE;
}
static void
on_run_cancelled (GCancellable *cancel, gpointer data)
{
  GTask *task = data;
  GSource *source = g_idle_source_new ();
  g_source_set_callback (source, persist_cancellation, g_object_ref (task), g_object_unref);
  g_source_attach (source, g_task_get_context (task));
  g_source_unref (source);
}
static void
watch_cancellation (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GCancellable *cancel = g_task_get_cancellable (task);
  if (cancel && !run->cancel_id)
    run->cancel_id = g_cancellable_connect (cancel, G_CALLBACK (on_run_cancelled), g_object_ref (task), g_object_unref);
}

static void
remove_pending (GcalConferenceManager *self, GcalConferenceOperation *op)
{
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    {
      g_autoptr (GcalConferenceOperation) item = g_list_model_get_item (G_LIST_MODEL (self->pending), i);
      if (g_str_equal (item->uuid, op->uuid))
        {
          g_list_store_remove (self->pending, i);
          return;
        }
    }
}
static void
finish_run (GTask *task, GError *error)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (run->completed)
    {
      g_clear_error (&error);
      return;
    }
  run->completed = TRUE;
  if (run->cancel_id)
    {
      g_cancellable_disconnect (g_task_get_cancellable (task), run->cancel_id);
      run->cancel_id = 0;
    }
  g_object_ref (task);
  g_hash_table_remove (self->running, run->key);
  if (run->op->state == GCAL_CONFERENCE_OPERATION_DONE)
    remove_pending (self, run->op);
  /* A confirmed refusal returns with the check behind it (#59): beside its
   * own error only, never in the message. Diagnostics, never a decision. */
  GcalConferenceRefusal refusal = error ? run->refusal : GCAL_CONFERENCE_REFUSAL_NONE;
  for (guint i = 0; i < run->waiters->len; i++)
    {
      GTask *waiter = g_ptr_array_index (run->waiters, i);
      if (error)
        {
          gcal_conference_task_set_refusal (waiter, refusal);
          g_task_return_error (waiter, g_error_copy (error));
        }
      else
        g_task_return_pointer (waiter, g_object_ref (run->op), g_object_unref);
    }
  if (error)
    {
      gcal_conference_task_set_refusal (task, refusal);
      g_task_return_error (task, error);
    }
  else
    g_task_return_pointer (task, g_object_ref (run->op), g_object_unref);
  g_object_unref (task);
}
static gboolean
transition (GTask *task, GcalConferenceOperationState state)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  GcalConferenceOperationState before = run->op->state;
  g_autoptr (GError) error = NULL;
  run->op->state = state;
  if (!gcal_conference_store_save_operation (self->store, run->op, &error))
    {
      run->op->state = before;
      finish_run (task, g_steal_pointer (&error));
      return FALSE;
    }
  return TRUE;
}
/* Stop for the user. @offers: the choices a split waiting for one offers (#11).
 * @outcome_offers: the answers only the user can give about whether the
 * change took effect (#34, #35), GCAL_CONFERENCE_OUTCOME_OFFERS bits.
 * Any stop ends a choice of outcome the user made: it covered the state then. */
static void
stop_for_user (GTask *task, GcalConferenceError reason, GcalConferenceRefusal refusal, guint offers, guint outcome_offers)
{
  SaveRun *run = g_task_get_task_data (task);
  run->op->reason = reason;
  /* Only a provider's refusal that stops here keeps its check (#59). */
  run->op->refusal = refusal;
  run->op->split_choice_offers = offers;
  run->op->outcome_offers = outcome_offers;
  run->op->outcome_choice = GCAL_CONFERENCE_OUTCOME_UNDECIDED;
  if (run->op->state != GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION)
    {
      run->op->resume_state = run->op->state;
      run->op->has_resume_state = TRUE;
    }
  if (transition (task, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION))
    finish_run (task, NULL);
}
static void
attention_stop (GTask *task, GcalConferenceError reason, guint offers, guint outcome_offers)
{
  stop_for_user (task, reason, GCAL_CONFERENCE_REFUSAL_NONE, offers, outcome_offers);
}
static void
attention_offering (GTask *task, GcalConferenceError reason, guint offers)
{
  attention_stop (task, reason, offers, 0);
}
static void
attention (GTask *task, GcalConferenceError reason)
{
  attention_offering (task, reason, 0);
}
static GcalCalendar *
find_calendar (GcalConferenceManager *self, const char *uid)
{
  GListModel *calendars = gcal_manager_get_calendars_model (self->calendar_manager);
  for (guint i = 0; i < g_list_model_get_n_items (calendars); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (calendars, i);
      if (g_str_equal (e_source_get_uid (gcal_calendar_get_source (calendar)), uid))
        return g_steal_pointer (&calendar);
    }
  return NULL;
}
static GcalConferenceConnection *
find_connection (GcalConferenceManager *self, const char *uuid, const char *account)
{
  if (gcal_conference_store_is_disconnected (self->store, uuid)) return NULL;
  g_autoptr (GListModel) list = account ? gcal_conference_store_list_connections (self->store, account, NULL) : gcal_conference_store_list_all_connections (self->store, NULL);
  for (guint i = 0; list && i < g_list_model_get_n_items (list); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (list, i);
      if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid) == 0)
        return g_steal_pointer (&connection);
    }
  return NULL;
}
char *
gcal_conference_manager_dup_account_key (GcalConferenceManager *self, GcalCalendar *calendar, GError **error)
{
  ESource *source = gcal_calendar_get_source (calendar);
  if (self->sources)
    return gcal_conference_accounts_resolve_sources (self->sources, source, error);
  ESourceRegistry *registry = gcal_manager_get_source_registry (self->calendar_manager);
  if (registry)
    return gcal_conference_accounts_resolve (registry, source, error);
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Calendar accounts are not loaded");
  return NULL;
}
static gboolean
still_eligible (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (!run->connection)
    return TRUE;
  g_autofree char *account = gcal_conference_manager_dup_account_key (self, run->target, NULL);
  g_autoptr (GcalConferenceConnection) current = account ? find_connection (self, gcal_conference_connection_get_uuid (run->connection), account) : NULL;
  if (!current || g_strcmp0 (account, run->op->account_key) ||
      g_strcmp0 (gcal_conference_connection_get_subject (current), gcal_conference_connection_get_subject (run->connection)) ||
      g_strcmp0 (gcal_conference_connection_get_issuer (current), gcal_conference_connection_get_issuer (run->connection)))
    {
      attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      return FALSE;
    }
  return TRUE;
}
static gboolean
cancel_requested (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GCancellable *cancel = g_task_get_cancellable (task);
  return run->op->cancel_requested || (cancel && g_cancellable_is_cancelled (cancel));
}
static void cleanup (GTask *task);
static void write_calendar (GTask *task);
static void begin_remote (GTask *task);
static void split_drive (GTask *task);
static gboolean split_restore (GTask *task);
static GcalConferenceConnection *lookup_connection (GcalConferenceManager *self, const char *uuid, GError **error);

static void
on_cleanup (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_provider_delete_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error))
    {
      run->op->reason = error && error->domain == GCAL_CONFERENCE_ERROR ? error->code : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      if (transition (task, GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING))
        finish_run (task, NULL);
      return;
    }
  if (run->op->cleanup_only)
    {
      GcalConferenceManager *self = g_task_get_source_object (task);
      if (!gcal_conference_store_commit_owned_cleanup (self->store, run->op, &error))
        { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
      finish_run (task, NULL);
      return;
    }
  if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
    finish_run (task, NULL);
}
static gboolean
same_resource (const GcalConferenceResource *a, const GcalConferenceResource *b)
{
  return gcal_conference_resource_same (a, b);
}

static gboolean
owned_cleanup_scope_matches (GcalConferenceResource *resource, ECalComponent *snapshot, const char *rid)
{
  return resource && snapshot && rid && !*rid &&
    !e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (snapshot)) &&
    (!!e_cal_component_has_recurrences (snapshot) == !!(resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK));
}

static void
cleanup (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  GcalConferenceResource *resource = run->cleanup_current ? run->op->resource : run->op->previous_resource;
  if (run->op->cleanup_only)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (ECalComponent) snapshot = run->op->before_ics ? e_cal_component_new_from_string (run->op->before_ics) : NULL;
      g_autofree char *bound = resource ? gcal_conference_store_dup_workstation_account (self->store, resource->connection_uuid, &error) : NULL;
      g_autoptr (GcalConferenceConnection) assigned = resource && run->op->account_key
        ? find_connection (self, resource->connection_uuid, run->op->account_key) : NULL;
      if (error || !owned_cleanup_scope_matches (resource, snapshot, run->op->recurrence_id) ||
          !resource || g_strcmp0 (resource->provider_id, "zoom") ||
          (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) || !assigned ||
          (bound && g_strcmp0 (bound, run->op->account_key)) ||
          !gcal_conference_store_owned_matches (self->store, run->op, &error))
        { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
    }
  if (!resource ||
      (run->cleanup_current && same_resource (run->op->previous_resource, resource)) ||
      (!run->cleanup_current && same_resource (run->op->resource, resource)))
    {
      if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
        finish_run (task, NULL);
      return;
    }
  if (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT)
    {
      /* The calendar event and conference share their lifetime. The confirmed
       * calendar deletion already removed both; never issue a second DELETE. */
      if (run->op->removing && run->op->calendar_committed)
        { if (transition (task, GCAL_CONFERENCE_OPERATION_DONE)) finish_run (task, NULL); }
      else attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  if (gcal_conference_store_is_disconnected (self->store, resource->connection_uuid))
    {
      run->op->reason = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
      if (transition (task, GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING))
        finish_run (task, NULL);
      return;
    }
  g_autoptr (GcalConferenceConnection) connection = find_connection (self, resource->connection_uuid, NULL);
  GcalConferenceProvider *provider = g_hash_table_lookup (self->providers, resource->provider_id);
  if (!provider || !connection || !gcal_conference_provider_owns_resource (provider, connection, resource))
    {
      attention (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
      return;
    }
  if (gcal_conference_provider_get_capabilities (provider) == 0)
    {
      run->op->reason = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
      if (transition (task, GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING))
        finish_run (task, NULL);
      return;
    }
  if (run->op->cleanup_only && (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) &&
      !(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK))
    { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
  if (!(gcal_conference_provider_get_capabilities (provider) & resource->capabilities & GCAL_CONFERENCE_CAPABILITY_DELETE))
    {
      if (run->op->cleanup_only) { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
      run->op->retained_space = TRUE;
      if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
        finish_run (task, NULL);
      return;
    }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING))
    return;
  /* Cleanup uses the recorded exact resource and owner, never a link/title scan.
   * A user's cancellation cannot hide the confirmed cleanup result. */
  gcal_conference_provider_delete_async (provider, connection, resource, NULL, on_cleanup, g_object_ref (task));
}
static void recover_saved_write (GTask *task);
/* #19: a native split saved, its new series still in UTC. Offline, Retry
 * puts it back once the calendar is reachable; changed since it was read,
 * Retry reads it again; not identified, Retry looks again. Until then the
 * operation stays in Needs Attention: never a silent drift. */
static void
rezone_paused (GTask *task, const GError *pending)
{
  attention (task, g_error_matches (pending, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE) ? GCAL_CONFERENCE_ERROR_REMOTE_FAILURE :
                   g_error_matches (pending, E_CLIENT_ERROR, E_CLIENT_ERROR_OUT_OF_SYNC) ? GCAL_CONFERENCE_ERROR_CONFLICT :
                   g_error_matches (pending, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) ? GCAL_CONFERENCE_ERROR_UNSUPPORTED :
                                                                                     GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
}
static void
on_rezoned (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (receipt && receipt->future_event_uid && g_strcmp0 (receipt->future_event_uid, run->op->rezone_future_uid))
    {
      g_free (run->op->rezone_future_uid);
      run->op->rezone_future_uid = g_strdup (receipt->future_event_uid);
    }
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED || receipt->future_zone_pending)
    {
      rezone_paused (task, receipt ? receipt->future_zone_pending : error);
      return;
    }
  run->op->rezone_pending = FALSE;
  g_clear_pointer (&run->op->rezone_future_uid, g_free);
  g_clear_pointer (&run->op->rezone_expected, g_free);
  if (!gcal_conference_store_save_operation (self->store, run->op, &error))
    {
      run->op->rezone_pending = TRUE;
      finish_run (task, g_steal_pointer (&error));
      return;
    }
  /* Found after a lost receipt: the split itself is still to be confirmed. */
  if (!run->op->calendar_committed) recover_saved_write (task);
  else cleanup (task);
}
/* After a lost receipt of a write that may have left a new series in UTC:
 * look for it first. Found, it is put back (or already was); found but not
 * put back, the split is known saved and waits as above; not found, the
 * write is confirmed as any other. */
static void
on_rezone_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (!receipt)
    {
      attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      return;
    }
  if (receipt->future_zone_pending && receipt->future_event_uid)
    {
      run->op->rezone_intent = FALSE;
      run->op->rezone_pending = TRUE;
      g_free (run->op->rezone_future_uid);
      run->op->rezone_future_uid = g_strdup (receipt->future_event_uid);
      rezone_paused (task, receipt->future_zone_pending);
      return;
    }
  /* A series found but not identified as the new one (#29 R1): one may be
   * left in UTC, and none is written by guess. It waits as a saved split's
   * does, so the user can keep it as it is; Retry looks again. */
  if (g_error_matches (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_EXISTS))
    {
      run->op->rezone_intent = FALSE;
      run->op->rezone_pending = TRUE;
      g_clear_pointer (&run->op->rezone_future_uid, g_free);
      rezone_paused (task, receipt->future_zone_pending);
      return;
    }
  /* The search failed: it is not known whether one is left in UTC, so the
   * intent stays for Retry. Only none found, or one back in its zone,
   * settles it. */
  if (receipt->future_zone_pending && !g_error_matches (receipt->future_zone_pending, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
      rezone_paused (task, receipt->future_zone_pending);
      return;
    }
  run->op->rezone_intent = FALSE;
  if (!gcal_conference_store_save_operation (self->store, run->op, &error))
    {
      run->op->rezone_intent = TRUE;
      finish_run (task, g_steal_pointer (&error));
      return;
    }
  recover_saved_write (task);
}
static void
rezone_check (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (ECalComponent) edit = run->op->desired_ics ? e_cal_component_new_from_string (run->op->desired_ics) : NULL;
  if (!edit)
    {
      attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
      return;
    }
  gcal_calendar_write_backend_rezone_future_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
    NULL, edit, NULL, NULL, on_rezone_checked, g_object_ref (task));
}
/* Retry of a split whose new series is still in UTC, or recovery at startup
 * when that was under way (an operation waiting in Needs Attention waits for
 * the user's Retry). */
static void
rezone_retry (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (run->op->cancel_requested)
    {
      /* The user keeps the new series as it is. A split found after a lost
       * receipt is then confirmed as any lost write is. */
      run->op->rezone_pending = FALSE;
      if (!run->op->calendar_committed) recover_saved_write (task);
      else cleanup (task);
      return;
    }
  g_autoptr (ECalComponent) edit = run->op->desired_ics ? e_cal_component_new_from_string (run->op->desired_ics) : NULL;
  if (!edit || !run->target)
    {
      attention (task, edit ? GCAL_CONFERENCE_ERROR_INELIGIBLE : GCAL_CONFERENCE_ERROR_STORAGE);
      return;
    }
  gcal_calendar_write_backend_rezone_future_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
    run->op->rezone_future_uid, edit, run->op->rezone_expected, NULL, on_rezoned, g_object_ref (task));
}
static void
on_calendar_written (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (!receipt)
    {
      run->op->rezone_intent = FALSE;
      /* #20, #22: a change to a repeating event not sent while the calendar
       * cannot reach its server. With no room made or changed for it, nothing
       * happened: the save fails, nothing stays pending, and the user saves
       * again. */
      if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE) && !run->op->remote_update_attempted &&
          (!run->op->resource || same_resource (run->op->resource, run->op->previous_resource)))
        {
          if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
            finish_run (task, g_steal_pointer (&error));
          return;
        }
      /* Rejected before dispatch; the resource stays available for retry. */
      run->op->reason = GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      if (transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
        finish_run (task, NULL);
      return;
    }
  g_free (run->op->saved_event_uid);
  run->op->saved_event_uid = g_strdup (receipt->destination_event_uid ? receipt->destination_event_uid : receipt->source_event_uid);
  if (receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED)
    {
      run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN))
        finish_run (task, NULL);
      return;
    }
  /* Keep the confirmed server UID even if the following ownership transaction
   * fails; restart recovery must query that UID rather than create again. */
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING))
    return;
  /* The split is saved, its new series still in UTC: journaled with the
   * commit, so neither a crash nor Retry can leave it there silently. */
  run->op->rezone_intent = FALSE;
  if (receipt->future_zone_pending)
    {
      run->op->rezone_pending = TRUE;
      g_free (run->op->rezone_future_uid);
      run->op->rezone_future_uid = g_strdup (receipt->future_event_uid);
      g_free (run->op->rezone_expected);
      run->op->rezone_expected = g_strdup (receipt->future_expected);
    }
  if (!gcal_conference_store_commit_saved (self->store, run->op, &error))
    {
      finish_run (task, g_steal_pointer (&error));
      return;
    }
  if (run->op->rezone_pending)
    {
      rezone_paused (task, receipt->future_zone_pending);
      return;
    }
  cleanup (task);
}
/* An owned Google Meet room that is its own calendar event: Google is told
 * of its changes through its Calendar API (#68). Any other room, a Teams
 * event's included, keeps the calendar's own write (#69). */
static gboolean
meet_event_room (const GcalConferenceResource *room)
{
  return room && (room->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) && !g_strcmp0 (room->provider_id, "meet");
}
/* #68: the whole of an owned Google Meet event, a series or not, is deleted
 * through its calendar service: Google removes the room with it and sends the
 * guests the cancellation, which a write to the calendar does not. */
static gboolean
fused_removal (SaveRun *run)
{
  GcalConferenceOperation *op = run->op;
  return op->removing && !op->preserve_ownership && op->recurrence_id && !*op->recurrence_id &&
         meet_event_room (op->previous_resource);
}
static void
on_fused_removed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_calendar_service_remove_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error))
    {
      /* The service says UNKNOWN_OUTCOME whenever Google may have deleted the
       * event: recovery asks it again. Any other refusal came first. */
      if (!error || g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME))
        {
          run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
          if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL);
          return;
        }
      /* Nothing was deleted: Retry sends it again (REMOTE_READY). */
      if (transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
        attention (task, error->domain == GCAL_CONFERENCE_ERROR ? error->code : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      return;
    }
  /* Google's receipt is the calendar's commit, journaled before ownership
   * is: recovery then finishes it, never deletes again. Its copy follows by
   * refresh. */
  run->op->calendar_committed = TRUE;
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  if (!gcal_conference_store_commit_saved (self->store, run->op, &error))
    { finish_run (task, g_steal_pointer (&error)); return; }
  ECalClient *client = gcal_calendar_get_client (run->target);
  if (client && e_client_is_online (E_CLIENT (client))) e_client_refresh (E_CLIENT (client), NULL, NULL, NULL);
  cleanup (task);
}
/* The calendar service that owns @room, bound to this calendar's account,
 * with its connection in run->connection; NULL once the user is told why. */
static GcalConferenceCalendarService *
fused_service (GTask *task, const GcalConferenceResource *room)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  if (!run->op->account_key)
    run->op->account_key = gcal_conference_manager_dup_account_key (self, run->target, NULL);
  g_autoptr (GcalConferenceConnection) connection = run->op->account_key ? find_connection (self, room->connection_uuid, run->op->account_key) : NULL;
  GcalConferenceProvider *provider = connection ? g_hash_table_lookup (self->providers, gcal_conference_connection_get_provider (connection)) : NULL;
  g_autofree char *bound = connection ? gcal_conference_store_dup_workstation_account (self->store, room->connection_uuid, &error) : NULL;
  if (!provider || !GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider) || !gcal_conference_provider_owns_resource (provider, connection, room))
    { attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED); return NULL; }
  if (error || g_strcmp0 (bound, run->op->account_key))
    { attention (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH); return NULL; }
  g_free (run->op->connection_uuid);
  run->op->connection_uuid = g_strdup (room->connection_uuid);
  g_set_object (&run->connection, connection);
  return GCAL_CONFERENCE_CALENDAR_SERVICE (provider);
}
/* Idempotent: the service deletes only an event it still finds, and one
 * already gone counts as deleted, so Retry never cancels twice. */
static void
begin_fused_remove (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  const GcalConferenceResource *room = run->op->previous_resource;
  GcalConferenceCalendarService *service = fused_service (task, room);
  if (!service || !transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_remove_async (service, run->connection, run->op->account_key,
    gcal_calendar_get_source (run->target), room, NULL, on_fused_removed, g_object_ref (task));
}
/* #68: a meeting of a series removed alone (This Event), or with the ones
 * after it (This and Future), when it has no room of its own and the
 * series' room is the series' own Google event: Google must be told, so the
 * guests are. Sets @room to that room, or NULL for a calendar write. */
static gboolean
series_event_room (GcalConferenceManager *self, GcalConferenceOperation *op, GcalConferenceResource **room, GError **error)
{
  *room = NULL;
  if (!op->removing || !op->recurrence_id || !*op->recurrence_id ||
      (op->mod != GCAL_RECURRENCE_MOD_THIS_ONLY && op->mod != GCAL_RECURRENCE_MOD_THIS_AND_FUTURE))
    return TRUE;
  g_autoptr (GcalConferenceResource) own = gcal_conference_store_lookup_owned (self->store, op->source_uid, op->event_uid, op->recurrence_id, NULL, error);
  if (error && *error) return FALSE;
  /* A meeting with a room of its own is decided by that room. */
  if (own) return TRUE;
  g_autoptr (GcalConferenceResource) series = gcal_conference_store_lookup_owned (self->store, op->source_uid, op->event_uid, "", NULL, error);
  if (error && *error) return FALSE;
  if (meet_event_room (series))
    *room = g_steal_pointer (&series);
  return TRUE;
}
static char *removed_occurrence (SaveRun *run);
static gboolean prepare_fused_snapshots (GcalEvent *desired, GcalEvent *before);
static ICalTimezone *
removal_resolve_zone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  ECalClient *client = data;
  ICalTimezone *zone = i_cal_timezone_get_builtin_timezone (tzid);
  if (!zone) zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
  if (!zone && client) zone = e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (client), tzid);
  return zone;
}
/* Google's receipt is the calendar's commit; nothing of the room changes. */
static void
fused_partial_committed (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_store_commit_saved (self->store, run->op, &error))
    { finish_run (task, g_steal_pointer (&error)); return; }
  ECalClient *client = gcal_calendar_get_client (run->target);
  if (client && e_client_is_online (E_CLIENT (client))) e_client_refresh (E_CLIENT (client), NULL, NULL, NULL);
  cleanup (task);
}
static void
on_fused_shortened (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  if (!receipt)
    {
      if (!error || g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME))
        {
          run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
          if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL);
          return;
        }
      GcalConferenceError reason = error->domain == GCAL_CONFERENCE_ERROR ? error->code :
        g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      if (transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) attention (task, reason);
      return;
    }
  g_autoptr (GcalConferenceResource) room = NULL;
  if (!series_event_room (self, run->op, &room, NULL) || !room ||
      g_strcmp0 (receipt->event_uid, run->op->event_uid) || !same_resource (receipt->resource, room))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  fused_partial_committed (task);
}
/* This and Future: the series ends just before the removed meeting, as a
 * split would end its past (gcal_conference_series_split_new). Idempotent:
 * a series the calendar already shows ending there is done, and the service
 * confirms a rule Google already holds without sending it again. */
static void
on_fused_series_read (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  GcalConferenceError unread = components ? GCAL_CONFERENCE_ERROR_STORAGE : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
  ECalClient *client = gcal_calendar_get_client (run->target);
  ECalComponent *master = NULL;
  for (GSList *l = components; l && !master; l = l->next)
    if (!e_cal_component_is_instance (l->data)) master = l->data;
  g_autofree char *occurrence = removed_occurrence (run);
  g_autoptr (ICalTime) at = occurrence ? i_cal_time_new_from_string (occurrence) : NULL;
  g_autofree char *left = master && at ? gcal_conference_series_split_meetings_from (master, at, removal_resolve_zone, client) : NULL;
  if (!left)
    { g_slist_free_full (components, g_object_unref); attention (task, unread); return; }
  if (!*left)
    {
      g_slist_free_full (components, g_object_unref);
      fused_partial_committed (task);
      return;
    }
  g_autoptr (ECalComponent) selected = e_cal_component_new_from_string (run->op->before_ics);
  g_autoptr (GcalConferenceSeriesSplit) plan = selected ? gcal_conference_series_split_new (components, selected, selected, "removed-meetings@gnome-calendar",
    removal_resolve_zone, client, client ? e_cal_client_get_default_timezone (client) : NULL, &error) : NULL;
  g_slist_free_full (components, g_object_unref);
  if (!plan || plan->whole_series || !plan->past || !plan->past->len || !plan->source_before || !plan->source_before->len)
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  g_autoptr (GcalConferenceResource) room = NULL;
  if (!series_event_room (g_task_get_source_object (task), run->op, &room, NULL) || !room)
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  GcalConferenceCalendarService *service = fused_service (task, room);
  if (!service) return;
  g_autoptr (ECalComponent) shortened = e_cal_component_clone (g_ptr_array_index (plan->past, 0));
  g_autoptr (ECalComponent) stored = e_cal_component_clone (g_ptr_array_index (plan->source_before, 0));
  g_autoptr (GcalEvent) payload = gcal_event_new (run->target, shortened, NULL);
  g_autoptr (GcalEvent) before = gcal_event_new (run->target, stored, NULL);
  if (!payload || !before) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  if (!gcal_conference_event_prepare_replacement (payload, room->join_uri, &error) ||
      !gcal_conference_event_prepare_replacement (before, room->join_uri, &error))
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  if (!prepare_fused_snapshots (payload, before)) { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_save_async (service, run->connection, run->op->account_key, gcal_calendar_get_source (run->target),
    gcal_event_get_component (payload), gcal_event_get_component (before), room, run->op->uuid, NULL, on_fused_shortened, g_object_ref (task));
}
static void
begin_fused_partial_removal (GTask *task, GcalConferenceResource *room)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (run->op->mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)
    {
      gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
                                                       run->op->event_uid, NULL, on_fused_series_read, g_object_ref (task));
      return;
    }
  /* This Event: Google's own occurrence is cancelled, which tells the guests. */
  g_autofree char *occurrence = removed_occurrence (run);
  if (!occurrence) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  GcalConferenceCalendarService *service = fused_service (task, room);
  if (!service || !transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_cancel_occurrence_async (service, run->connection, run->op->account_key,
    gcal_calendar_get_source (run->target), room, occurrence, NULL, on_fused_removed, g_object_ref (task));
}
static void
write_calendar (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GcalCalendar) source = NULL;
  g_autoptr (ECalComponent) snapshot = NULL;
  if (cancel_requested (task))
    {
      run->op->cancel_requested = TRUE;
      if (run->op->remote_update_attempted)
        {
          attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
          return;
        }
      run->cleanup_current = run->op->resource &&
                             !same_resource (run->op->resource, run->op->previous_resource);
      if (run->cleanup_current)
        cleanup (task);
      else if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
        finish_run (task, NULL);
      return;
    }
  if (!still_eligible (task))
    return;
  if (fused_removal (run))
    {
      begin_fused_remove (task);
      return;
    }
  {
    g_autoptr (GcalConferenceResource) series = NULL;
    g_autoptr (GError) owned_error = NULL;
    if (!series_event_room (self, run->op, &series, &owned_error))
      {
        attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
        return;
      }
    if (series)
      {
        begin_fused_partial_removal (task, series);
        return;
      }
  }
  source = find_calendar (self, run->op->source_uid);
  if (!source)
    {
      attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      return;
    }
  snapshot = e_cal_component_new_from_string (run->op->desired_ics);
  if (!snapshot)
    {
      attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
      return;
    }
  /* Journaled with the write: if its receipt is lost, recovery first looks
   * for a new series left in UTC (#19). */
  run->op->rezone_intent = run->op->write_kind == GCAL_CALENDAR_WRITE_UPDATE &&
                           gcal_calendar_write_backend_may_rezone (source, snapshot, run->op->mod);
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING))
    return;
  /* A change to a server calendar's repeating event is never queued by EDS
   * (#20, #22). */
  g_autoptr (ECalComponent) before = run->op->before_ics ? e_cal_component_new_from_string (run->op->before_ics) : NULL;
  (gcal_calendar_write_backend_needs_online (run->op->write_kind, before, snapshot) ? gcal_calendar_write_backend_run_online_async : gcal_calendar_write_backend_run_async) (gcal_manager_get_write_backend (self->calendar_manager), run->op->write_kind,
                                         source, run->op->write_kind == GCAL_CALENDAR_WRITE_MOVE ? gcal_calendar_get_source (run->target) : NULL,
                                         snapshot, run->op->mod, NULL, on_calendar_written, g_object_ref (task));
}
static void
on_revision_rechecked (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  ICalComponent *component = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  g_autofree char *current = component ? component_string (component) : NULL;
  g_clear_object (&component);
  if (!current || g_strcmp0 (current, run->op->before_ics))
    {
      attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  write_calendar (task);
}
static void
recheck_then_write (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (!run->op->before_ics)
    {
      write_calendar (task);
      return;
    }
  g_autoptr (GcalCalendar) calendar = find_calendar (self, run->op->source_uid);
  if (!calendar)
    {
      attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      return;
    }
  gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (self->calendar_manager), calendar,
                                            run->op->event_uid, *run->op->recurrence_id ? run->op->recurrence_id : NULL, NULL,
                                            on_revision_rechecked, g_object_ref (task));
}
static void
on_created (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  GcalConferenceResource *resource = gcal_conference_provider_create_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  if (!resource)
    {
      if (error && error->domain == GCAL_CONFERENCE_ERROR &&
          (error->code == GCAL_CONFERENCE_ERROR_AUTH_REQUIRED || error->code == GCAL_CONFERENCE_ERROR_INELIGIBLE ||
           error->code == GCAL_CONFERENCE_ERROR_UNSUPPORTED || error->code == GCAL_CONFERENCE_ERROR_REMOTE_FAILURE))
        {
          /* Provider contract: these are confirmed rejections. An adapter must
           * use UNKNOWN_OUTCOME whenever the request may have created a resource.
           * The check behind it (#59) is journaled with the same transition and
           * returned beside the error; it changes nothing else. */
          run->op->reason = error->code;
          run->op->refusal = gcal_conference_result_get_refusal (result, error);
          if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
            {
              run->refusal = run->op->refusal;
              finish_run (task, g_steal_pointer (&error));
            }
          return;
        }
      run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      if (transition (task, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN))
        finish_run (task, NULL);
      return;
    }
  if (!gcal_conference_provider_owns_resource (run->provider, run->connection, resource))
    {
      gcal_conference_resource_free (resource);
      attention (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
      return;
    }
  /* Capabilities describe this resource. The adapter decides SERIES_LINK per
   * meeting (a single Zoom meeting is not a reusable link); the rest come from
   * the provider so adapters that do not set flags still get CREATE/DELETE. */
  resource->capabilities =
    (gcal_conference_provider_get_capabilities (run->provider) & ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) |
    (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  run->op->resource = resource;
  /* Persist the exact ID before touching EDS or trying cleanup. */
  if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
    return;
  if (cancel_requested (task))
    {
      run->op->cancel_requested = TRUE;
      run->cleanup_current = TRUE;
      cleanup (task);
      return;
    }
  if (!gcal_conference_event_apply (run->edited, resource, &error))
    {
      attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  g_free (run->op->desired_ics);
  run->op->desired_ics = event_string (run->edited);
  if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
    return;
  recheck_then_write (task);
}
static void
on_remote_updated (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  GcalConferenceResource *resource = gcal_conference_provider_update_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  if (!resource)
    {
      if (error && error->domain == GCAL_CONFERENCE_ERROR &&
          (error->code == GCAL_CONFERENCE_ERROR_AUTH_REQUIRED || error->code == GCAL_CONFERENCE_ERROR_INELIGIBLE ||
           error->code == GCAL_CONFERENCE_ERROR_UNSUPPORTED || error->code == GCAL_CONFERENCE_ERROR_REMOTE_FAILURE ||
           error->code == GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH))
        {
          /* Confirmed pre-flight refusal: the remote meeting was not mutated. */
          GcalConferenceRefusal refusal = gcal_conference_result_get_refusal (result, error);
          run->op->remote_update_attempted = FALSE;
          if (run->first_attempt)
            {
              run->op->reason = error->code;
              run->op->refusal = refusal;
              if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
                {
                  run->refusal = run->op->refusal;
                  finish_run (task, g_steal_pointer (&error));
                }
              return;
            }
          if (transition (task, GCAL_CONFERENCE_OPERATION_PREPARED))
            stop_for_user (task, error->code, refusal, 0, 0);
          return;
        }
      attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      return;
    }
  if (!same_resource (resource, run->op->resource) ||
      !gcal_conference_provider_owns_resource (run->provider, run->connection, resource))
    {
      g_clear_pointer (&resource, gcal_conference_resource_free);
      attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      return;
    }
  run->op->remote_updated = TRUE;
  /* Keep both desired and original event snapshots until EDS confirms the
   * corresponding write. Cancellation after update must not hide divergence. */
  if (!gcal_conference_event_remove (run->edited, run->op->resource, &error) ||
      !gcal_conference_event_apply (run->edited, resource, &error))
    {
      gcal_conference_resource_free (resource);
      attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  g_clear_pointer (&run->op->resource, gcal_conference_resource_free);
  run->op->resource = resource;
  g_free (run->op->desired_ics);
  run->op->desired_ics = event_string (run->edited);
  if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
    return;
  if (cancel_requested (task))
    {
      attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  recheck_then_write (task);
}

static void
on_fused_saved (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  if (!receipt)
    {
      gboolean unknown = !error || error->domain != GCAL_CONFERENCE_ERROR || error->code == GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      if (!unknown && run->first_attempt)
        {
          /* The adapter answers UNKNOWN_OUTCOME whenever its request may have
           * reached the calendar; any other refusal changed nothing, as when
           * it refuses the event before sending anything. On a save's first
           * attempt nothing was sent before either, so the save ends here,
           * refused, and the editor says why, the user's changes still in it
           * (#77), as a split's first write does (#67). Journaled as a refused
           * Zoom create is: DONE with the reason, a row every build reads. A
           * retry may follow an earlier request that did reach the calendar,
           * so it still stops for the user. */
          run->op->reason = error->code;
          run->op->refusal = gcal_conference_result_get_refusal (result, error);
          if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
            {
              run->refusal = run->op->refusal;
              finish_run (task, g_steal_pointer (&error));
            }
          return;
        }
      if (unknown)
        {
          run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
          if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN))
            finish_run (task, NULL);
        }
      else
        {
          GcalConferenceRefusal refusal = gcal_conference_result_get_refusal (result, error);
          if (transition (task, GCAL_CONFERENCE_OPERATION_PREPARED))
            stop_for_user (task, error->code, refusal, 0, 0);
        }
      return;
    }
  if (!receipt->event_uid || !*receipt->event_uid || !gcal_conference_provider_owns_resource (run->provider, run->connection, receipt->resource))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  g_free (run->op->saved_event_uid);
  run->op->saved_event_uid = g_strdup (receipt->event_uid);
  g_clear_pointer (&run->op->resource, gcal_conference_resource_free);
  run->op->resource = gcal_conference_resource_copy (receipt->resource);
  run->op->calendar_committed = TRUE;
  e_cal_component_set_uid (gcal_event_get_component (run->edited), receipt->event_uid);
  if (!gcal_conference_event_apply (run->edited, run->op->resource, &error))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  g_free (run->op->desired_ics);
  run->op->desired_ics = event_string (run->edited);
  /* Persist receipt before ownership commit. This is already the provider's
   * confirmed calendar write, including the one invitation; never EDS-write it. */
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  if (!gcal_conference_store_commit_saved (self->store, run->op, &error))
    { finish_run (task, g_steal_pointer (&error)); return; }
  ECalClient *client = gcal_calendar_get_client (run->target);
  if (client && e_client_is_online (E_CLIENT (client))) e_client_refresh (E_CLIENT (client), NULL, NULL, NULL);
  cleanup (task);
}
static void
strip_property_kind (icalcomponent *component, icalproperty_kind kind)
{
  icalproperty *property;
  while ((property = icalcomponent_get_first_property (component, kind)))
    { icalcomponent_remove_property (component, property); icalproperty_free (property); }
}
static void
strip_x_property (icalcomponent *component, const char *name)
{
  icalproperty *property = icalcomponent_get_first_property (component, ICAL_X_PROPERTY);
  while (property)
    {
      icalproperty *next = icalcomponent_get_next_property (component, ICAL_X_PROPERTY);
      const char *x_name = icalproperty_get_x_name (property);
      /* Property names are case-insensitive (RFC 5545, 3.1). */
      if (x_name && g_ascii_strcasecmp (x_name, name) == 0)
        { icalcomponent_remove_property (component, property); icalproperty_free (property); }
      property = next;
    }
}
static gboolean
prepare_fused_snapshots (GcalEvent *desired, GcalEvent *before)
{
  icalcomponent *d = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (desired))));
  icalcomponent *b = before ? i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (before)))) : NULL;
  /* Organizer authority was checked against the connected calendar in
   * start_checks; the Calendar API independently verifies its actual owner.
   * It assigns organizer itself. Never synthesize a delegated organizer. */
  strip_property_kind (d, ICAL_ORGANIZER_PROPERTY);
  if (b) strip_property_kind (b, ICAL_ORGANIZER_PROPERTY);
  icalproperty *status = icalcomponent_get_first_property (d, ICAL_STATUS_PROPERTY);
  if (status && icalproperty_get_status (status) == ICAL_STATUS_CONFIRMED)
    {
      if (b)
        {
          icalproperty *old = icalcomponent_get_first_property (b, ICAL_STATUS_PROPERTY);
          if (!old || icalproperty_get_status (old) != ICAL_STATUS_CONFIRMED) return FALSE;
          strip_property_kind (b, ICAL_STATUS_PROPERTY);
        }
      strip_property_kind (d, ICAL_STATUS_PROPERTY);
    }
  /* Google shows a Meet event's room to CalDAV as X-GOOGLE-CONFERENCE, its
   * own field. An insert asks for a room of its own: the future half of a
   * split Meet series never carries the past half's link (#65). */
  if (!b)
    {
      strip_x_property (d, "X-GOOGLE-CONFERENCE");
      return TRUE;
    }
  /* PATCH leaves unknown server fields untouched. Strip only unchanged X
   * properties from both disposable projections, never from the user's event.
   * A changed/removed custom field still fails before any network mutation. */
  icalproperty *p = icalcomponent_get_first_property (d, ICAL_X_PROPERTY);
  while (p)
    {
      icalproperty *next = icalcomponent_get_next_property (d, ICAL_X_PROPERTY);
      g_autofree char *text = icalproperty_as_ical_string_r (p);
      icalproperty *match = NULL;
      for (icalproperty *old = icalcomponent_get_first_property (b, ICAL_X_PROPERTY); old; old = icalcomponent_get_next_property (b, ICAL_X_PROPERTY))
        {
          g_autofree char *old_text = icalproperty_as_ical_string_r (old);
          if (g_strcmp0 (text, old_text) == 0) { match = old; break; }
        }
      if (!match) return FALSE;
      icalcomponent_remove_property (d, p); icalproperty_free (p);
      icalcomponent_remove_property (b, match); icalproperty_free (match);
      p = next;
    }
  return icalcomponent_get_first_property (b, ICAL_X_PROPERTY) == NULL;
}
static void
begin_fused_save (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GcalEvent) payload = gcal_event_new_from_event (run->edited);
  g_autoptr (GcalEvent) before = run->original ? gcal_event_new_from_event (run->original) : NULL;
  g_autoptr (GError) error = NULL;
  if (run->op->previous_resource)
    {
      if (!gcal_conference_event_prepare_replacement (payload, run->op->previous_resource->join_uri, &error) ||
          (before && !gcal_conference_event_prepare_replacement (before, run->op->previous_resource->join_uri, &error)))
        { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
    }
  if (!prepare_fused_snapshots (payload, before))
    { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_save_async (GCAL_CONFERENCE_CALENDAR_SERVICE (run->provider), run->connection, run->op->account_key,
    gcal_calendar_get_source (run->target), gcal_event_get_component (payload), before ? gcal_event_get_component (before) : NULL,
    run->op->resource, run->op->uuid, NULL, on_fused_saved, g_object_ref (task));
}
static void
begin_remote (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  if (!still_eligible (task))
    return;
  if (cancel_requested (task))
    {
      run->op->cancel_requested = TRUE;
      write_calendar (task); /* Cancellation cleans only a newly recorded resource. */
      return;
    }
  if (run->retry_write_only)
    {
      recheck_then_write (task);
      return;
    }
  if (run->provider && GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider) && !run->op->removing)
    { begin_fused_save (task); return; }
  if (run->choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION && !run->op->resource)
    {
      g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (run->op->uuid,
                                                                               gcal_event_get_summary (run->edited), gcal_event_get_date_start (run->edited),
                                                                               gcal_event_get_date_end (run->edited), g_time_zone_get_identifier (g_date_time_get_timezone (gcal_event_get_date_start (run->edited))),
                                                                               e_cal_component_has_recurrences (gcal_event_get_component (run->edited)));
      /* A new attempt: an earlier refusal no longer explains anything (#59). */
      run->op->refusal = GCAL_CONFERENCE_REFUSAL_NONE;
      if (!transition (task, GCAL_CONFERENCE_OPERATION_CREATING))
        return;
      gcal_conference_provider_create_async (run->provider, run->connection, request, NULL, on_created, g_object_ref (task));
    }
  else if (run->original && run->op->resource && !run->op->removing && !run->op->preserve_ownership &&
           run->provider && (gcal_conference_provider_get_capabilities (run->provider) & GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE) &&
           (!gcal_event_schedule_equal (run->original, run->edited) ||
            g_strcmp0 (gcal_event_get_summary (run->original), gcal_event_get_summary (run->edited))))
    {
      g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (run->op->uuid,
                                                                               gcal_event_get_summary (run->edited), gcal_event_get_date_start (run->edited),
                                                                               gcal_event_get_date_end (run->edited), g_time_zone_get_identifier (g_date_time_get_timezone (gcal_event_get_date_start (run->edited))),
                                                                               e_cal_component_has_recurrences (gcal_event_get_component (run->edited)));
      /* #24: a change the calendar write will refuse while it cannot reach
       * its server (#20, #22) must not move the room first: refused up front,
       * the same way, with nothing changed. Decided on the snapshots
       * write_calendar sends, so the two cannot disagree. EDS can still go
       * offline after this check and before the write: the room is then
       * updated and the operation waits for Retry (REMOTE_READY), the window
       * run_online_async documents. */
      g_autoptr (ECalComponent) before = run->op->before_ics ? e_cal_component_new_from_string (run->op->before_ics) : NULL;
      g_autoptr (ECalComponent) desired = run->op->desired_ics ? e_cal_component_new_from_string (run->op->desired_ics) : NULL;
      if (desired && gcal_calendar_write_backend_needs_online (run->op->write_kind, before, desired))
        {
          GcalConferenceManager *self = g_task_get_source_object (task);
          g_autoptr (GcalCalendar) calendar = find_calendar (self, run->op->source_uid);
          g_autoptr (GError) error = NULL;
          if (!calendar)
            {
              attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
              return;
            }
          GcalCalendarWriteBackend *backend = gcal_manager_get_write_backend (self->calendar_manager);
          /* A move to another calendar writes both (#26). */
          if (!gcal_calendar_write_backend_can_send_now (backend, calendar, &error) ||
              (run->op->write_kind == GCAL_CALENDAR_WRITE_MOVE && run->target && run->target != calendar &&
               !gcal_calendar_write_backend_can_send_now (backend, run->target, &error)))
            {
              run->op->rezone_intent = FALSE;
              if (transition (task, GCAL_CONFERENCE_OPERATION_DONE))
                finish_run (task, g_steal_pointer (&error));
              return;
            }
        }
      run->op->remote_update_attempted = TRUE;
      if (!transition (task, GCAL_CONFERENCE_OPERATION_CREATING))
        return;
      gcal_conference_provider_update_async (run->provider, run->connection, request, run->op->resource,
                                             NULL, on_remote_updated, g_object_ref (task));
    }
  else
    recheck_then_write (task);
}
static void
on_initial_revision (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  ICalComponent *component = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  g_autofree char *current = component ? component_string (component) : NULL;
  g_clear_object (&component);
  if (!current || g_strcmp0 (current, run->op->before_ics))
    {
      attention (task, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  begin_remote (task);
}
static void
start_revision_check (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (run->op->split_series)
    { split_drive (task); return; }
  if (run->original)
    {
      g_autoptr (GcalCalendar) source = find_calendar (self, run->op->source_uid);
      if (!source)
        {
          attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
          return;
        }
      gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (self->calendar_manager), source,
                                                run->op->event_uid, *run->op->recurrence_id ? run->op->recurrence_id : NULL, NULL,
                                                on_initial_revision, g_object_ref (task));
    }
  else
    begin_remote (task);
}
static void
on_calendar_identity (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *email = NULL;
  GcalEventOrganizer *organizer = gcal_event_get_organizer (run->original ? run->original : run->edited);
  if (run->op->split_series && !organizer) organizer = gcal_event_get_organizer (run->edited);
  const char *uri = organizer ? gcal_event_organizer_get_uri (organizer) : NULL;
  const char *sent_by = organizer ? gcal_event_organizer_get_sent_by (organizer) : NULL;
  if (!e_client_get_backend_property_finish (E_CLIENT (source), result, &email, &error) ||
      !email || !*email || !uri || !e_cal_util_email_addresses_equal (email, uri) || (sent_by && *sent_by))
    {
      attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      return;
    }
  start_revision_check (task);
}
static void
start_checks (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalEvent *event = run->original ? run->original : run->edited;
  if (run->op->split_series && !gcal_event_get_organizer (event) && gcal_event_get_organizer (run->edited)) event = run->edited;
  gboolean manages_remote = run->op->split_series || run->connection || run->op->resource || run->op->previous_resource;
  if (manages_remote && gcal_event_get_organizer (event))
    {
      ECalClient *client = gcal_calendar_get_client (run->target);
      if (!client)
        {
          attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE);
          return;
        }
      e_client_get_backend_property (E_CLIENT (client), E_CAL_BACKEND_PROPERTY_CAL_EMAIL_ADDRESS,
                                     NULL, on_calendar_identity, g_object_ref (task));
    }
  else
    start_revision_check (task);
}

static void
reject_save (GTask *task, GcalConferenceError reason, const char *message)
{
  g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, reason, "%s", message);
}
static gboolean
operation_overlaps_event (GcalConferenceOperation *op, const char *source_uid, const char *uid, const char *rid, GcalRecurrenceModType mod)
{
  if (op->state == GCAL_CONFERENCE_OPERATION_DONE)
    return FALSE;
  gboolean original = g_strcmp0 (op->source_uid, source_uid) == 0 && g_strcmp0 (op->event_uid, uid) == 0;
  gboolean destination = op->target_uid && g_strcmp0 (op->target_uid, source_uid) == 0 &&
                         (g_strcmp0 (op->event_uid, uid) == 0 || (op->saved_event_uid && g_strcmp0 (op->saved_event_uid, uid) == 0));
  if (!original && !destination)
    return FALSE;
  /* A master change or whole-series operation overlaps every occurrence. Two
   * independent occurrence-only calendar changes keep their separate keys. */
  return mod == GCAL_RECURRENCE_MOD_ALL || op->mod == GCAL_RECURRENCE_MOD_ALL ||
         !rid || !*rid || !op->recurrence_id || !*op->recurrence_id || g_strcmp0 (op->recurrence_id, rid) == 0;
}
static gboolean
has_running_event_operation (GcalConferenceManager *self, const char *source, const char *uid, const char *rid, GcalRecurrenceModType mod, GTask *ignore)
{
  GHashTableIter iter;
  gpointer val;
  g_hash_table_iter_init (&iter, self->running);
  while (g_hash_table_iter_next (&iter, NULL, &val))
    {
      GTask *running = val;
      if (running == ignore)
        continue;
      SaveRun *run = g_task_get_task_data (running);
      if (run && run->op && operation_overlaps_event (run->op, source, uid, rid, mod))
        return TRUE;
    }
  return FALSE;
}
static gboolean
has_pending_event_operation (GcalConferenceManager *self, GcalEvent *event, GcalRecurrenceModType mod)
{
  const char *source = e_source_get_uid (gcal_calendar_get_source (gcal_event_get_calendar (event)));
  const char *uid = e_cal_component_get_uid (gcal_event_get_component (event));
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (event));
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (G_LIST_MODEL (self->pending), i);
      if (operation_overlaps_event (op, source, uid, rid, mod))
        return TRUE;
    }
  return FALSE;
}
/* Explicit future-series execution. The immutable journal contains the entire
 * UID set and every action; transient state only holds read results. */
static void
split_zone_free (gpointer zone)
{
  icaltimezone_free (zone, 1);
}
static SplitRun *
split_run_new (SaveRun *run)
{
  SplitRun *split = g_new0 (SplitRun, 1);
  split->zones = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, split_zone_free);
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  split->client = client ? g_object_ref (client) : NULL;
  return split;
}
/* Journal a copy named exactly as the events name it, so the store resolves
 * the journal's own RIDs by that TZID. */
static void
split_keep_zone (SplitRun *split, const char *tzid, icalcomponent *vtimezone)
{
  if (g_hash_table_contains (split->zones, tzid)) return;
  icalcomponent *definition = icalcomponent_new_clone (vtimezone);
  icalproperty *name = icalcomponent_get_first_property (definition, ICAL_TZID_PROPERTY);
  if (name) icalproperty_set_tzid (name, tzid);
  else icalcomponent_add_property (definition, icalproperty_new_tzid (tzid));
  icaltimezone *copy = icaltimezone_new ();
  if (!icaltimezone_set_component (copy, definition)) { icalcomponent_free (definition); icaltimezone_free (copy, 1); return; }
  g_hash_table_insert (split->zones, g_strdup (tzid), copy);
}
/* Zones libical knows by name, then the ones journaled with this plan, then
 * libical's prefixed identifiers and the calendar's own VTIMEZONE from the
 * client cache (never a blocking lookup). Any zone not known by its plain
 * name is journaled, so the plan carries its definition. */
static icaltimezone *
split_zone (SplitRun *split, const char *tzid)
{
  if (!tzid || !*tzid) return NULL;
  icaltimezone *zone = icaltimezone_get_builtin_timezone (tzid);
  if (zone) return zone;
  if ((zone = g_hash_table_lookup (split->zones, tzid))) return zone;
  icaltimezone *builtin = icaltimezone_get_builtin_timezone_from_tzid (tzid);
  ICalTimezone *cached = !builtin && split->client ? e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (split->client), tzid) : NULL;
  icalcomponent *vtimezone = builtin ? icaltimezone_get_component (builtin) :
    cached ? icaltimezone_get_component (i_cal_object_get_native (I_CAL_OBJECT (cached))) : NULL;
  if (vtimezone) split_keep_zone (split, tzid, vtimezone);
  return g_hash_table_lookup (split->zones, tzid);
}
/* The planner's resolver: the same zones, as libical-glib objects. */
static ICalTimezone *
split_resolve_zone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  SplitRun *split = data;
  ICalTimezone *zone = i_cal_timezone_get_builtin_timezone (tzid);
  if (!zone) zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
  if (!zone && split->client) zone = e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (split->client), tzid);
  /* The journal resolves its RIDs itself; split_set_string() records every
   * zone the planned events name. */
  return zone;
}
static gboolean
split_collect_zones (SplitRun *split, GPtrArray *components)
{
  for (guint i = 0; i < components->len; i++)
    {
      icalcomponent *ical = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (g_ptr_array_index (components, i))));
      for (icalproperty *property = icalcomponent_get_first_property (ical, ICAL_ANY_PROPERTY); property;
           property = icalcomponent_get_next_property (ical, ICAL_ANY_PROPERTY))
        {
          icalparameter *parameter = icalproperty_get_first_parameter (property, ICAL_TZID_PARAMETER);
          const char *tzid = parameter ? icalparameter_get_tzid (parameter) : NULL;
          if (tzid && g_strcmp0 (tzid, "UTC") && !split_zone (split, tzid)) return FALSE;
        }
    }
  return TRUE;
}
/* @value of @property in UTC (or a date), or NULL when its zone is unknown. */
static char *
split_utc (SplitRun *split, icalproperty *property, struct icaltimetype value)
{
  if (!value.is_date && !icaltime_is_utc (value))
    {
      icalparameter *parameter = icalproperty_get_first_parameter (property, ICAL_TZID_PARAMETER);
      icaltimezone *zone = parameter ? split_zone (split, icalparameter_get_tzid (parameter)) : NULL;
      if (!zone) return NULL;
      value.zone = zone;
      value = icaltime_convert_to_zone (value, icaltimezone_get_utc_timezone ());
    }
  return icaltime_as_ical_string_r (value);
}
static char *
split_rid (SplitRun *split, ECalComponent *component)
{
  icalcomponent *ical = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (component)));
  icalproperty *property = icalcomponent_get_first_property (ical, ICAL_RECURRENCEID_PROPERTY);
  if (!property) return g_strdup ("");
  return split_utc (split, property, icalproperty_get_recurrenceid (property));
}
/* A complete UID set, preceded by the definition of every zone it uses that
 * libical does not know by name, so the journal resolves its own RIDs. */
static char *
split_set_string (SplitRun *split, GPtrArray *components)
{
  if (!split_collect_zones (split, components)) return NULL;
  icalcomponent *root = icalcomponent_new_vcalendar ();
  icalcomponent_add_property (root, icalproperty_new_version ("2.0"));
  g_autoptr (GList) tzids = g_list_sort (g_hash_table_get_keys (split->zones), (GCompareFunc) g_strcmp0);
  for (GList *l = tzids; l; l = l->next)
    icalcomponent_add_component (root, icalcomponent_new_clone (icaltimezone_get_component (g_hash_table_lookup (split->zones, l->data))));
  for (guint i = 0; i < components->len; i++)
    {
      ECalComponent *component = g_ptr_array_index (components, i);
      icalcomponent_add_component (root, icalcomponent_new_clone (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (component)))));
    }
  char *text = icalcomponent_as_ical_string_r (root);
  icalcomponent_free (root);
  return text;
}
static GPtrArray *
split_parse_set (SplitRun *split, const char *text)
{
  GPtrArray *components = g_ptr_array_new_with_free_func (g_object_unref);
  icalcomponent *root = text ? icalparser_parse_string (text) : NULL;
  if (!root) { g_ptr_array_unref (components); return NULL; }
  for (icalcomponent *zone = icalcomponent_get_first_component (root, ICAL_VTIMEZONE_COMPONENT); zone;
       zone = icalcomponent_get_next_component (root, ICAL_VTIMEZONE_COMPONENT))
    {
      icalproperty *tzid = icalcomponent_get_first_property (zone, ICAL_TZID_PROPERTY);
      if (tzid && icalproperty_get_tzid (tzid)) split_keep_zone (split, icalproperty_get_tzid (tzid), zone);
    }
  for (icalcomponent *event = icalcomponent_get_first_component (root, ICAL_VEVENT_COMPONENT); event;
       event = icalcomponent_get_next_component (root, ICAL_VEVENT_COMPONENT))
    {
      g_autofree char *ics = icalcomponent_as_ical_string_r (event);
      ECalComponent *component = e_cal_component_new_from_string (ics);
      if (!component) { icalcomponent_free (root); g_ptr_array_unref (components); return NULL; }
      if (!e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (component)))
        g_ptr_array_insert (components, 0, component);
      else g_ptr_array_add (components, component);
    }
  icalcomponent_free (root);
  return components;
}
static GHashTable *
split_map (SplitRun *split, const GSList *components)
{
  GHashTable *map = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  for (const GSList *l = components; l; l = l->next)
    {
      g_autofree char *rid = split_rid (split, l->data);
      if (!rid || g_hash_table_contains (map, rid)) { g_hash_table_unref (map); return NULL; }
      g_hash_table_insert (map, g_steal_pointer (&rid), component_string (e_cal_component_get_icalcomponent (l->data)));
    }
  return map;
}
static GHashTable *
split_array_map (SplitRun *split, GPtrArray *components)
{
  GSList *list = NULL;
  for (guint i = 0; i < components->len; i++) list = g_slist_prepend (list, g_ptr_array_index (components, i));
  GHashTable *map = split_map (split, list);
  g_slist_free (list);
  return map;
}
static char *
split_rebased_snapshot (GcalConferenceOperation *op, const char *text, gboolean future)
{
  if (!text || !*text) return g_strdup ("");
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (text);
  if (!component) return NULL;
  if (future && op->saved_event_uid) e_cal_component_set_uid (component, op->saved_event_uid);
  return component_string (e_cal_component_get_icalcomponent (component));
}
static gboolean
split_action_add (SplitRun *split, GVariantBuilder *actions, const char *branch, guint kind, ECalComponent *before,
                  ECalComponent *desired, gboolean calendar_bound)
{
  ECalComponent *target = desired ? desired : before;
  g_autofree char *rid = split_rid (split, target);
  if (!rid)
    return FALSE;
  g_autofree char *old = before ? component_string (e_cal_component_get_icalcomponent (before)) : g_strdup ("");
  g_autofree char *next = desired ? component_string (e_cal_component_get_icalcomponent (desired)) : g_strdup ("");
  guint mod = *rid ? (kind == GCAL_CALENDAR_WRITE_REMOVE ? GCAL_RECURRENCE_MOD_ONLY_THIS_STORED : GCAL_RECURRENCE_MOD_THIS_ONLY) : GCAL_RECURRENCE_MOD_ALL;
  GVariantBuilder action; g_variant_builder_init (&action, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&action, "{sv}", "branch", g_variant_new_string (branch));
  g_variant_builder_add (&action, "{sv}", "kind", g_variant_new_uint32 (kind));
  g_variant_builder_add (&action, "{sv}", "mod", g_variant_new_uint32 (mod));
  g_variant_builder_add (&action, "{sv}", "uid", g_variant_new_string (e_cal_component_get_uid (target)));
  g_variant_builder_add (&action, "{sv}", "rid", g_variant_new_string (rid));
  g_variant_builder_add (&action, "{sv}", "before_ics", g_variant_new_string (old));
  g_variant_builder_add (&action, "{sv}", "desired_ics", g_variant_new_string (next));
  g_variant_builder_add (&action, "{sv}", "calendar_bound", g_variant_new_boolean (calendar_bound));
  g_variant_builder_add_value (actions, g_variant_builder_end (&action));
  return TRUE;
}
static gboolean
split_freeze (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  if (run->op->split_actions) return TRUE;
  g_autoptr (GError) error = NULL;
  /* Only the future branch receives the new room. Past component bytes and
   * its ownership record remain independent, even when the host is the same. */
  for (guint i = 0; i < run->split->future->len; i++)
    if (run->op->resource)
      {
        ECalComponent *component = g_ptr_array_index (run->split->future, i);
        g_autoptr (GcalEvent) event = gcal_event_new (run->target, component, &error);
        if (!event || !gcal_conference_event_apply (event, run->op->resource, &error))
          { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return FALSE; }
        g_object_unref (g_ptr_array_index (run->split->future, i));
        g_ptr_array_index (run->split->future, i) = e_cal_component_clone (gcal_event_get_component (event));
      }
  g_autofree char *future_set = split_set_string (run->split, run->split->future);
  if (!future_set) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return FALSE; }
  g_free (run->op->split_future_set_ics);
  run->op->split_future_set_ics = g_steal_pointer (&future_set);
  GVariantBuilder actions; g_variant_builder_init (&actions, G_VARIANT_TYPE ("aa{sv}"));
  gboolean bound = run->op->resource && (run->op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
  for (guint i = 0; i < run->split->future->len; i++)
    if (!split_action_add (run->split, &actions, "future", GCAL_CALENDAR_WRITE_CREATE, NULL, g_ptr_array_index (run->split->future, i), bound && i == 0))
      goto storage_fail;
  if (!run->split->past->len)
    {
      if (!split_action_add (run->split, &actions, "source", GCAL_CALENDAR_WRITE_REMOVE, g_ptr_array_index (run->split->before, 0), NULL, FALSE))
        goto storage_fail;
    }
  else
    {
      g_autoptr (GHashTable) past = split_array_map (run->split, run->split->past);
      if (!past)
        goto storage_fail;
      for (guint i = 0; i < run->split->before->len; i++)
        {
          ECalComponent *before = g_ptr_array_index (run->split->before, i);
          g_autofree char *rid = split_rid (run->split, before);
          if (!rid)
            goto storage_fail;
          ECalComponent *desired = NULL;
          for (guint j = 0; j < run->split->past->len; j++)
            {
              ECalComponent *candidate = g_ptr_array_index (run->split->past, j);
              g_autofree char *candidate_rid = split_rid (run->split, candidate);
              if (!candidate_rid)
                goto storage_fail;
              if (!g_strcmp0 (rid, candidate_rid)) { desired = candidate; break; }
            }
          g_autofree char *old = component_string (e_cal_component_get_icalcomponent (before));
          if (!*rid || g_strcmp0 (old, g_hash_table_lookup (past, rid)))
            if (!split_action_add (run->split, &actions, "source", desired ? GCAL_CALENDAR_WRITE_UPDATE : GCAL_CALENDAR_WRITE_REMOVE, before, desired, FALSE))
              goto storage_fail;
        }
      /* The planner may create a source exception explicitly; support that
       * without ever inferring removal of an unplanned detached record. */
      g_autoptr (GHashTable) original = split_array_map (run->split, run->split->before);
      if (!original)
        goto storage_fail;
      for (guint i = 1; i < run->split->past->len; i++)
        {
          ECalComponent *component = g_ptr_array_index (run->split->past, i);
          g_autofree char *rid = split_rid (run->split, component);
          if (!rid)
            goto storage_fail;
          if (!g_hash_table_contains (original, rid))
            if (!split_action_add (run->split, &actions, "source", GCAL_CALENDAR_WRITE_CREATE, NULL, component, FALSE))
              goto storage_fail;
        }
    }
  run->op->split_actions = g_variant_ref_sink (g_variant_builder_end (&actions));
  return transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY);
storage_fail:
  g_variant_builder_clear (&actions);
  attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
  return FALSE;
}
static GHashTable *
split_expected (SaveRun *run, gboolean future, guint cursor)
{
  GHashTable *map = future ? g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free) : split_array_map (run->split, run->split->before);
  if (!map || !run->op->split_actions) return map;
  for (guint i = 0; i < cursor; i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (run->op->split_actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) continue;
      if ((!g_strcmp0 (parsed.branch, "future")) != future) continue;
      if (parsed.kind == GCAL_CALENDAR_WRITE_REMOVE)
        { if (!*parsed.rid) g_hash_table_remove_all (map); else g_hash_table_remove (map, parsed.rid); }
      else g_hash_table_replace (map, g_strdup (parsed.rid), split_rebased_snapshot (run->op, parsed.desired_ics, future));
    }
  return map;
}
static gboolean
split_snapshot_equal (SaveRun *run, const char *expected, const char *actual, gboolean created_or_changed, gboolean future)
{
  if (!g_strcmp0 (expected, actual)) return TRUE;
  if (!expected || !actual || !created_or_changed) return FALSE;
  g_autoptr (ECalComponent) a = e_cal_component_new_from_string (expected), b = e_cal_component_new_from_string (actual);
  if (!a || !b) return FALSE;
  if (future && run->op->resource)
    {
      g_autoptr (GcalEvent) ea = gcal_event_new (run->target, a, NULL), eb = gcal_event_new (run->target, b, NULL);
      if (!ea || !eb || !gcal_conference_event_prepare_replacement (ea, run->op->resource->join_uri, NULL) ||
          !gcal_conference_event_prepare_replacement (eb, run->op->resource->join_uri, NULL)) return FALSE;
      g_set_object (&a, gcal_event_get_component (ea));
      g_set_object (&b, gcal_event_get_component (eb));
    }
  /* EDS/provider-assigned revision metadata is not writable content. All other
   * fields, including attendees, recurrence and unknown X parameters, compare. */
  const icalproperty_kind revisions[] = { ICAL_DTSTAMP_PROPERTY, ICAL_CREATED_PROPERTY, ICAL_LASTMODIFIED_PROPERTY, ICAL_SEQUENCE_PROPERTY };
  for (guint i = 0; i < G_N_ELEMENTS (revisions); i++)
    {
      strip_property_kind (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (a))), revisions[i]);
      strip_property_kind (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (b))), revisions[i]);
    }
  g_autofree char *left = component_string (e_cal_component_get_icalcomponent (a)), *right = component_string (e_cal_component_get_icalcomponent (b));
  return !g_strcmp0 (left, right);
}
static gboolean split_has_room (SaveRun *run, const char *text, const GcalConferenceResource *room);
static gboolean split_fused_amendment (GcalConferenceOperation *op, GVariant *action);
/* The room link a record of the branch keeps: the new room in the future
 * series, the previous one in the past. A record the provider's own calendar
 * wrote (a calendar-bound CREATE, as for Meet, and a Meet occurrence the
 * split changes through the Calendar API, #76) holds the link in the
 * provider's form, so none is checked there. */
static const GcalConferenceResource *
split_room (SaveRun *run, gboolean future, const char *rid)
{
  if (!future) return run->op->previous_resource;
  for (guint i = 0; run->op->split_actions && i < g_variant_n_children (run->op->split_actions); i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (run->op->split_actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) continue;
      if ((parsed.calendar_bound || split_fused_amendment (run->op, action)) && !g_strcmp0 (parsed.branch, "future") &&
          !g_strcmp0 (parsed.rid, rid)) return NULL;
    }
  return run->op->resource;
}
static gboolean
split_record_matches_as (SaveRun *run, const char *rid, const char *text, const char *seen, gboolean future, guint cursor, gboolean revised)
{
  gboolean changed = future || revised;
  for (guint i = 0; !changed && run->op->split_actions && i < cursor; i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (run->op->split_actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) continue;
      changed = !g_strcmp0 (parsed.branch, "source") && !g_strcmp0 (parsed.rid, rid);
    }
  if (!split_snapshot_equal (run, text, seen, changed, future)) return FALSE;
  /* That comparison sets the future room's details aside, as a server may
   * rewrite them: its link must still be there (#11). */
  const GcalConferenceResource *room = future ? split_room (run, TRUE, rid) : NULL;
  return !(room && g_strcmp0 (text, seen) && split_has_room (run, text, room) && !split_has_room (run, seen, room));
}
static gboolean
split_record_matches (SaveRun *run, const char *rid, const char *text, const char *seen, gboolean future, guint cursor)
{
  return split_record_matches_as (run, rid, text, seen, future, cursor, FALSE);
}
static gboolean
split_maps_equal (SaveRun *run, GHashTable *expected, GHashTable *actual, gboolean future, guint cursor)
{
  if (!expected || !actual || g_hash_table_size (expected) != g_hash_table_size (actual)) return FALSE;
  GHashTableIter iter; gpointer rid, text;
  g_hash_table_iter_init (&iter, expected);
  while (g_hash_table_iter_next (&iter, &rid, &text))
    if (!split_record_matches (run, rid, text, g_hash_table_lookup (actual, rid), future, cursor)) return FALSE;
  return TRUE;
}
/* @action's branch, RID and kind; FALSE, all unset, when one is missing. */
static gboolean
split_action_target (GVariant *action, const char **branch, const char **rid, guint *kind)
{
  GcalConferenceSplitAction parsed;
  *branch = NULL; *rid = NULL; *kind = G_MAXUINT;
  if (!gcal_conference_split_action_parse (action, &parsed, NULL)) return FALSE;
  *branch = parsed.branch; *rid = parsed.rid; *kind = parsed.kind;
  return TRUE;
}
/* #69: the past series of an owned Meet room is Google's event, and Google
 * has ended it (its truncation, the source master's UPDATE, is confirmed):
 * the meetings the split removes after it are Google's to drop or cancel. */
static gboolean
split_fused_cut (GcalConferenceOperation *op)
{
  if (!meet_event_room (op->previous_resource) || !op->split_actions || op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO) return FALSE;
  for (guint i = 0; i < op->split_action_index && i < g_variant_n_children (op->split_actions); i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, i);
      const char *branch, *rid; guint kind;
      if (!split_action_target (action, &branch, &rid, &kind)) continue;
      if (!g_strcmp0 (branch, "source") && !*rid && kind == GCAL_CALENDAR_WRITE_UPDATE) return TRUE;
    }
  return FALSE;
}
/* The EXDATEs of @text, in UTC, or NULL when one cannot be told. */
static GHashTable *
split_exdates (SaveRun *run, const char *text)
{
  GHashTable *dates = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  icalcomponent *ical = text ? icalcomponent_new_from_string (text) : NULL;
  for (icalproperty *p = ical ? icalcomponent_get_first_property (ical, ICAL_EXDATE_PROPERTY) : NULL; p;
       p = icalcomponent_get_next_property (ical, ICAL_EXDATE_PROPERTY))
    {
      char *at = split_utc (run->split, p, icalproperty_get_exdate (p));
      if (!at) { g_clear_pointer (&dates, g_hash_table_unref); break; }
      g_hash_table_add (dates, at);
    }
  if (ical) icalcomponent_free (ical);
  return dates;
}
/* #69: Google keeps, as EXDATEs of the series it ended, the later meetings
 * it dropped or cancelled since; past the series' end they move no meeting.
 * Once the cut is confirmed, the read sets aside those of the meetings the
 * split removes (never one the plan itself keeps), as it does their records
 * (split_after_checks). Nothing is written from this view but the past
 * series' recorded revision, where they are no content either. */
static void
split_settle_cut (SaveRun *run)
{
  GcalConferenceOperation *op = run->op;
  const char *seen = run->split->source_seen ? g_hash_table_lookup (run->split->source_seen, "") : NULL;
  if (!seen || !split_fused_cut (op)) return;
  g_autoptr (GHashTable) expected = split_expected (run, FALSE, op->split_action_index);
  g_autoptr (GHashTable) kept = split_exdates (run, expected ? g_hash_table_lookup (expected, "") : NULL);
  if (!kept) return;
  g_autoptr (GHashTable) removed = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (guint i = 0; i < g_variant_n_children (op->split_actions); i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, i);
      const char *branch, *rid; guint kind;
      if (!split_action_target (action, &branch, &rid, &kind)) continue;
      if (!g_strcmp0 (branch, "source") && *rid && kind == GCAL_CALENDAR_WRITE_REMOVE && !g_hash_table_contains (kept, rid))
        g_hash_table_add (removed, g_strdup (rid));
    }
  if (!g_hash_table_size (removed)) return;
  g_autoptr (ECalComponent) master = e_cal_component_new_from_string (seen);
  icalcomponent *ical = master ? i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (master))) : NULL;
  GSList *stale = NULL;
  for (icalproperty *p = ical ? icalcomponent_get_first_property (ical, ICAL_EXDATE_PROPERTY) : NULL; p;
       p = icalcomponent_get_next_property (ical, ICAL_EXDATE_PROPERTY))
    {
      g_autofree char *at = split_utc (run->split, p, icalproperty_get_exdate (p));
      if (at && g_hash_table_contains (removed, at)) stale = g_slist_prepend (stale, p);
    }
  if (!stale) return;
  for (GSList *l = stale; l; l = l->next)
    {
      icalcomponent_remove_property (ical, l->data);
      icalproperty_free (l->data);
    }
  g_slist_free (stale);
  g_hash_table_replace (run->split->source_seen, g_strdup (""), component_string (e_cal_component_get_icalcomponent (master)));
}
/* An edit made elsewhere while a split runs (#11). A record's fields are its
 * properties by name (an X- property by its own name) and its reminders as
 * one "VALARM" field; revision metadata EDS and servers assign is ignored. */
static GHashTable *
split_fields (const char *text)
{
  GHashTable *fields = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_ptr_array_unref);
  ICalComponent *component = text && *text ? i_cal_component_new_from_string (text) : NULL;
  if (text && *text && !component) { g_hash_table_unref (fields); return NULL; }
  const char *revisions[] = { "DTSTAMP", "CREATED", "LAST-MODIFIED", "SEQUENCE", NULL };
  for (ICalProperty *property = component ? i_cal_component_get_first_property (component, I_CAL_ANY_PROPERTY) : NULL; property;
       property = i_cal_component_get_next_property (component, I_CAL_ANY_PROPERTY))
    {
      const char *name = i_cal_property_get_property_name (property);
      if (name && !g_strv_contains (revisions, name))
        {
          GPtrArray *values = g_hash_table_lookup (fields, name);
          if (!values) g_hash_table_insert (fields, g_strdup (name), (values = g_ptr_array_new_with_free_func (g_free)));
          g_ptr_array_add (values, i_cal_property_as_ical_string (property));
        }
      g_object_unref (property);
    }
  for (ICalComponent *alarm = component ? i_cal_component_get_first_component (component, I_CAL_VALARM_COMPONENT) : NULL; alarm;
       alarm = i_cal_component_get_next_component (component, I_CAL_VALARM_COMPONENT))
    {
      GPtrArray *values = g_hash_table_lookup (fields, "VALARM");
      if (!values) g_hash_table_insert (fields, g_strdup ("VALARM"), (values = g_ptr_array_new_with_free_func (g_free)));
      g_ptr_array_add (values, i_cal_component_as_ical_string (alarm));
      g_object_unref (alarm);
    }
  g_clear_object (&component);
  return fields;
}
static gboolean
split_same_values (GPtrArray *a, GPtrArray *b)
{
  if (!a || !b || a->len != b->len) return a == b;
  /* Order is not content: sort the record's own values in place. */
  g_ptr_array_sort_values (a, (GCompareFunc) g_strcmp0); g_ptr_array_sort_values (b, (GCompareFunc) g_strcmp0);
  for (guint i = 0; i < a->len; i++)
    if (g_strcmp0 (g_ptr_array_index (a, i), g_ptr_array_index (b, i))) return FALSE;
  return TRUE;
}
/* The names of the fields that differ, or NULL when a record is unreadable. */
static GHashTable *
split_changed_fields (const char *a, const char *b)
{
  g_autoptr (GHashTable) x = split_fields (a), y = split_fields (b);
  if (!x || !y) return NULL;
  GHashTable *changed = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  GHashTableIter iter; gpointer name, values;
  g_hash_table_iter_init (&iter, x);
  while (g_hash_table_iter_next (&iter, &name, &values))
    if (!split_same_values (values, g_hash_table_lookup (y, name))) g_hash_table_add (changed, g_strdup (name));
  g_hash_table_iter_init (&iter, y);
  while (g_hash_table_iter_next (&iter, &name, NULL))
    if (!g_hash_table_contains (x, name)) g_hash_table_add (changed, g_strdup (name));
  return changed;
}
static gboolean
split_has_room (SaveRun *run, const char *text, const GcalConferenceResource *room)
{
  /* Removing the exact owned block from a throwaway copy proves it is there. */
  g_autoptr (ECalComponent) component = text && *text ? e_cal_component_new_from_string (text) : NULL;
  g_autoptr (GcalEvent) event = component ? gcal_event_new (run->target, component, NULL) : NULL;
  return event && gcal_conference_event_remove (event, room, NULL);
}
/* Whether what one branch holds differs from what the journal expects at
 * @cursor only by an edit the split may keep. Safe when:
 * 1. the branch has the same records (none added or removed);
 * 2. no record changed what the split relies on: UID, RECURRENCE-ID, DTSTART,
 *    DTEND, DURATION, RRULE, RDATE, EXRULE, EXDATE, STATUS, ORGANIZER;
 * 3. every record that carried its series' room link still does;
 * 4. no record changed a field one of its split actions rewrites (the fields
 *    in which that action's before and desired texts differ). A record the
 *    split creates is guarded by 2 and 3 only, so a reply to it is safe;
 * 5. no changed record is one a pending action removes.
 * A reply or a rename is safe; nothing that moves, adds or drops a meeting or
 * a room is. */
static gboolean
split_edit_is_safe (SaveRun *run, GHashTable *expected, GHashTable *seen, gboolean future, guint cursor)
{
  const char *relied[] = { "UID", "RECURRENCE-ID", "DTSTART", "DTEND", "DURATION", "RRULE", "RDATE", "EXRULE", "EXDATE",
                           "STATUS", "ORGANIZER" };
  if (!expected || !seen || !run->op->split_actions || g_hash_table_size (expected) != g_hash_table_size (seen)) return FALSE;
  GHashTableIter iter; gpointer rid, text;
  g_hash_table_iter_init (&iter, expected);
  while (g_hash_table_iter_next (&iter, &rid, &text))
    {
      const char *actual = g_hash_table_lookup (seen, rid);
      g_autoptr (GHashTable) changed = actual ? split_changed_fields (text, actual) : NULL;
      if (!changed) return FALSE;
      if (!g_hash_table_size (changed)) continue;
      for (guint i = 0; i < G_N_ELEMENTS (relied); i++)
        if (g_hash_table_contains (changed, relied[i])) return FALSE;
      for (guint i = 0; i < g_variant_n_children (run->op->split_actions); i++)
        {
          g_autoptr (GVariant) action = g_variant_get_child_value (run->op->split_actions, i);
          GcalConferenceSplitAction parsed;
          if (!gcal_conference_split_action_parse (action, &parsed, NULL)) return FALSE;
          if ((!g_strcmp0 (parsed.branch, "future")) != future || g_strcmp0 (parsed.rid, rid)) continue;
          if (parsed.kind == GCAL_CALENDAR_WRITE_REMOVE && i >= cursor) return FALSE;
          if (!*parsed.before_ics) continue;
          g_autoptr (GHashTable) written = split_changed_fields (parsed.before_ics, parsed.desired_ics);
          if (!written) return FALSE;
          GHashTableIter fields; gpointer name;
          g_hash_table_iter_init (&fields, written);
          while (g_hash_table_iter_next (&fields, &name, NULL))
            if (g_hash_table_contains (changed, name)) return FALSE;
        }
      const GcalConferenceResource *room = split_room (run, future, rid);
      if (room && split_has_room (run, text, room) && !split_has_room (run, actual, room)) return FALSE;
    }
  return TRUE;
}
/* @observed with the @fields of @desired: their values, or their absence. */
static char *
split_rebase_fields (const char *observed, const char *desired, GHashTable *fields)
{
  ICalComponent *result = fields ? i_cal_component_new_from_string (observed) : NULL;
  ICalComponent *planned = result ? i_cal_component_new_from_string (desired) : NULL;
  if (!planned) { g_clear_object (&result); return NULL; }
  GHashTableIter iter; gpointer name;
  g_hash_table_iter_init (&iter, fields);
  while (g_hash_table_iter_next (&iter, &name, NULL))
    {
      gboolean alarms = !g_strcmp0 (name, "VALARM");
      GSList *stale = NULL, *fresh = NULL;
      if (alarms)
        {
          for (ICalComponent *alarm = i_cal_component_get_first_component (result, I_CAL_VALARM_COMPONENT); alarm;
               alarm = i_cal_component_get_next_component (result, I_CAL_VALARM_COMPONENT))
            stale = g_slist_prepend (stale, alarm);
          for (GSList *l = stale; l; l = l->next) i_cal_component_remove_component (result, l->data);
          for (ICalComponent *alarm = i_cal_component_get_first_component (planned, I_CAL_VALARM_COMPONENT); alarm;
               alarm = i_cal_component_get_next_component (planned, I_CAL_VALARM_COMPONENT))
            fresh = g_slist_prepend (fresh, alarm);
          for (GSList *l = fresh = g_slist_reverse (fresh); l; l = l->next)
            i_cal_component_take_component (result, i_cal_component_clone (l->data));
        }
      else
        {
          for (ICalProperty *p = i_cal_component_get_first_property (result, I_CAL_ANY_PROPERTY); p;
               p = i_cal_component_get_next_property (result, I_CAL_ANY_PROPERTY))
            if (!g_strcmp0 (i_cal_property_get_property_name (p), name)) stale = g_slist_prepend (stale, p);
            else g_object_unref (p);
          for (GSList *l = stale; l; l = l->next) i_cal_component_remove_property (result, l->data);
          for (ICalProperty *p = i_cal_component_get_first_property (planned, I_CAL_ANY_PROPERTY); p;
               p = i_cal_component_get_next_property (planned, I_CAL_ANY_PROPERTY))
            if (!g_strcmp0 (i_cal_property_get_property_name (p), name)) fresh = g_slist_prepend (fresh, p);
            else g_object_unref (p);
          for (GSList *l = fresh = g_slist_reverse (fresh); l; l = l->next)
            i_cal_component_take_property (result, i_cal_property_clone (l->data));
        }
      g_slist_free_full (stale, g_object_unref); g_slist_free_full (fresh, g_object_unref);
    }
  char *text = component_string (result);
  g_object_unref (result); g_object_unref (planned);
  return text;
}
/* The write a pending action makes on a record edited elsewhere: the record
 * as it now is, with only the fields the action changes set as planned. */
static char *
split_rebase (const char *observed, const char *before, const char *desired)
{
  g_autoptr (GHashTable) written = split_changed_fields (before, desired);
  return written ? split_rebase_fields (observed, desired, written) : NULL;
}
/* While the source master still holds the future meetings (its own action is
 * pending), an edit made elsewhere to a source record belongs to the future
 * records split from it too (#11). A future record comes from the source
 * record with its RECURRENCE-ID, or else from the source master. A changed
 * field is carried when the split leaves it as it was for that future record;
 * one the split changes there (the title given to the future meetings, the
 * notes holding the new room...) makes the edit unsafe. Each carry is
 * journaled (split_carried): a field carried before follows the source again,
 * so a carried edit undone elsewhere is undone in the future record too, and
 * a carry never overwrites a field the future record changed itself (one not
 * as the plan, or the journal, left it). Fixed-time reminders then follow the
 * split's rule: the past keeps those it has. Fills @carried with the journal
 * entry, (text before, text to hold, fields), of each future record to write:
 * a pending CREATE is sent so, a written record is updated to it. */
static gboolean
split_carry (SaveRun *run, GHashTable *source_before, guint cursor, GHashTable **carried)
{
  GVariant *actions = run->op->split_actions;
  gboolean pending = FALSE;
  *carried = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_variant_unref);
  for (guint i = cursor; actions && i < g_variant_n_children (actions); i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) return FALSE;
      pending |= !g_strcmp0 (parsed.branch, "source") && !*parsed.rid;
    }
  if (!pending || !source_before || !run->split->source_seen) return TRUE;
  g_autoptr (GHashTable) origin = split_array_map (run->split, run->split->before);
  for (guint i = 0; origin && i < g_variant_n_children (actions); i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) return FALSE;
      if (g_strcmp0 (parsed.branch, "future") || parsed.kind != GCAL_CALENDAR_WRITE_CREATE) continue;
      const char *rid = parsed.rid, *desired = parsed.desired_ics;
      const char *from = g_hash_table_contains (source_before, rid) ? rid : "";
      const char *planned = g_hash_table_lookup (source_before, from), *observed = g_hash_table_lookup (run->split->source_seen, from);
      const char *base = g_hash_table_lookup (origin, from);
      if (!planned || !observed || !base) return FALSE;
      g_autoptr (GHashTable) edited = split_changed_fields (planned, observed);
      if (!edited) return FALSE;
      const char *prior = NULL, *next = NULL; g_autofree const char **journaled = NULL;
      if (run->op->split_carried) g_variant_lookup (run->op->split_carried, rid, "(&s&s^a&s)", &prior, &next, &journaled);
      g_autoptr (GHashTable) fields = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      GHashTableIter iter; gpointer name;
      g_hash_table_iter_init (&iter, edited);
      while (g_hash_table_iter_next (&iter, &name, NULL)) g_hash_table_add (fields, g_strdup (name));
      for (guint j = 0; journaled && journaled[j]; j++) g_hash_table_add (fields, g_strdup (journaled[j]));
      if (!g_hash_table_size (fields)) continue;
      g_autofree char *expected = split_rebased_snapshot (run->op, desired, TRUE);
      g_autoptr (GHashTable) split_changes = expected ? split_changed_fields (base, expected) : NULL;
      if (!split_changes) return FALSE;
      g_hash_table_iter_init (&iter, edited);
      while (g_hash_table_iter_next (&iter, &name, NULL))
        if (g_hash_table_contains (split_changes, name)) return FALSE;
      const char *current = i >= cursor ? expected : run->split->future_seen ? g_hash_table_lookup (run->split->future_seen, rid) : NULL;
      if (!current) return FALSE;
      g_autofree char *text = split_rebase_fields (current, observed, fields);
      g_autoptr (ECalComponent) target = text ? e_cal_component_new_from_string (text) : NULL;
      if (!target) return FALSE;
      if (g_hash_table_contains (fields, "VALARM"))
        {
          const char *master_text = g_hash_table_lookup (run->split->source_seen, "");
          g_autoptr (ECalComponent) master = master_text ? e_cal_component_new_from_string (master_text) : NULL;
          if (!master) return FALSE;
          gcal_conference_series_split_drop_copied_fixed_alarms (target, master);
        }
      g_free (text); text = component_string (e_cal_component_get_icalcomponent (target));
      g_autoptr (GHashTable) writes = split_changed_fields (current, text);
      if (!writes) return FALSE;
      if (!g_hash_table_size (writes)) continue;
      if (i < cursor)
        {
          /* Each field written must be as the split left it: as planned, or,
           * once carried, as the journal's last carry or the text before it. */
          g_autoptr (GHashTable) off_plan = split_changed_fields (expected, current);
          g_autoptr (GHashTable) off_prior = prior ? split_changed_fields (prior, current) : NULL;
          g_autoptr (GHashTable) off_next = next ? split_changed_fields (next, current) : NULL;
          if (!off_plan || (prior && !off_prior) || (next && !off_next)) return FALSE;
          g_hash_table_iter_init (&iter, writes);
          while (g_hash_table_iter_next (&iter, &name, NULL))
            {
              gboolean carried_before = journaled && g_strv_contains (journaled, name);
              gboolean ours = carried_before ? (off_prior && !g_hash_table_contains (off_prior, name)) ||
                                               (off_next && !g_hash_table_contains (off_next, name))
                                             : !g_hash_table_contains (off_plan, name);
              if (!ours) return FALSE;
            }
        }
      g_autoptr (GPtrArray) names = g_ptr_array_new ();
      g_hash_table_iter_init (&iter, fields);
      while (g_hash_table_iter_next (&iter, &name, NULL)) g_ptr_array_add (names, name);
      g_ptr_array_sort_values (names, (GCompareFunc) g_strcmp0);
      g_ptr_array_add (names, NULL);
      g_hash_table_replace (*carried, g_strdup (rid),
                            g_variant_ref_sink (g_variant_new ("(ss^as)", current, text, (char **) names->pdata)));
    }
  return TRUE;
}
/* Journal a carry before it is sent (persisted by the next transition). */
static void
split_journal_carry (GcalConferenceOperation *op, const char *rid, GVariant *entry)
{
  GVariantBuilder builder; g_variant_builder_init (&builder, G_VARIANT_TYPE ("a{s(ssas)}"));
  GVariantIter iter; const char *key; GVariant *value;
  if (op->split_carried)
    {
      g_variant_iter_init (&iter, op->split_carried);
      while (g_variant_iter_next (&iter, "{&s@(ssas)}", &key, &value))
        {
          if (g_strcmp0 (key, rid)) g_variant_builder_add (&builder, "{s@(ssas)}", key, value);
          g_variant_unref (value);
        }
    }
  g_variant_builder_add (&builder, "{s@(ssas)}", rid, entry);
  g_clear_pointer (&op->split_carried, g_variant_unref);
  op->split_carried = g_variant_ref_sink (g_variant_builder_end (&builder));
}
/* How a guarded write (sent with CONFLICT_FAIL) ended. */
typedef enum { SPLIT_WRITE_SENT, SPLIT_WRITE_REFUSED, SPLIT_WRITE_UNGUARDED, SPLIT_WRITE_OFFLINE } SplitGuard;
static SplitGuard
split_guard_outcome (const GcalCalendarWriteResult *receipt, const GError *error)
{
  if (!receipt && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED)) return SPLIT_WRITE_UNGUARDED;
  /* Not sent: the calendar is offline, and would replay it unguarded later. */
  if (!receipt && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE)) return SPLIT_WRITE_OFFLINE;
  /* The server refused it over a change this computer had not read yet. */
  if (receipt && receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED &&
      g_error_matches (receipt->diagnostic, E_CLIENT_ERROR, E_CLIENT_ERROR_OUT_OF_SYNC)) return SPLIT_WRITE_REFUSED;
  return SPLIT_WRITE_SENT;
}
static void split_after_checks (GTask *task);
static void
split_future_refreshed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  if (!e_client_refresh_finish (E_CLIENT (source), result, &error))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  /* Refresh can involve a network round trip. Re-read the original source as
   * well as the new future UID before permitting the next write. */
  split_drive (task);
}
static gboolean
split_refresh_future (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  if (!run->op->split_future_committed || !run->op->resource ||
      !(run->op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) ||
      run->split->future_refresh_attempts >= 3 || !client || !e_client_is_online (E_CLIENT (client))) return FALSE;
  run->split->future_refresh_attempts++;
  e_client_refresh (E_CLIENT (client), NULL, split_future_refreshed, g_object_ref (task));
  return TRUE;
}

/* Whether a series lookup's miss proves the series gone (#29 R8): the
 * native lookup's miss (G_IO_ERROR_NOT_FOUND, see gcal-calendar-write.h),
 * or EDS's own, from a calendar whose absence is authoritative (a local
 * one), online when asked and when it answered. A server calendar's miss
 * may be a failed read, even online (#32, #33). */
static gboolean
series_absent (SaveRun *run, const GError *error)
{
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  return (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
          g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND)) &&
         run->lookup_online && client && e_client_is_online (E_CLIENT (client)) &&
         gcal_calendar_write_backend_absence_is_authoritative (run->target);
}
static void
split_checked_future (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  GcalConferenceOperation *op = run->op;
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  g_clear_pointer (&run->split->future_seen, g_hash_table_unref);
  run->split->future_seen = components ? split_map (run->split, components) : NULL;
  g_slist_free_full (components, g_object_unref);
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  /* NOT_FOUND is a lookup miss, not proof of a successful server read: EDS
   * may map a failed read to it. Undo proceeds on its confirmed REMOVE
   * receipt (or the user's answer), with online checks at both ends. */
  gboolean miss = !components && g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
  gboolean online = run->lookup_online && client && e_client_is_online (E_CLIENT (client));
  gboolean undoing = op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO;
  if (run->split->future_seen)
    {
      /* Still there: undo removes it again, and what proved it gone, or the
       * user's word that it was, no longer holds (#45). */
      op->split_future_removed = FALSE;
      if (op->outcome_offers) { op->outcome_offers = 0; op->outcome_choice = GCAL_CONFERENCE_OUTCOME_UNDECIDED; }
    }
  /* Undo removes the future series: then nothing of it is found. A local
   * calendar's miss is authoritative (#29 R8); elsewhere the confirmed
   * REMOVE receipt or the user's answer permits proceeding after a miss
   * (#45). A stale receipt plus a failed read that hides a recreated UID is
   * a known limit. The absence rule itself is unchanged. */
  else if ((undoing && series_absent (run, error)) ||
           (miss && online && (op->split_future_removed || (undoing && op->outcome_choice == GCAL_CONFERENCE_OUTCOME_APPLIED))))
    run->split->future_seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  else if (undoing && miss)
    {
      /* Unproven: offline, nothing can be told, so Retry once back online;
       * online, only the user can say the later meetings are gone. That
       * they are not is no answer: undo then removes them itself. */
      if (!online) attention (task, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      else attention_stop (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, 0, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_APPLIED));
      return;
    }
  if (!run->split->future_seen) { if (!split_refresh_future (task)) attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  split_after_checks (task);
}
static void
split_checked_source (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  GcalConferenceManager *self = g_task_get_source_object (task);
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  g_clear_pointer (&run->split->source_seen, g_hash_table_unref);
  run->split->source_seen = components ? split_map (run->split, components) : NULL;
  g_slist_free_full (components, g_object_unref);
  /* A split that removed the whole source series leaves nothing to find,
   * where a miss is proof. */
  if (!run->split->source_seen && run->op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO && series_absent (run, error))
    run->split->source_seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  if (!run->split->source_seen) { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  split_settle_cut (run);
  if (run->op->split_future_committed || (run->split->recovering && run->op->split_actions && run->op->split_action_index == 0))
    {
      ECalClient *client = gcal_calendar_get_client (run->target);
      run->lookup_online = client && e_client_is_online (E_CLIENT (client));
      gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
        run->op->saved_event_uid, NULL, split_checked_future, g_object_ref (task));
    }
  else split_after_checks (task);
}
static void
split_complete (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  const char *past_master = run->op->split_source_removed || !run->split || !run->split->source_seen ? NULL : g_hash_table_lookup (run->split->source_seen, "");
  if (!run->op->split_source_committed && !gcal_conference_store_commit_split_source (self->store, run->op, past_master, &error))
    { finish_run (task, g_steal_pointer (&error)); return; }
  if (run->op->split_source_removed && run->op->previous_resource &&
      !(run->op->previous_resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT))
    { cleanup (task); return; }
  if (transition (task, GCAL_CONFERENCE_OPERATION_DONE)) finish_run (task, NULL);
}
static void
split_action_confirmed (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task); g_autoptr (GError) error = NULL;
  run->op->split_action_index++;
  if (run->op->split_action_index == 1)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (run->op->split_actions, 0);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL))
        { run->op->split_action_index--; attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      g_autofree char *revision = split_rebased_snapshot (run->op, parsed.desired_ics, TRUE);
      if (!gcal_conference_store_commit_split_future (self->store, run->op, revision, &error))
        { run->op->split_action_index--; finish_run (task, g_steal_pointer (&error)); return; }
    }
  else if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
    { run->op->split_action_index--; return; }
  run->split->recovering = FALSE;
  /* After the last action this is the final read: the past ownership records
   * the source revision the calendar now holds (EDS bumps SEQUENCE and
   * LAST-MODIFIED), never the planned bytes. A failed read stays retryable. */
  split_drive (task);
}
static void split_wait_now (GTask *task);
/* A write carrying an edit into a written future record. It sets fields to
 * values and is journaled (split_carried) before it is sent, while the journal
 * says the next action is not: after a crash or a lost receipt the next read
 * decides again. It is guarded: a change landing after that read refuses it,
 * and the next read decides with that change. */
static void
split_carried (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  SplitGuard guard = split_guard_outcome (receipt, error);
  if (guard == SPLIT_WRITE_UNGUARDED) { split_wait_now (task); return; }
  /* Offline: paused, nothing to choose; Retry goes on once back online. */
  if (guard == SPLIT_WRITE_OFFLINE) { attention (task, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE); return; }
  if (guard == SPLIT_WRITE_SENT && (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  split_drive (task);
}
static void
split_written (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  SplitGuard guard = split_guard_outcome (receipt, error);
  /* An unguarded write is only ever held back offline. */
  if (!run->split->guarded && guard != SPLIT_WRITE_OFFLINE) guard = SPLIT_WRITE_SENT;
  if (guard != SPLIT_WRITE_SENT)
    {
      /* Nothing was written: the journal says so again. Refused over a newer
       * change, the next read decides with it; this calendar cannot guard a
       * rebased write at all, so it is not sent over an outside edit. Offline
       * (or not connected), the split pauses with nothing to choose, and
       * Retry goes on from the next read once the calendar is back. */
      if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) return;
      if (guard == SPLIT_WRITE_UNGUARDED) split_wait_now (task);
      else if (guard == SPLIT_WRITE_OFFLINE) attention (task, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
      else split_drive (task);
      return;
    }
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED)
    { run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME; if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL); return; }
  if (run->op->split_action_index == 0)
    {
      const char *uid = receipt->destination_event_uid ? receipt->destination_event_uid : receipt->source_event_uid;
      if (!uid || !*uid || !g_strcmp0 (uid, run->op->event_uid)) { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
      g_free (run->op->saved_event_uid); run->op->saved_event_uid = g_strdup (uid);
      /* Provider/EDS-assigned UID is an authoritative receipt. Persist its
       * alias before the separate ownership transaction can fail or crash. */
      if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
    }
  split_action_confirmed (task);
}
/* A future room must be new. Compare the immutable remote identity, not the
 * connection profile, so an owned room returned under an alias profile of the
 * same owner is never adopted as new or deleted as a staged room. */
typedef enum
{
  SPLIT_ROOM_NEW,
  SPLIT_ROOM_OWNED,
  /* The ownership store exists but cannot be read: the room is neither known
   * nor provably new, and must not be dropped on that basis. */
  SPLIT_ROOM_UNVERIFIABLE,
} SplitRoomState;

static SplitRoomState
split_room_state (GTask *task, const GcalConferenceResource *resource)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  const GcalConferenceResource *previous = run->op->previous_resource;
  if (previous && !g_strcmp0 (resource->provider_id, previous->provider_id) && !g_strcmp0 (resource->owner_subject, previous->owner_subject) &&
      !g_strcmp0 (resource->owner_issuer, previous->owner_issuer) && !g_strcmp0 (resource->remote_id, previous->remote_id))
    return SPLIT_ROOM_OWNED;
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (self->store, &error);
  if (!records) return SPLIT_ROOM_UNVERIFIABLE;
  for (guint i = 0; i < records->len; i++)
    {
      const GcalConferenceResource *owned = ((GcalConferenceOwned *) g_ptr_array_index (records, i))->resource;
      if (owned && !g_strcmp0 (resource->provider_id, owned->provider_id) && !g_strcmp0 (resource->owner_subject, owned->owner_subject) &&
          !g_strcmp0 (resource->owner_issuer, owned->owner_issuer) && !g_strcmp0 (resource->remote_id, owned->remote_id))
        return SPLIT_ROOM_OWNED;
    }
  return SPLIT_ROOM_NEW;
}
static void
split_created (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  GcalConferenceResource *resource = run->split->recovering
    ? gcal_conference_provider_reconcile_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error)
    : gcal_conference_provider_create_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  if (!resource)
    {
      if (error && error->domain == GCAL_CONFERENCE_ERROR &&
          (error->code == GCAL_CONFERENCE_ERROR_AUTH_REQUIRED || error->code == GCAL_CONFERENCE_ERROR_INELIGIBLE ||
           error->code == GCAL_CONFERENCE_ERROR_UNSUPPORTED || error->code == GCAL_CONFERENCE_ERROR_REMOTE_FAILURE))
        {
          if (!run->split->recovering)
            {
              /* The provider refused to create the future half's room, and a
               * confirmed refusal created nothing. The plan is frozen only
               * once the room exists and nothing else was written, so the
               * split ends here, refused, as a Meet split's first write does
               * (#67, #77): the editor says why, the user's changes still in
               * it, nothing left pending. Journaled as a split cancelled
               * before its plan: DONE, cancel_requested, the journal every
               * build reads. */
              run->op->reason = error->code;
              run->op->refusal = gcal_conference_result_get_refusal (result, error);
              run->op->cancel_requested = TRUE;
              if (!transition (task, GCAL_CONFERENCE_OPERATION_DONE))
                { run->op->cancel_requested = FALSE; return; }
              run->refusal = run->op->refusal;
              finish_run (task, g_steal_pointer (&error));
              return;
            }
          /* Asked again after an unknown outcome, a refusal does not say the
           * room was never made: the user resolves it. The check behind it
           * (#59) is journaled with the stop that sets the reason. */
          if (transition (task, GCAL_CONFERENCE_OPERATION_PREPARED))
            stop_for_user (task, error->code, gcal_conference_result_get_refusal (result, error), 0, 0);
          return;
        }
      run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      if (transition (task, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN)) finish_run (task, NULL);
      return;
    }
  SplitRoomState room_state = split_room_state (task, resource);
  if (!gcal_conference_provider_owns_resource (run->provider, run->connection, resource) || room_state == SPLIT_ROOM_OWNED)
    { gcal_conference_resource_free (resource); attention (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH); return; }
  resource->capabilities = gcal_conference_provider_get_capabilities (run->provider);
  if (!e_cal_component_has_recurrences (g_ptr_array_index (run->split->future, 0)))
    resource->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  run->op->resource = resource;
  run->split->recovering = FALSE;
  if (room_state == SPLIT_ROOM_UNVERIFIABLE)
    {
      /* The room exists but ownership cannot be verified: journal it so it is
       * never forgotten, then ask the user instead of silently discarding it. */
      if (transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY) && split_freeze (task))
        attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
      return;
    }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY) || !split_freeze (task)) return;
  split_drive (task);
}
static void
split_fused_created (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  if (!receipt && error && error->domain == GCAL_CONFERENCE_ERROR && error->code != GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME)
    {
      /* The adapter answers UNKNOWN_OUTCOME whenever its insert may have
       * reached the calendar; any other refusal created nothing, as when it
       * refuses the event before sending anything (#67). This is the split's
       * first write and never a retry (a recovering run stops before it), so
       * no plan is frozen and nothing else is written: the split ends here,
       * and the editor says it was not saved, the user's changes still in
       * it. It is journaled as a split cancelled before its plan is: DONE,
       * cancel_requested, the journal every build reads, so an older one
       * never rejects it. */
      run->op->reason = error->code;
      run->op->refusal = gcal_conference_result_get_refusal (result, error);
      run->op->cancel_requested = TRUE;
      if (!transition (task, GCAL_CONFERENCE_OPERATION_DONE))
        { run->op->cancel_requested = FALSE; return; }
      run->refusal = run->op->refusal;
      finish_run (task, g_steal_pointer (&error));
      return;
    }
  if (!receipt || !receipt->event_uid || !*receipt->event_uid || !g_strcmp0 (receipt->event_uid, run->op->event_uid) ||
      !receipt->resource || !(receipt->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) ||
      !gcal_conference_provider_owns_resource (run->provider, run->connection, receipt->resource))
    { run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME; if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL); return; }
  SplitRoomState room_state = split_room_state (task, receipt->resource);
  if (room_state == SPLIT_ROOM_OWNED)
    { run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME; if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL); return; }
  g_free (run->op->saved_event_uid); run->op->saved_event_uid = g_strdup (receipt->event_uid);
  run->op->resource = gcal_conference_resource_copy (receipt->resource);
  /* Receipt is already a calendar commit. Persist identity before freezing the
   * future master action, then skip its EDS CREATE unconditionally. */
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING) || !split_freeze (task)) return;
  if (room_state == SPLIT_ROOM_UNVERIFIABLE)
    {
      /* The receipt is a real remote resource; keep it journaled even though
       * ownership could not be verified, and let the user resolve it. */
      attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
      return;
    }
  split_action_confirmed (task);
}
/* --- A split waiting for the user's choice (#11) --- */
static gboolean
split_same_records (GHashTable *expected, GHashTable *seen)
{
  if (!expected || !seen || g_hash_table_size (expected) != g_hash_table_size (seen)) return FALSE;
  GHashTableIter iter; gpointer rid;
  g_hash_table_iter_init (&iter, expected);
  while (g_hash_table_iter_next (&iter, &rid, NULL))
    if (!g_hash_table_contains (seen, rid)) return FALSE;
  return TRUE;
}
static gboolean
split_bound (GcalConferenceOperation *op)
{
  return op->resource && (op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
}
/* The RIDs of @map, the master ("") first. */
static GPtrArray *
split_sorted_rids (GHashTable *map)
{
  GPtrArray *rids = g_ptr_array_new ();
  GHashTableIter iter; gpointer rid;
  g_hash_table_iter_init (&iter, map);
  while (g_hash_table_iter_next (&iter, &rid, NULL)) g_ptr_array_add (rids, rid);
  g_ptr_array_sort_values (rids, (GCompareFunc) g_strcmp0);
  return rids;
}
/* An edit made elsewhere the split cannot keep: it waits for the user. Finish
 * anyway is offered while each series still has the records planned at this
 * step; undo once the future series was written and its room is not the
 * provider calendar's own. A finish that lapses offers the choice again. */
static void
split_wait_for_choice (GTask *task, GHashTable *source_before, GHashTable *future_before)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  guint offers = 0;
  if (!op->split_future_removed && split_same_records (source_before, run->split->source_seen) &&
      (!op->split_future_committed || split_same_records (future_before, run->split->future_seen)))
    offers |= GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH);
  if (op->split_future_committed && !op->split_source_committed && !split_bound (op))
    offers |= GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO);
  /* Asked again after a choice: the user is told it lapsed. */
  if (op->split_choice) op->split_choice_lapsed = TRUE;
  op->split_choice = 0;
  /* What the user is asked about: every record as seen now. */
  GVariantBuilder consent; g_variant_builder_init (&consent, G_VARIANT_TYPE ("a{ss}"));
  GHashTable *branches[] = { run->split->source_seen, run->split->future_seen };
  for (guint b = 0; b < G_N_ELEMENTS (branches); b++)
    {
      GHashTableIter iter; gpointer rid, text;
      if (!branches[b]) continue;
      g_hash_table_iter_init (&iter, branches[b]);
      while (g_hash_table_iter_next (&iter, &rid, &text))
        {
          g_autofree char *key = g_strdup_printf ("%s|%s", b ? "future" : "source", (const char *) rid);
          g_variant_builder_add (&consent, "{ss}", key, text);
        }
    }
  g_clear_pointer (&op->split_consent, g_variant_unref);
  op->split_consent = g_variant_ref_sink (g_variant_builder_end (&consent));
  attention_offering (task, GCAL_CONFERENCE_ERROR_CONFLICT, offers);
}
/* @a and @b alike, attendees and revision fields aside. */
static gboolean
split_alike (SaveRun *run, const char *a, const char *b, gboolean future)
{
  g_autoptr (ECalComponent) x = a && *a ? e_cal_component_new_from_string (a) : NULL;
  g_autoptr (ECalComponent) y = b && *b ? e_cal_component_new_from_string (b) : NULL;
  if (!x || !y) return FALSE;
  e_cal_util_component_remove_property_by_kind (e_cal_component_get_icalcomponent (x), I_CAL_ATTENDEE_PROPERTY, TRUE);
  e_cal_util_component_remove_property_by_kind (e_cal_component_get_icalcomponent (y), I_CAL_ATTENDEE_PROPERTY, TRUE);
  g_autofree char *left = component_string (e_cal_component_get_icalcomponent (x));
  g_autofree char *right = component_string (e_cal_component_get_icalcomponent (y));
  return split_snapshot_equal (run, left, right, TRUE, future);
}
/* While a choice is carried out, each record must still be as the user saw it
 * when choosing, or as the choice writes it: the plan at any of its steps
 * (finishing), the original series (undoing). Attendee changes are kept
 * anyway. Anything else is a change made after the choice, which it does not
 * cover. */
static gboolean
split_consent_holds (SaveRun *run)
{
  GcalConferenceOperation *op = run->op;
  if (!op->split_consent) return FALSE;
  g_autoptr (GHashTable) original = split_array_map (run->split, run->split->before);
  GHashTable *branches[] = { run->split->source_seen, run->split->future_seen };
  guint steps = g_variant_n_children (op->split_actions);
  for (guint b = 0; b < G_N_ELEMENTS (branches); b++)
    {
      GHashTableIter iter; gpointer rid, text;
      if (!branches[b]) continue;
      g_hash_table_iter_init (&iter, branches[b]);
      while (g_hash_table_iter_next (&iter, &rid, &text))
        {
          g_autofree char *key = g_strdup_printf ("%s|%s", b ? "future" : "source", (const char *) rid);
          const char *consented = NULL;
          g_variant_lookup (op->split_consent, key, "&s", &consented);
          gboolean known = consented && split_alike (run, consented, text, b);
          if (!known && op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO && !b && original)
            known = split_alike (run, g_hash_table_lookup (original, rid), text, FALSE);
          for (guint k = 0; !known && op->split_choice == GCAL_CONFERENCE_SPLIT_FINISH && k <= steps; k++)
            {
              g_autoptr (GHashTable) plan = split_expected (run, b, k);
              known = plan && split_alike (run, g_hash_table_lookup (plan, rid), text, b);
            }
          if (!known) return FALSE;
        }
    }
  return TRUE;
}
/* A calendar that cannot refuse a write over a change made elsewhere (another
 * server's backend, not offline): the keeping write is not sent; finishing or
 * undoing is the user's explicit overwrite instead. */
static void
split_wait_now (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GHashTable) source_before = split_expected (run, FALSE, run->op->split_action_index);
  g_autoptr (GHashTable) future_before = split_expected (run, TRUE, run->op->split_action_index);
  split_wait_for_choice (task, source_before, future_before);
}
static void
split_choice_written (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GcalCalendarWriteResult) receipt = gcal_calendar_write_backend_run_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  g_autoptr (ECalComponent) component = g_steal_pointer (&run->split->choice_component);
  SplitGuard guard = split_guard_outcome (receipt, error);
  if (guard == SPLIT_WRITE_UNGUARDED && component)
    {
      /* This calendar cannot refuse a write over a newer change: the choice
       * is the user's explicit overwrite, as they consented to it. */
      gcal_calendar_write_backend_run_online_async (GCAL_CALENDAR_WRITE_BACKEND (source), run->split->choice_kind, run->target, NULL,
        component, run->split->choice_mod, NULL, split_choice_written, g_object_ref (task));
      return;
    }
  /* Refused over a change landing after the read: the next read sees it, and
   * the choice lapses unless that change is one it already keeps. */
  if (guard == SPLIT_WRITE_REFUSED) { split_drive (task); return; }
  /* Offline, nothing was sent: the choice waits, journaled, for Retry once
   * back online (a queued write would replay over newer changes). */
  if (guard == SPLIT_WRITE_OFFLINE) { attention (task, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE); return; }
  if (!receipt || receipt->outcome != GCAL_CALENDAR_WRITE_CONFIRMED) { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  /* Undo's confirmed removal of the future series is the proof it is gone,
   * where a later miss is not (a server calendar, #45): journaled before the
   * read, as a confirmed source removal is (split_drive). */
  if (run->split->choice_removes_future && run->op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO)
    {
      run->op->split_future_removed = TRUE;
      if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) { run->op->split_future_removed = FALSE; return; }
    }
  split_drive (task);
}
/* A record's SEQUENCE, 0 when it has none. */
static gint
split_sequence (const char *text)
{
  g_autoptr (ECalComponent) component = text && *text ? e_cal_component_new_from_string (text) : NULL;
  return component ? MAX (e_cal_component_get_sequence (component), 0) : 0;
}
/* A write attendees must take as newer than all they hold (RFC 5546 ignores
 * a REQUEST below the SEQUENCE it has): above both @component's own and the
 * one the calendar holds now (@seen), with a fresh DTSTAMP. */
static void
split_newer_revision (ECalComponent *component, const char *seen)
{
  e_cal_component_set_sequence (component, MAX (MAX (e_cal_component_get_sequence (component), 0), split_sequence (seen)) + 1);
  ICalTime *now = i_cal_time_new_current_with_zone (i_cal_timezone_get_utc_timezone ());
  e_cal_component_set_dtstamp (component, now);
  g_object_unref (now);
}
/* One write carrying out the user's choice. It sets a record to a known text
 * (or removes it), so the journaled choice is all it needs: it is sent while
 * the journal says no planned action is, and the next read decides again.
 * @seen: the record as the calendar holds it now, or NULL. */
static void
split_choice_write (GTask *task, GcalCalendarWriteKind kind, const char *text, const char *seen, GcalRecurrenceModType mod)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (ECalComponent) component = text ? e_cal_component_new_from_string (text) : NULL;
  if (!component) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  if (kind != GCAL_CALENDAR_WRITE_REMOVE) split_newer_revision (component, seen);
  /* A calendar that keeps changing the records back never settles. */
  if (run->split->carries++ >= 2 * (g_variant_n_children (run->op->split_actions) + run->split->before->len) + 4)
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) return;
  /* Decided on a read: refused, rather than sent, over a change landing after
   * it (on a calendar that can tell). */
  g_set_object (&run->split->choice_component, component);
  run->split->choice_kind = kind; run->split->choice_mod = mod;
  run->split->choice_removes_future = kind == GCAL_CALENDAR_WRITE_REMOVE && mod == GCAL_RECURRENCE_MOD_ALL &&
                                      !g_strcmp0 (e_cal_component_get_uid (component), run->op->saved_event_uid);
  gcal_calendar_write_backend_run_guarded_async (gcal_manager_get_write_backend (self->calendar_manager), kind,
    run->target, NULL, component, mod, NULL, split_choice_written, g_object_ref (task));
}
static char *split_keep_attendees (const char *text, const char *original, const char *current, const char *future);
/* Finish anyway: every record that differs from what the plan holds at this
 * step is written back to it, the future series first, one write at a time;
 * then the plan goes on. A record the provider's calendar wrote (Meet, Teams)
 * is left as it is. Returns FALSE when nothing is left to write. */
static gboolean
split_finish_step (GTask *task, guint cursor, GHashTable *source_before, GHashTable *future_before)
{
  SaveRun *run = g_task_get_task_data (task);
  gboolean future_written = cursor > 0;
  if (!split_same_records (source_before, run->split->source_seen) ||
      (future_written && !split_same_records (future_before, run->split->future_seen)))
    { split_wait_for_choice (task, source_before, future_before); return TRUE; }
  for (guint pass = 0; pass < 2; pass++)
    {
      gboolean future = pass == 0;
      if (future && !future_written) continue;
      GHashTable *expected = future ? future_before : source_before, *seen = future ? run->split->future_seen : run->split->source_seen;
      g_autoptr (GPtrArray) rids = split_sorted_rids (expected);
      for (guint i = 0; i < rids->len; i++)
        {
          const char *rid = g_ptr_array_index (rids, i), *now = g_hash_table_lookup (seen, rid);
          if (future && split_bound (run->op) && !split_room (run, TRUE, rid)) continue;
          /* Written as planned, its attendees as they are now. A meeting moving
           * into the future series also takes the replies made to it in the
           * source series, which the plan then removes. */
          const char *plan = g_hash_table_lookup (expected, rid);
          const char *moving = future && *rid ? g_hash_table_lookup (run->split->source_seen, rid) : NULL;
          g_autofree char *text = split_keep_attendees (plan, plan, now, moving);
          if (!text) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return TRUE; }
          /* A rewrite carries its own revision: compare without it. */
          if (split_record_matches_as (run, rid, text, now, future, cursor, TRUE)) continue;
          split_choice_write (task, GCAL_CALENDAR_WRITE_UPDATE, text, now,
                              *rid ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL);
          return TRUE;
        }
    }
  return FALSE;
}
static ICalParameterPartstat
split_partstat (ICalProperty *attendee)
{
  ICalParameter *parameter = i_cal_property_get_first_parameter (attendee, I_CAL_PARTSTAT_PARAMETER);
  ICalParameterPartstat partstat = parameter ? i_cal_parameter_get_partstat (parameter) : I_CAL_PARTSTAT_NEEDSACTION;
  g_clear_object (&parameter);
  return partstat;
}
/* @component's ATTENDEE for @address (a mailto: URI, in any case), or NULL. */
static ICalProperty *
split_attendee (ICalComponent *component, const char *address)
{
  for (ICalProperty *p = component ? i_cal_component_get_first_property (component, I_CAL_ATTENDEE_PROPERTY) : NULL; p;
       p = i_cal_component_get_next_property (component, I_CAL_ATTENDEE_PROPERTY))
    {
      if (address && !g_ascii_strcasecmp (i_cal_property_get_attendee (p), address)) return p;
      g_object_unref (p);
    }
  return NULL;
}
/* @text as written by undo or finishing, with the attendees as they are now
 * (user decisions on #11): the meeting is restored or written as planned,
 * but who was added, removed, accepted or declined since the split began
 * stays. The attendees are @current's whole ATTENDEE set, or else @text's
 * own. An attendee whose reply is still the one @original had takes the
 * reply made to the same meeting in the future series (@future). */
static char *
split_keep_attendees (const char *text, const char *original, const char *current, const char *future)
{
  ICalComponent *result = i_cal_component_new_from_string (text);
  ICalComponent *now = current ? i_cal_component_new_from_string (current) : NULL;
  ICalComponent *before = original ? i_cal_component_new_from_string (original) : NULL;
  ICalComponent *later = future ? i_cal_component_new_from_string (future) : NULL;
  if (!result || (current && !now)) { g_clear_object (&result); g_clear_object (&now); g_clear_object (&before); g_clear_object (&later); return NULL; }
  if (now)
    {
      GSList *stale = NULL;
      for (ICalProperty *p = i_cal_component_get_first_property (result, I_CAL_ATTENDEE_PROPERTY); p;
           p = i_cal_component_get_next_property (result, I_CAL_ATTENDEE_PROPERTY))
        stale = g_slist_prepend (stale, p);
      for (GSList *l = stale; l; l = l->next) i_cal_component_remove_property (result, l->data);
      g_slist_free_full (stale, g_object_unref);
      for (ICalProperty *p = i_cal_component_get_first_property (now, I_CAL_ATTENDEE_PROPERTY); p;
           p = i_cal_component_get_next_property (now, I_CAL_ATTENDEE_PROPERTY))
        { i_cal_component_take_property (result, i_cal_property_clone (p)); g_object_unref (p); }
    }
  for (ICalProperty *p = later ? i_cal_component_get_first_property (result, I_CAL_ATTENDEE_PROPERTY) : NULL; p;
       p = i_cal_component_get_next_property (result, I_CAL_ATTENDEE_PROPERTY))
    {
      ICalProperty *then = split_attendee (before, i_cal_property_get_attendee (p));
      ICalProperty *reply = split_attendee (later, i_cal_property_get_attendee (p));
      if (reply && (!then || split_partstat (then) == split_partstat (p)) && split_partstat (reply) != split_partstat (p))
        {
          ICalParameter *partstat = i_cal_property_get_first_parameter (reply, I_CAL_PARTSTAT_PARAMETER);
          i_cal_property_remove_parameter_by_kind (p, I_CAL_PARTSTAT_PARAMETER);
          if (partstat) { i_cal_property_take_parameter (p, i_cal_parameter_clone (partstat)); g_object_unref (partstat); }
        }
      g_clear_object (&then); g_clear_object (&reply); g_object_unref (p);
    }
  char *written = component_string (result);
  g_object_unref (result); g_clear_object (&now); g_clear_object (&before); g_clear_object (&later);
  return written;
}
/* Undo: the series is restored as it was before the split, overwriting any
 * change made to it since: the master first, then its other records; records
 * added to it since are removed. Only then is the future series removed, so no
 * meeting is ever missing. Its new room stays recorded as owned, for an
 * explicit cleanup only. */
static void
split_undo_step (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  if (split_bound (op) || !op->split_future_committed || op->split_source_committed) { attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE); return; }
  g_autoptr (GHashTable) original = split_array_map (run->split, run->split->before);
  GHashTable *seen = run->split->source_seen;
  if (!original || !seen) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  g_autoptr (GPtrArray) rids = split_sorted_rids (original);
  for (guint i = 0; i < rids->len; i++)
    {
      const char *rid = g_ptr_array_index (rids, i), *now = g_hash_table_lookup (seen, rid);
      const char *future = run->split->future_seen ? g_hash_table_lookup (run->split->future_seen, rid) : NULL;
      /* The attendees as the record holds them now; for a meeting the split
       * removed, as the future series' record of it does. */
      g_autofree char *text = split_keep_attendees (g_hash_table_lookup (original, rid), g_hash_table_lookup (original, rid),
                                                    now ? now : future, now ? future : NULL);
      if (!text) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      if (now && split_snapshot_equal (run, text, now, TRUE, FALSE)) continue;
      /* The master's SEQUENCE also counts for a record missing now. */
      split_choice_write (task, !*rid && !now ? GCAL_CALENDAR_WRITE_CREATE : GCAL_CALENDAR_WRITE_UPDATE, text,
                          now ? now : g_hash_table_lookup (seen, ""), *rid ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL);
      return;
    }
  g_autoptr (GPtrArray) extra = split_sorted_rids (seen);
  for (guint i = 0; i < extra->len; i++)
    {
      const char *rid = g_ptr_array_index (extra, i);
      if (g_hash_table_contains (original, rid)) continue;
      split_choice_write (task, GCAL_CALENDAR_WRITE_REMOVE, g_hash_table_lookup (seen, rid), NULL,
                          *rid ? GCAL_RECURRENCE_MOD_ONLY_THIS_STORED : GCAL_RECURRENCE_MOD_ALL);
      return;
    }
  if (run->split->future_seen && g_hash_table_size (run->split->future_seen))
    {
      const char *master = g_hash_table_lookup (run->split->future_seen, "");
      if (!master) { GHashTableIter iter; g_hash_table_iter_init (&iter, run->split->future_seen); g_hash_table_iter_next (&iter, NULL, (gpointer *) &master); }
      split_choice_write (task, GCAL_CALENDAR_WRITE_REMOVE, master, NULL, GCAL_RECURRENCE_MOD_ALL);
      return;
    }
  if (transition (task, GCAL_CONFERENCE_OPERATION_DONE)) finish_run (task, NULL);
}
/* #68: an owned Google Meet series is shortened through its calendar
 * service, a PATCH of its rule that tells its guests; the calendar's copy
 * follows by refresh, and the next read checks it like any written action. */
static void
split_fused_refreshed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  /* A failed refresh leaves the next read to tell. */
  e_client_refresh_finish (E_CLIENT (source), result, NULL);
  split_action_confirmed (task);
}
static void
split_fused_truncated (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  if (!receipt)
    {
      /* The service says UNKNOWN_OUTCOME whenever Google may have changed the
       * event; any other refusal came before that, with nothing changed. */
      if (!error || g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME))
        { run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME; if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL); return; }
      GcalConferenceError reason = error->domain == GCAL_CONFERENCE_ERROR ? error->code :
        g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      if (transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) attention (task, reason);
      return;
    }
  if (g_strcmp0 (receipt->event_uid, run->op->event_uid) || !same_resource (receipt->resource, run->op->previous_resource))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  if (client && e_client_is_online (E_CLIENT (client)))
    { e_client_refresh (E_CLIENT (client), NULL, split_fused_refreshed, g_object_ref (task)); return; }
  split_action_confirmed (task);
}
/* What Google says of an occurrence the split cancelled or changed through
 * the Calendar API (#69, #76): done, its record follows by refresh. */
static void
split_fused_applied (GTask *task, gboolean applied, const GError *error)
{
  SaveRun *run = g_task_get_task_data (task);
  if (!applied)
    {
      /* UNKNOWN_OUTCOME whenever Google may have changed it: recovery asks
       * again, and one already cancelled, or holding the change, counts as
       * done. */
      if (!error || g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME))
        { run->op->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME; if (transition (task, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN)) finish_run (task, NULL); return; }
      GcalConferenceError reason = error->domain == GCAL_CONFERENCE_ERROR ? error->code : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      if (transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) attention (task, reason);
      return;
    }
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  if (client && e_client_is_online (E_CLIENT (client)))
    { e_client_refresh (E_CLIENT (client), NULL, split_fused_refreshed, g_object_ref (task)); return; }
  split_action_confirmed (task);
}
/* #69: a meeting after the cut that Google kept, an occurrence of the past
 * series, is cancelled through the Calendar API with sendUpdates=all, as
 * This Event is (#68): a calendar REMOVE would not tell the guests. Its
 * record follows by refresh; the next read checks it like any action. */
static void
split_fused_cancelled (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  gboolean cancelled = gcal_conference_calendar_service_remove_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  split_fused_applied (task, cancelled, error);
}
static void
split_fused_cancel (GTask *task, const char *rid)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  if (!run->provider || !run->connection || !GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider) ||
      !gcal_conference_provider_owns_resource (run->provider, run->connection, op->previous_resource))
    { attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED); return; }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_cancel_occurrence_async (GCAL_CONFERENCE_CALENDAR_SERVICE (run->provider), run->connection, op->account_key,
    gcal_calendar_get_source (run->target), op->previous_resource, rid, NULL, split_fused_cancelled, g_object_ref (task));
}
/* #76: a modified meeting moving into the future series of a Meet room is
 * Google's occurrence of the series the split created: it is changed through
 * the Calendar API with sendUpdates=all, which tells the guests, never written
 * to the calendar alone. Its record follows by refresh; the next read checks
 * it like any action. One already holding the change counts as changed. */
static void
split_fused_amended (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  gboolean amended = gcal_conference_calendar_service_update_occurrence_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  split_fused_applied (task, amended, error);
}
static void
split_fused_amend (GTask *task, ECalComponent *desired, const char *rid)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  if (!run->provider || !run->connection || !GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider) ||
      !gcal_conference_provider_owns_resource (run->provider, run->connection, op->resource))
    { attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED); return; }
  g_autoptr (GError) error = NULL;
  g_autoptr (ECalComponent) copy = e_cal_component_clone (desired);
  g_autoptr (GcalEvent) payload = gcal_event_new (run->target, copy, NULL);
  if (!payload) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  /* The plan gave it the new series' room, which the occurrence holds already
   * as Google's: as for the future master's insert, Google sets the organizer
   * and the room. */
  if (!gcal_conference_event_prepare_replacement (payload, op->resource->join_uri, &error))
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  if (!prepare_fused_snapshots (payload, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_update_occurrence_async (GCAL_CONFERENCE_CALENDAR_SERVICE (run->provider), run->connection, op->account_key,
    gcal_calendar_get_source (run->target), op->resource, rid, gcal_event_get_component (payload), op->uuid, NULL, split_fused_amended, g_object_ref (task));
}
/* Whether @action is such a meeting (#76). */
static gboolean
split_fused_amendment (GcalConferenceOperation *op, GVariant *action)
{
  const char *branch, *rid; guint kind;
  return meet_event_room (op->resource) && split_action_target (action, &branch, &rid, &kind) &&
         !g_strcmp0 (branch, "future") && *rid && kind == GCAL_CALENDAR_WRITE_CREATE;
}
/* Idempotent: the service changes only the series it finds as @stored, and
 * one already holding @desired counts as done, so Retry never sends twice. */
static void
split_fused_truncate (GTask *task, ECalComponent *desired, const char *stored)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  g_autoptr (GError) error = NULL;
  if (!run->provider || !run->connection || !GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider) ||
      !gcal_conference_provider_owns_resource (run->provider, run->connection, op->previous_resource))
    { attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED); return; }
  g_autoptr (ECalComponent) copy = e_cal_component_clone (desired);
  g_autoptr (ECalComponent) seen = stored ? e_cal_component_new_from_string (stored) : NULL;
  g_autoptr (GcalEvent) payload = gcal_event_new (run->target, copy, NULL);
  g_autoptr (GcalEvent) before = seen ? gcal_event_new (run->target, seen, NULL) : NULL;
  if (!payload || !before) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  if (!gcal_conference_event_prepare_replacement (payload, op->previous_resource->join_uri, &error) ||
      !gcal_conference_event_prepare_replacement (before, op->previous_resource->join_uri, &error))
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  if (!prepare_fused_snapshots (payload, before)) { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  gcal_conference_calendar_service_save_async (GCAL_CONFERENCE_CALENDAR_SERVICE (run->provider), run->connection, op->account_key,
    gcal_calendar_get_source (run->target), gcal_event_get_component (payload), gcal_event_get_component (before),
    op->previous_resource, op->uuid, NULL, split_fused_truncated, g_object_ref (task));
}
/* #79: an edit made elsewhere, carried into a future record Google wrote
 * (the future series, inserted through the Calendar API, #68, or a meeting
 * changed through it, #76), is sent through the Calendar API with
 * sendUpdates=all, which tells the guests: a write to the calendar alone
 * would not. As any carry it is journaled before it is sent, the journal
 * saying the next action is not, so the next read decides again. Google
 * changes the series only while it still holds what that read saw (and
 * If-Match), and a record already holding the carry counts as changed: a
 * carry whose reply was lost is never sent, or told to the guests, twice. */
static void
split_fused_carry_refreshed (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  /* A failed refresh leaves the next read to tell. */
  e_client_refresh_finish (E_CLIENT (source), result, NULL);
  split_drive (task);
}
static void
split_fused_carry_applied (GTask *task, gboolean applied, const GError *error)
{
  SaveRun *run = g_task_get_task_data (task);
  if (!applied)
    {
      /* UNKNOWN_OUTCOME whenever Google may have changed it, never taken for
       * done: Retry reads again. Any other refusal came before a change. */
      GcalConferenceError reason = error && error->domain == GCAL_CONFERENCE_ERROR ? error->code : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      attention (task, reason);
      return;
    }
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  if (client && e_client_is_online (E_CLIENT (client)))
    { e_client_refresh (E_CLIENT (client), NULL, split_fused_carry_refreshed, g_object_ref (task)); return; }
  split_drive (task);
}
static void
split_fused_carried_series (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceCalendarReceipt) receipt = gcal_conference_calendar_service_save_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  /* Google confirms the future series the split made, with its room. */
  if (receipt && (g_strcmp0 (receipt->event_uid, run->op->saved_event_uid) || !same_resource (receipt->resource, run->op->resource)))
    { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  split_fused_carry_applied (task, receipt != NULL, error);
}
static void
split_fused_carried_occurrence (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  gboolean applied = gcal_conference_calendar_service_update_occurrence_finish (GCAL_CONFERENCE_CALENDAR_SERVICE (source), result, &error);
  split_fused_carry_applied (task, applied, error);
}
static void
split_fused_carry (GTask *task, ECalComponent *desired, const char *stored, const char *rid)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  g_autoptr (GError) error = NULL;
  if (!run->provider || !run->connection || !GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider) ||
      !gcal_conference_provider_owns_resource (run->provider, run->connection, op->resource))
    { attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED); return; }
  g_autoptr (ECalComponent) copy = e_cal_component_clone (desired);
  g_autoptr (ECalComponent) seen = stored ? e_cal_component_new_from_string (stored) : NULL;
  g_autoptr (GcalEvent) payload = gcal_event_new (run->target, copy, NULL);
  g_autoptr (GcalEvent) before = seen ? gcal_event_new (run->target, seen, NULL) : NULL;
  if (!payload || !before) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  /* Google sets the organizer and the room, as for the future series' insert. */
  if (!gcal_conference_event_prepare_replacement (payload, op->resource->join_uri, &error) ||
      !gcal_conference_event_prepare_replacement (before, op->resource->join_uri, &error))
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  if (!prepare_fused_snapshots (payload, before)) { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
  GcalConferenceCalendarService *service = GCAL_CONFERENCE_CALENDAR_SERVICE (run->provider);
  ESource *source = gcal_calendar_get_source (run->target);
  if (*rid)
    gcal_conference_calendar_service_update_occurrence_async (service, run->connection, op->account_key, source, op->resource, rid,
      gcal_event_get_component (payload), op->uuid, NULL, split_fused_carried_occurrence, g_object_ref (task));
  else
    gcal_conference_calendar_service_save_async (service, run->connection, op->account_key, source, gcal_event_get_component (payload),
      gcal_event_get_component (before), op->resource, op->uuid, NULL, split_fused_carried_series, g_object_ref (task));
}
/* Whether @action wrote a future record Google holds (#79): the future series
 * the Calendar API inserted for a Meet room, or one of its meetings (#76). */
static gboolean
split_fused_future (GcalConferenceOperation *op, GVariant *action)
{
  GcalConferenceSplitAction parsed;
  if (!meet_event_room (op->resource) || !gcal_conference_split_action_parse (action, &parsed, NULL) ||
      g_strcmp0 (parsed.branch, "future") || parsed.kind != GCAL_CALENDAR_WRITE_CREATE)
    return FALSE;
  return *parsed.rid || parsed.calendar_bound;
}
static void
split_after_checks (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceOperation *op = run->op;
  GcalConferenceManager *self = g_task_get_source_object (task); g_autoptr (GError) error = NULL;
  guint cursor = op->split_action_index;
  g_autoptr (GHashTable) source_before = split_expected (run, FALSE, cursor);
  g_autoptr (GHashTable) future_before = split_expected (run, TRUE, cursor);
  /* A choice covers what the user saw: changed since, it lapses and they are
   * asked again (an action in flight while finishing is told first). */
  if (op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO)
    {
      if (!split_consent_holds (run)) { split_wait_for_choice (task, source_before, future_before); return; }
      split_undo_step (task); return;
    }
  if (split_fused_cut (op) && cursor < g_variant_n_children (op->split_actions))
    {
      /* #69: a later meeting Google dropped when it ended the series is
       * removed already: that REMOVE is applied, and never sent. */
      g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, cursor);
      const char *branch, *rid; guint kind;
      if (split_action_target (action, &branch, &rid, &kind) &&
          !g_strcmp0 (branch, "source") && *rid && kind == GCAL_CALENDAR_WRITE_REMOVE && !g_hash_table_contains (run->split->source_seen, rid))
        { run->split->recovering = FALSE; split_action_confirmed (task); return; }
    }
  gboolean source_matches = split_maps_equal (run, source_before, run->split->source_seen, FALSE, cursor);
  gboolean future_matches = !cursor || split_maps_equal (run, future_before, run->split->future_seen, TRUE, cursor);
  gboolean finishing = op->split_choice == GCAL_CONFERENCE_SPLIT_FINISH;
  if (run->split->recovering && op->split_actions && finishing)
    {
      /* Finishing overwrites other changes, so the action in flight is told by
       * what exists: a CREATE seen, a REMOVE gone, an UPDATE holding its text. */
      g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, cursor);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      gboolean future = !g_strcmp0 (parsed.branch, "future");
      GHashTable *seen = future ? run->split->future_seen : run->split->source_seen;
      const char *now = seen ? g_hash_table_lookup (seen, parsed.rid) : NULL;
      g_autofree char *after = split_rebased_snapshot (op, parsed.desired_ics, future);
      gboolean applied = parsed.kind == GCAL_CALENDAR_WRITE_CREATE ? now != NULL :
                         parsed.kind == GCAL_CALENDAR_WRITE_REMOVE ? (*parsed.rid ? !now : !seen || !g_hash_table_size (seen)) :
                         now && split_record_matches (run, parsed.rid, after, now, future, cursor + 1);
      if (applied) { split_action_confirmed (task); return; }
      /* A Meet occurrence's change not seen yet is asked of Google again,
       * which never sends it twice (#76). */
      if (parsed.kind == GCAL_CALENDAR_WRITE_CREATE && !split_fused_amendment (op, action)) { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
      run->split->recovering = FALSE;
    }
  if (finishing && !run->split->recovering && !split_consent_holds (run))
    { split_wait_for_choice (task, source_before, future_before); return; }
  if (run->split->recovering && op->split_actions)
    {
      g_autoptr (GHashTable) source_after = split_expected (run, FALSE, cursor + 1);
      g_autoptr (GHashTable) future_after = split_expected (run, TRUE, cursor + 1);
      if (split_maps_equal (run, source_after, run->split->source_seen, FALSE, cursor + 1) &&
          split_maps_equal (run, future_after, run->split->future_seen, TRUE, cursor + 1))
        { split_action_confirmed (task); return; }
      g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, cursor);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      /* After an edit made elsewhere the bytes never match: an action is
       * recognized by what it changes. An UPDATE's own fields count as changed
       * against the state before it, and a CREATE or REMOVE changes which
       * records exist, so at most one of these holds. A CREATE not seen is
       * never sent again: the read may not show it yet. A Meet occurrence's
       * change is asked of Google again instead, which never sends it twice
       * (#76). */
      if (split_edit_is_safe (run, source_after, run->split->source_seen, FALSE, cursor + 1) &&
          split_edit_is_safe (run, future_after, run->split->future_seen, TRUE, cursor + 1))
        { split_action_confirmed (task); return; }
      if ((parsed.kind == GCAL_CALENDAR_WRITE_CREATE && !split_fused_amendment (op, action)) ||
          !(source_matches || split_edit_is_safe (run, source_before, run->split->source_seen, FALSE, cursor)) ||
          !(future_matches || split_edit_is_safe (run, future_before, run->split->future_seen, TRUE, cursor)))
        { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
      run->split->recovering = FALSE;
    }
  gboolean edited_elsewhere = !source_matches || !future_matches;
  /* An edit made elsewhere that leaves alone what the split writes and relies
   * on (#11) lets it go on: the remaining writes keep that edit. */
  if ((!source_matches || !future_matches) && op->split_actions && !finishing &&
      (source_matches || split_edit_is_safe (run, source_before, run->split->source_seen, FALSE, cursor)) &&
      (future_matches || split_edit_is_safe (run, future_before, run->split->future_seen, TRUE, cursor)))
    source_matches = future_matches = TRUE;
  /* Cancelling a split an edit stopped before it wrote anything: nothing is
   * in the calendar to undo. Its room stays recorded as owned, under the
   * planned future UID, for an explicit cleanup only. */
  if (edited_elsewhere && op->split_actions && !cursor && !op->split_future_committed &&
      !split_bound (op) && cancel_requested (task))
    {
      op->cancel_requested = TRUE;
      if (!op->resource) { if (transition (task, GCAL_CONFERENCE_OPERATION_DONE)) finish_run (task, NULL); return; }
      g_autoptr (GVariant) first = g_variant_get_child_value (op->split_actions, 0);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (first, &parsed, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      if (!gcal_conference_store_keep_staged_split_room (self->store, op, parsed.uid, parsed.desired_ics, &error)) { finish_run (task, g_steal_pointer (&error)); return; }
      finish_run (task, NULL);
      return;
    }
  if (!source_matches || !future_matches)
    {
      if (source_matches && !future_matches && split_refresh_future (task)) return;
      if (!op->split_actions) { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
      if (!finishing) { split_wait_for_choice (task, source_before, future_before); return; }
      if (split_finish_step (task, cursor, source_before, future_before)) return;
    }
  g_autoptr (GHashTable) carried = NULL;
  /* Finishing anyway writes the plan as it is: nothing is carried. */
  if (finishing) carried = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_variant_unref);
  else if (!split_carry (run, source_before, cursor, &carried)) { split_wait_for_choice (task, source_before, future_before); return; }
  /* Every calendar action is confirmed and observed: only bookkeeping is left,
   * which a late cancellation can no longer undo. */
  if (op->split_actions && cursor == g_variant_n_children (op->split_actions)) { split_complete (task); return; }
  if (cancel_requested (task))
    {
      /* A room whose creation outcome is unknown may exist: never forget it. */
      if (cursor || op->split_future_committed || op->state == GCAL_CONFERENCE_OPERATION_SAVING || op->state == GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN ||
          (!op->resource && (op->state == GCAL_CONFERENCE_OPERATION_CREATING || op->state == GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN)))
        { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
      op->cancel_requested = TRUE;
      if (!split_freeze (task)) return;
      if (op->resource) { run->cleanup_current = TRUE; cleanup (task); }
      else if (transition (task, GCAL_CONFERENCE_OPERATION_DONE)) finish_run (task, NULL);
      return;
    }
  if (!still_eligible (task)) return;
  if (!op->split_actions)
    {
      if (run->split->recovering && (op->state == GCAL_CONFERENCE_OPERATION_SAVING || op->state == GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN))
        {
          if (op->resource && GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider))
            { if (split_freeze (task)) split_action_confirmed (task); }
          else attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
          return;
        }
      if (run->provider && !op->resource)
        {
          g_autoptr (GcalEvent) event = gcal_event_new (run->target, g_ptr_array_index (run->split->future, 0), &error);
          if (!event) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
          if (GCAL_IS_CONFERENCE_CALENDAR_SERVICE (run->provider))
            {
              if (run->split->recovering) { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
              g_autoptr (GcalEvent) payload = gcal_event_new_from_event (event);
              if (!prepare_fused_snapshots (payload, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED); return; }
              if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
              gcal_conference_calendar_service_save_async (GCAL_CONFERENCE_CALENDAR_SERVICE (run->provider), run->connection, op->account_key,
                gcal_calendar_get_source (run->target), gcal_event_get_component (payload), NULL, NULL, op->uuid, NULL, split_fused_created, g_object_ref (task));
              return;
            }
          g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (op->uuid, gcal_event_get_summary (event),
            gcal_event_get_date_start (event), gcal_event_get_date_end (event),
            g_time_zone_get_identifier (g_date_time_get_timezone (gcal_event_get_date_start (event))),
            e_cal_component_has_recurrences (g_ptr_array_index (run->split->future, 0)));
          if (run->split->recovering)
            {
              if (!(gcal_conference_provider_get_capabilities (run->provider) & GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE))
                { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
              gcal_conference_provider_reconcile_async (run->provider, run->connection, request, NULL, split_created, g_object_ref (task));
            }
          else
            {
              /* A new attempt: an earlier refusal no longer explains anything (#59). */
              run->op->refusal = GCAL_CONFERENCE_REFUSAL_NONE;
              if (!transition (task, GCAL_CONFERENCE_OPERATION_CREATING)) return;
              gcal_conference_provider_create_async (run->provider, run->connection, request, NULL, split_created, g_object_ref (task));
            }
          return;
        }
      if (!split_freeze (task)) return;
    }
  cursor = op->split_action_index;
  /* A written future record takes the edit first, one write at a time; the
   * next read checks it before the plan goes on. */
  for (guint i = 0; i < cursor; i++)
    {
      g_autoptr (GVariant) written = g_variant_get_child_value (op->split_actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (written, &parsed, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      GVariant *entry = !g_strcmp0 (parsed.branch, "future") ? g_hash_table_lookup (carried, parsed.rid) : NULL;
      if (!entry) continue;
      const char *text; g_variant_get_child (entry, 1, "&s", &text);
      g_autoptr (ECalComponent) component = e_cal_component_new_from_string (text);
      if (!component) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
      /* A calendar that keeps rewriting what is carried never settles. */
      if (run->split->carries++ >= 2 * g_variant_n_children (op->split_actions)) { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
      split_journal_carry (op, parsed.rid, entry);
      if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY)) return;
      /* A future record Google wrote takes it through Google (#79). */
      if (split_fused_future (op, written))
        {
          const char *stored; g_variant_get_child (entry, 0, "&s", &stored);
          split_fused_carry (task, component, stored, parsed.rid);
          return;
        }
      gcal_calendar_write_backend_run_guarded_async (gcal_manager_get_write_backend (self->calendar_manager), GCAL_CALENDAR_WRITE_UPDATE,
        run->target, NULL, component, parsed.mod, NULL, split_carried, g_object_ref (task));
      return;
    }
  if (cursor == g_variant_n_children (op->split_actions)) { split_complete (task); return; }
  g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, cursor);
  GcalConferenceSplitAction parsed;
  if (!gcal_conference_split_action_parse (action, &parsed, NULL)) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  const char *branch = parsed.branch, *desired = parsed.desired_ics, *before = parsed.before_ics, *action_rid = parsed.rid;
  guint kind = parsed.kind, mod = parsed.mod;
  if (parsed.calendar_bound) { attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME); return; }
  g_autofree char *snapshot = split_rebased_snapshot (op, kind == GCAL_CALENDAR_WRITE_REMOVE ? before : desired, !g_strcmp0 (branch, "future"));
  const char *planned = !g_strcmp0 (branch, "source") && kind == GCAL_CALENDAR_WRITE_UPDATE && source_before ? g_hash_table_lookup (source_before, action_rid) : NULL;
  const char *observed = planned && run->split->source_seen ? g_hash_table_lookup (run->split->source_seen, action_rid) : NULL;
  /* Finishing anyway writes the plan (with the attendees as they are), never
   * a rebase: the user chose to overwrite, so nothing is guarded either. */
  g_autoptr (GHashTable) edited = observed && !finishing ? split_changed_fields (planned, observed) : NULL;
  if (edited && g_hash_table_size (edited))
    {
      /* Edited elsewhere, safely (checked above): keep that edit. */
      g_free (snapshot);
      snapshot = split_rebase (observed, before, desired);
    }
  GVariant *carry = !g_strcmp0 (branch, "future") ? g_hash_table_lookup (carried, action_rid) : NULL;
  if (carry)
    {
      g_free (snapshot); g_variant_get_child (carry, 1, "s", &snapshot);
      split_journal_carry (op, action_rid, carry);
    }
  /* A write that keeps an edit made elsewhere was decided on a read; it must
   * not overwrite a change landing after that read. The future master's
   * CREATE makes a new UID: nothing there to overwrite. */
  run->split->guarded = !(kind == GCAL_CALENDAR_WRITE_CREATE && !*action_rid) && (carry || (edited && g_hash_table_size (edited)));
  if (run->split->guarded && run->split->carries++ >= 2 * g_variant_n_children (op->split_actions))
    { attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); return; }
  GHashTable *branch_seen = !g_strcmp0 (branch, "future") ? run->split->future_seen : run->split->source_seen;
  const char *seen_now = branch_seen ? g_hash_table_lookup (branch_seen, action_rid) : NULL;
  if (finishing && kind == GCAL_CALENDAR_WRITE_UPDATE && seen_now && snapshot)
    {
      /* Finishing writes the plan, its attendees as they are now. */
      char *kept = split_keep_attendees (snapshot, NULL, seen_now, NULL);
      g_free (snapshot); snapshot = kept;
    }
  const char *moving = finishing && kind == GCAL_CALENDAR_WRITE_CREATE && !g_strcmp0 (branch, "future") && *action_rid && run->split->source_seen
    ? g_hash_table_lookup (run->split->source_seen, action_rid) : NULL;
  if (moving && snapshot)
    {
      /* A meeting moving into the future series keeps the replies made to it
       * in the source series, which the plan removes next. */
      char *kept = split_keep_attendees (snapshot, snapshot, NULL, moving);
      g_free (snapshot); snapshot = kept;
    }
  g_autoptr (ECalComponent) component = snapshot ? e_cal_component_new_from_string (snapshot) : NULL;
  if (!component) { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return; }
  /* A planned UPDATE raising SEQUENCE (the truncation) must stay above what
   * the calendar holds now: a rebase keeps the observed revision, and an edit
   * or a choice's rewrite may have raised it since the plan. */
  if (kind == GCAL_CALENDAR_WRITE_UPDATE && split_sequence (desired) > split_sequence (before) &&
      seen_now && split_sequence (seen_now) >= e_cal_component_get_sequence (component))
    split_newer_revision (component, seen_now);
  /* The past series of an owned Meet room is Google's event (#68). */
  if (!g_strcmp0 (branch, "source") && kind == GCAL_CALENDAR_WRITE_UPDATE && !*action_rid && meet_event_room (op->previous_resource))
    {
      split_fused_truncate (task, component, seen_now ? seen_now : before);
      return;
    }
  /* And a later meeting it kept once ended is Google's occurrence (#69). */
  if (!g_strcmp0 (branch, "source") && kind == GCAL_CALENDAR_WRITE_REMOVE && *action_rid && split_fused_cut (op))
    {
      split_fused_cancel (task, action_rid);
      return;
    }
  /* A modified meeting of the future Meet series is the new series' (#76). */
  if (split_fused_amendment (op, action))
    {
      split_fused_amend (task, component, action_rid);
      return;
    }
  if (!transition (task, GCAL_CONFERENCE_OPERATION_SAVING)) return;
  g_autofree char *rid = split_rid (run->split, component);
  GcalCalendarWriteKind transport_kind = kind == GCAL_CALENDAR_WRITE_CREATE && rid && *rid ? GCAL_CALENDAR_WRITE_UPDATE : kind;
  /* Never queued by EDS for later: see run_online_async. */
  (run->split->guarded ? gcal_calendar_write_backend_run_guarded_async : gcal_calendar_write_backend_run_online_async)
    (gcal_manager_get_write_backend (self->calendar_manager), transport_kind,
     run->target, NULL, component, mod, NULL, split_written, g_object_ref (task));
}
static gboolean
split_account_and_owner_match (GcalConferenceManager *self, GcalConferenceOperation *op, GcalCalendar *calendar)
{
  g_autoptr (GError) error = NULL;
  g_autofree char *account = gcal_conference_manager_dup_account_key (self, calendar, &error);
  if (!account || g_strcmp0 (account, op->account_key)) return FALSE;
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (self->store, &error);
  if (!records) return FALSE;
  for (guint i = 0; i < records->len; i++)
    {
      GcalConferenceOwned *owned = g_ptr_array_index (records, i);
      if (g_strcmp0 (owned->source_uid, op->source_uid) || g_strcmp0 (owned->event_uid, op->event_uid) || *owned->recurrence_id) continue;
      if (!op->previous_resource || g_strcmp0 (owned->account_key, op->account_key)) return FALSE;
      g_autoptr (GVariant) expected = gcal_conference_resource_serialize (op->previous_resource);
      g_autoptr (GVariant) current = gcal_conference_resource_serialize (owned->resource);
      return g_variant_equal (expected, current);
    }
  return op->previous_resource == NULL;
}
static void
split_drive (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task);
  if (run->op->calendar_committed) { split_complete (task); return; }
  ECalClient *client = run->target ? gcal_calendar_get_client (run->target) : NULL;
  if (!client || e_client_is_readonly (E_CLIENT (client)) ||
      !split_account_and_owner_match (self, run->op, run->target))
    { attention (task, GCAL_CONFERENCE_ERROR_INELIGIBLE); return; }
  if (run->op->split_actions && run->op->split_action_index == 0 && run->op->resource &&
      (run->op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT))
    {
      /* A durable fused receipt already saved this master, even if a crash
       * interrupted local ownership bookkeeping after freezing the plan. */
      split_action_confirmed (task); return;
    }
  if (run->op->split_actions && run->op->split_source_removed && run->op->split_choice != GCAL_CONFERENCE_SPLIT_UNDO &&
      run->op->split_action_index == g_variant_n_children (run->op->split_actions))
    {
      g_clear_pointer (&run->split->source_seen, g_hash_table_unref);
      run->split->source_seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
      split_complete (task); return;
    }
  run->lookup_online = e_client_is_online (E_CLIENT (client));
  gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
    run->op->event_uid, NULL, split_checked_source, g_object_ref (task));
}
static gboolean
split_restore (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task);
  run->split = split_run_new (run);
  run->split->before = split_parse_set (run->split, run->op->split_before_set_ics);
  run->split->past = split_parse_set (run->split, run->op->split_past_set_ics);
  run->split->future = split_parse_set (run->split, run->op->split_future_set_ics);
  if (!run->split->before || !run->split->before->len || !run->split->past || !run->split->future || !run->split->future->len)
    { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return FALSE; }
  run->original = gcal_event_new (run->target, g_ptr_array_index (run->split->before, 0), NULL);
  run->edited = gcal_event_new (run->target, g_ptr_array_index (run->split->future, 0), NULL);
  if (!run->original || !run->edited)
    { attention (task, GCAL_CONFERENCE_ERROR_STORAGE); return FALSE; }
  run->split->recovering = run->op->state == GCAL_CONFERENCE_OPERATION_SAVING || run->op->state == GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN ||
    run->op->state == GCAL_CONFERENCE_OPERATION_CREATING || run->op->state == GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN;
  if (run->op->connection_uuid)
    {
      run->connection = find_connection (self, run->op->connection_uuid, run->op->account_key);
      GcalConferenceProvider *provider = run->connection ? gcal_conference_manager_get_provider (self, gcal_conference_connection_get_provider (run->connection)) : NULL;
      if (!provider || !run->connection || (run->op->resource && !gcal_conference_provider_owns_resource (provider, run->connection, run->op->resource)))
        { attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED); return FALSE; }
      run->provider = g_object_ref (provider);
    }
  return TRUE;
}
static char *
split_text_without_alarms (const char *text)
{
  ICalComponent *component = text ? i_cal_component_new_from_string (text) : NULL;
  if (!component) return NULL;
  for (ICalComponent *alarm; (alarm = i_cal_component_get_first_component (component, I_CAL_VALARM_COMPONENT)); )
    { i_cal_component_remove_component (component, alarm); g_object_unref (alarm); }
  char *result = component_string (component);
  g_object_unref (component);
  return result;
}
static gboolean
split_same_without_alarms (const char *a, const char *b)
{
  g_autofree char *x = split_text_without_alarms (a), *y = split_text_without_alarms (b);
  return x && y && !g_strcmp0 (x, y);
}
static void
split_planned (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; SaveRun *run = g_task_get_task_data (task); GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  GSList *components = gcal_calendar_write_backend_lookup_series_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  run->split = split_run_new (run);
  g_autoptr (GcalConferenceSeriesSplit) plan = components ? gcal_conference_series_split_new (components,
    gcal_event_get_component (run->original), gcal_event_get_component (run->edited), run->op->saved_event_uid,
    split_resolve_zone, run->split, e_cal_client_get_default_timezone (gcal_calendar_get_client (run->target)), &error) : NULL;
  g_slist_free_full (components, g_object_unref);
  if (!plan) { finish_run (task, error ? g_steal_pointer (&error) : g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "The selected series could not be verified")); return; }
  /* With no earlier occurrence this is the whole series: splitting would give
   * it a new UID, remove the original and delete its room. Save it in place. */
  if (plan->whole_series)
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Save changes from the first meeting to all events")); return; }
  run->split->before = g_steal_pointer (&plan->source_before);
  run->split->past = g_steal_pointer (&plan->past); run->split->future = g_steal_pointer (&plan->future);
  run->op->split_source_removed = run->split->past->len == 0;
  if (run->op->previous_resource && run->split->past->len)
    {
      /* Past meetings keep their room. Where the split rewrites a past record
       * anyway, migrate only its exact old internal block to the public text;
       * untouched past meetings get no extra update. Source bytes stay as read. */
      g_autoptr (GHashTable) original = split_array_map (run->split, run->split->before);
      if (!original)
        { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "The past meetings could not be verified")); return; }
      for (guint i = 0; i < run->split->past->len; i++)
        {
          ECalComponent *component = g_ptr_array_index (run->split->past, i);
          g_autofree char *rid = split_rid (run->split, component);
          g_autofree char *text = component_string (e_cal_component_get_icalcomponent (component));
          if (!rid)
            { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "The past meetings could not be verified")); return; }
          if (!g_strcmp0 (g_hash_table_lookup (original, rid), text)) continue;
          /* An override the planner changed only by moving a fixed-time
           * reminder to the future keeps its other bytes exactly as stored,
           * like an untouched one: there is no link to migrate. */
          if (i && split_same_without_alarms (g_hash_table_lookup (original, rid), text)) continue;
          g_autoptr (GcalEvent) event = gcal_event_new (run->target, component, &error);
          /* Keep the cause: altered text is a conflict, a bad stored link is ineligible. */
          if (!event || !gcal_conference_event_migrate_legacy (event, run->op->previous_resource, &error))
            { finish_run (task, g_steal_pointer (&error)); return; }
          g_object_unref (g_ptr_array_index (run->split->past, i));
          g_ptr_array_index (run->split->past, i) = e_cal_component_clone (gcal_event_get_component (event));
        }
    }
  run->op->split_before_set_ics = split_set_string (run->split, run->split->before);
  run->op->split_past_set_ics = split_set_string (run->split, run->split->past);
  if (!run->op->split_before_set_ics || !run->op->split_past_set_ics)
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The series timezone cannot be resolved safely")); return; }
  g_clear_object (&run->original); run->original = gcal_event_new (run->target, g_ptr_array_index (run->split->before, 0), NULL);
  if (!run->original)
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "The original series event could not be loaded")); return; }
  for (guint i = 0; i < run->split->future->len; i++)
    {
      g_autoptr (GcalEvent) event = gcal_event_new (run->target, g_ptr_array_index (run->split->future, i), NULL);
      if (!event)
        { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "The future series event could not be loaded")); return; }
      g_autofree char *uri = gcal_conference_event_dup_join_uri (event);
      if (run->op->previous_resource || run->choice->kind != GCAL_CONFERENCE_CHOICE_KEEP)
        {
          const char *expected = run->op->previous_resource ? run->op->previous_resource->join_uri : uri;
          if (uri && !run->op->previous_resource && run->choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION && !run->choice->replace_external)
            { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Future conference details cannot be preserved")); return; }
          if (!gcal_conference_event_prepare_replacement (event, expected, &error))
            { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Future conference details cannot be preserved")); return; }
          g_object_unref (g_ptr_array_index (run->split->future, i));
          g_ptr_array_index (run->split->future, i) = e_cal_component_clone (gcal_event_get_component (event));
        }
    }
  run->op->split_future_set_ics = split_set_string (run->split, run->split->future);
  if (!run->op->split_future_set_ics)
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "The series timezone cannot be resolved safely")); return; }
  g_free (run->op->before_ics); run->op->before_ics = event_string (run->original);
  g_clear_object (&run->edited); run->edited = gcal_event_new (run->target, g_ptr_array_index (run->split->future, 0), NULL);
  if (!run->edited)
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "The future series event could not be loaded")); return; }
  g_free (run->op->desired_ics); run->op->desired_ics = event_string (run->edited);
  GcalEventOrganizer *old_organizer = gcal_event_get_organizer (run->original), *new_organizer = gcal_event_get_organizer (run->edited);
  if (old_organizer && (!new_organizer ||
      !e_cal_util_email_addresses_equal (gcal_event_organizer_get_uri (old_organizer), gcal_event_organizer_get_uri (new_organizer)) ||
      g_strcmp0 (gcal_event_organizer_get_sent_by (old_organizer), gcal_event_organizer_get_sent_by (new_organizer))))
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "The original organizer cannot be changed")); return; }
  if (!split_account_and_owner_match (self, run->op, run->target))
    { finish_run (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "The original calendar account or meeting ownership changed")); return; }
  if (!gcal_conference_store_save_operation (self->store, run->op, &error)) { finish_run (task, g_steal_pointer (&error)); return; }
  g_list_store_append (self->pending, run->op);
  watch_cancellation (task);
  start_checks (task);
}
static void
split_start (GTask *task, GcalEvent *original, GcalEvent *edited, GcalCalendar *target, const GcalConferenceChoice *choice)
{
  GcalConferenceManager *self = g_task_get_source_object (task); g_autoptr (GError) error = NULL;
  const char *source = e_source_get_uid (gcal_calendar_get_source (gcal_event_get_calendar (original)));
  const char *uid = e_cal_component_get_uid (gcal_event_get_component (original));
  if (g_strcmp0 (source, e_source_get_uid (gcal_calendar_get_source (target))) ||
      g_strcmp0 (uid, e_cal_component_get_uid (gcal_event_get_component (edited))) || has_pending_event_operation (self, original, GCAL_RECURRENCE_MOD_ALL))
    { reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Resolve pending operations and keep future meetings in their original calendar"); return; }
  g_autofree char *key = event_key (source, uid, "");
  if (g_hash_table_contains (self->running, key) ||
      has_running_event_operation (self, source, uid, "", GCAL_RECURRENCE_MOD_ALL, NULL))
    { reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "A whole-series operation is already running"); return; }
  SaveRun *run = g_new0 (SaveRun, 1); run->op = gcal_conference_operation_new ();
  run->original = gcal_event_new_from_event (original); run->edited = gcal_event_new_from_event (edited);
  run->target = g_object_ref (target); run->choice = gcal_conference_choice_copy (choice);
  run->key = g_steal_pointer (&key); run->intent = event_string (edited); run->waiters = g_ptr_array_new_with_free_func (g_object_unref);
  g_task_set_task_data (task, run, (GDestroyNotify) save_run_free);
  GcalConferenceOperation *op = run->op; op->split_series = TRUE; op->source_uid = g_strdup (source); op->target_uid = g_strdup (source);
  op->event_uid = g_strdup (uid); op->recurrence_id = g_strdup (""); op->mod = GCAL_RECURRENCE_MOD_ALL;
  op->write_kind = GCAL_CALENDAR_WRITE_UPDATE; op->choice_kind = choice->kind; op->intent_ics = event_string (edited);
  op->saved_event_uid = g_uuid_string_random (); op->account_key = gcal_conference_manager_dup_account_key (self, target, &error);
  if (!op->account_key) { g_task_return_error (task, g_steal_pointer (&error)); return; }
  op->previous_resource = gcal_conference_store_lookup_owned (self->store, source, uid, "", NULL, &error);
  if (error || !op->account_key) { g_task_return_error (task, error ? g_steal_pointer (&error) : g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Original calendar account is unavailable")); return; }
  const char *connection = choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION ? choice->connection_uuid :
    choice->kind == GCAL_CONFERENCE_CHOICE_KEEP && op->previous_resource ? op->previous_resource->connection_uuid : NULL;
  if (connection)
    {
      run->connection = find_connection (self, connection, op->account_key);
      GcalConferenceProvider *provider = run->connection ? gcal_conference_manager_get_provider (self, gcal_conference_connection_get_provider (run->connection)) : NULL;
      if (!provider || !run->connection || !(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE) ||
          !(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) ||
          (choice->kind == GCAL_CONFERENCE_CHOICE_KEEP && !gcal_conference_provider_owns_resource (provider, run->connection, op->previous_resource)))
        { reject_save (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Use the original assigned conference host for this supported future series"); return; }
      if (GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider))
        {
          g_autofree char *bound = gcal_conference_store_dup_workstation_account (self->store, connection, &error);
          if (g_strcmp0 (bound, op->account_key)) { reject_save (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Use the calendar-bound connection for this account"); return; }
        }
      run->provider = g_object_ref (provider); op->connection_uuid = g_strdup (connection);
    }
  g_hash_table_insert (self->running, g_strdup (run->key), g_object_ref (task));
  gcal_calendar_write_backend_lookup_series_async (gcal_manager_get_write_backend (self->calendar_manager), target, uid, NULL, split_planned, g_object_ref (task));
}

/* Only a series with a managed conference, or one gaining a new room, needs an
 * independent future series. Other this-and-future edits stay native. */
gboolean
gcal_conference_manager_splits_future (GcalConferenceManager *self, GcalEvent *original, const GcalConferenceChoice *choice, GError **error)
{
  if (choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION)
    return TRUE;
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (self->store,
    e_source_get_uid (gcal_calendar_get_source (gcal_event_get_calendar (original))),
    e_cal_component_get_uid (gcal_event_get_component (original)), "", NULL, error);
  return owned != NULL;
}
void
gcal_conference_manager_save_async (GcalConferenceManager *self, GcalEvent *original, GcalEvent *edited, GcalCalendar *target, const GcalConferenceChoice *choice, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  GcalCalendar *source = original ? gcal_event_get_calendar (original) : target;
  ECalClient *client = gcal_calendar_get_client (target);
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (edited));
  const char *uid = e_cal_component_get_uid (gcal_event_get_component (edited));
  g_autofree char *key = event_key (e_source_get_uid (gcal_calendar_get_source (source)), uid, rid);
  g_autofree char *intent = event_string (edited);
  SaveRun *run;
  GTask *active;

  g_task_set_source_tag (task, gcal_conference_manager_save_async);
  g_task_set_check_cancellable (task, FALSE);
  if (cancel && g_cancellable_is_cancelled (cancel))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Calendar save was cancelled");
      return;
    }
  if (!client || e_client_is_readonly (E_CLIENT (client)))
    {
      reject_save (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Calendar is unavailable or read-only");
      return;
    }
  if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && original)
    {
      gboolean split = gcal_conference_manager_splits_future (self, original, choice, &error);
      if (error)
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      if (split)
        {
          split_start (task, original, edited, target, choice);
          return;
        }
    }
  active = g_hash_table_lookup (self->running, key);
  if (active)
    {
      SaveRun *pending = g_task_get_task_data (active);
      if (pending->op->removing || pending->op->cleanup_only || pending->op->split_series ||
          pending->choice->replace_external != choice->replace_external ||
          g_strcmp0 (pending->intent, intent) || pending->choice->kind != choice->kind ||
          g_strcmp0 (pending->choice->connection_uuid, choice->connection_uuid) || pending->op->mod != mod ||
          g_strcmp0 (pending->op->target_uid, e_source_get_uid (gcal_calendar_get_source (target))))
        reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Another save is pending for this event");
      else
        g_ptr_array_add (pending->waiters, g_object_ref (task));
      return;
    }
  if (has_running_event_operation (self, e_source_get_uid (gcal_calendar_get_source (source)), uid, rid, mod, NULL))
    {
      reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Another save is pending for this event");
      return;
    }
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    {
      g_autoptr (GcalConferenceOperation) pending = g_list_model_get_item (G_LIST_MODEL (self->pending), i);
      g_autofree char *pending_key = event_key (pending->source_uid, pending->event_uid, pending->recurrence_id);
      gboolean same_event = g_str_equal (key, pending_key);
      gboolean overlapping = operation_overlaps_event (pending, e_source_get_uid (gcal_calendar_get_source (source)), uid, rid, mod);
      if (overlapping)
        {
          /* Only an identical staged intent can observe the previous result;
           * a changed edit must never be reported as already saved. */
          if (!same_event || pending->removing || pending->cleanup_only || pending->split_series ||
              g_strcmp0 (pending->intent_ics, intent) || pending->choice_kind != choice->kind ||
              pending->mod != mod || g_strcmp0 (pending->target_uid, e_source_get_uid (gcal_calendar_get_source (target))) ||
              (choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION && g_strcmp0 (pending->connection_uuid, choice->connection_uuid)))
            reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Resolve the pending conference operation before changing this event");
          else
            g_task_return_pointer (task, g_object_ref (pending), g_object_unref);
          return;
        }
    }
  op->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (source)));
  op->event_uid = g_strdup (uid);
  op->recurrence_id = g_strdup (rid ? rid : "");
  op->target_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (target)));
  op->mod = mod;
  op->before_ics = original ? event_string (original) : NULL;
  op->desired_ics = g_strdup (intent);
  op->intent_ics = g_strdup (intent);
  op->choice_kind = choice->kind;
  op->write_kind = !original ? GCAL_CALENDAR_WRITE_CREATE : g_strcmp0 (op->source_uid, op->target_uid) ? GCAL_CALENDAR_WRITE_MOVE
                                                                                                       : GCAL_CALENDAR_WRITE_UPDATE;
  if (op->write_kind == GCAL_CALENDAR_WRITE_MOVE &&
      (e_cal_component_has_recurrences (gcal_event_get_component (edited)) || e_cal_util_component_is_instance (e_cal_component_get_icalcomponent (gcal_event_get_component (edited)))))
    {
      reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Moving recurring events between calendars is not supported without a complete series transfer");
      return;
    }
  op->previous_resource = gcal_conference_store_lookup_owned (self->store, op->source_uid, uid, op->recurrence_id, NULL, &error);
  if (error)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  run = g_new0 (SaveRun, 1);
  run->op = g_object_ref (op);
  run->target = g_object_ref (target);
  run->original = original ? gcal_event_new_from_event (original) : NULL;
  run->edited = gcal_event_new_from_event (edited);
  run->choice = gcal_conference_choice_copy (choice);
  run->waiters = g_ptr_array_new_with_free_func (g_object_unref);
  run->key = g_steal_pointer (&key);
  run->intent = g_steal_pointer (&intent);
  run->first_attempt = TRUE;
  g_task_set_task_data (task, run, (GDestroyNotify) save_run_free);
  gboolean recurring = e_cal_component_has_recurrences (gcal_event_get_component (edited)) || (rid && *rid);
  g_autofree char *original_rid = original ? e_cal_component_get_recurid_as_string (gcal_event_get_component (original)) : NULL;
  gboolean original_recurring = original && (e_cal_component_has_recurrences (gcal_event_get_component (original)) || (original_rid && *original_rid));
  gboolean ordinary_occurrence = original_recurring && recurring && mod != GCAL_RECURRENCE_MOD_ALL &&
                                 choice->kind == GCAL_CONFERENCE_CHOICE_KEEP && g_strcmp0 (op->source_uid, op->target_uid) == 0;
  if (ordinary_occurrence)
    {
      /* Calendar-only occurrence edits do not need conference credentials and
       * must not rewrite or duplicate the master series ownership record. */
      op->preserve_ownership = TRUE;
      g_clear_pointer (&op->previous_resource, gcal_conference_resource_free);
    }
  if (choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION || (op->previous_resource && choice->kind == GCAL_CONFERENCE_CHOICE_KEEP))
    {
      const char *selected = choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION ? choice->connection_uuid : op->previous_resource->connection_uuid;
      op->account_key = gcal_conference_manager_dup_account_key (self, target, &error);
      run->connection = op->account_key ? find_connection (self, selected, op->account_key) : NULL;
      if (!run->connection)
        {
          reject_save (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "This conference host is not assigned to the selected calendar account");
          return;
        }
      op->connection_uuid = g_strdup (selected);
      GcalConferenceProvider *provider = g_hash_table_lookup (self->providers, gcal_conference_connection_get_provider (run->connection));
      if (!provider)
        {
          reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This conference provider is unavailable");
          return;
        }
      run->provider = g_object_ref (provider);
      if (GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider))
        {
          g_autofree char *bound = gcal_conference_store_dup_workstation_account (self->store, selected, NULL);
          if (g_strcmp0 (bound, op->account_key))
            { reject_save (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Use the conference connection belonging to this workstation calendar account"); return; }
          if (op->write_kind == GCAL_CALENDAR_WRITE_MOVE)
            { reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Calendar-bound conferences must remain in their original calendar"); return; }
          gboolean original_series = original && e_cal_component_has_recurrences (gcal_event_get_component (original));
          if ((recurring || original_series || (original_rid && *original_rid)) &&
              (!(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) ||
               (rid && *rid) || (original_rid && *original_rid) || mod != GCAL_RECURRENCE_MOD_ALL))
            { reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Save conference changes on the entire supported recurring series"); return; }
          if (op->previous_resource && !!(op->previous_resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != original_series)
            { reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Recorded conference scope does not match the original calendar event"); return; }
        }
      if (op->previous_resource && g_strcmp0 (selected, op->previous_resource->connection_uuid) == 0)
        {
          if (!gcal_conference_provider_owns_resource (provider, run->connection, op->previous_resource))
            {
              reject_save (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Conference ownership cannot be transferred");
              return;
            }
          op->resource = gcal_conference_resource_copy (op->previous_resource);
        }
      else if (!(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE))
        {
          reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Conference creation is unavailable");
          return;
        }
      if (!op->resource && recurring && !(gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK))
        {
          reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This provider does not support a shared recurring-series conference");
          return;
        }
      if (!op->resource && (gcal_event_get_all_day (edited) || !gcal_event_get_date_start (edited) ||
                            !gcal_event_get_date_end (edited) || g_date_time_compare (gcal_event_get_date_start (edited), gcal_event_get_date_end (edited)) >= 0))
        {
          reject_save (task, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Choose meeting start and end times before adding a conference");
          return;
        }
      if (!op->resource && !op->previous_resource)
        {
          g_autofree char *external = gcal_conference_event_dup_join_uri (run->edited);
          if (external && !choice->replace_external)
            {
              reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Confirm replacement of the existing conference link");
              return;
            }
          if (!gcal_conference_event_prepare_replacement (run->edited, external, &error))
            {
              g_task_return_error (task, g_steal_pointer (&error));
              return;
            }
          g_free (op->desired_ics);
          op->desired_ics = event_string (run->edited);
        }
    }
  if (op->previous_resource && (op->previous_resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) &&
      (!same_resource (op->previous_resource, op->resource) || op->write_kind == GCAL_CALENDAR_WRITE_MOVE))
    { reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This conference is part of its calendar event; create a new event to change its service or calendar"); return; }
  if (op->previous_resource && !same_resource (op->previous_resource, op->resource) && choice->kind != GCAL_CONFERENCE_CHOICE_KEEP)
    {
      if (!gcal_conference_event_remove (run->edited, op->previous_resource, &error))
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      g_free (op->desired_ics);
      op->desired_ics = event_string (run->edited);
    }
  if ((op->resource || op->previous_resource || choice->kind == GCAL_CONFERENCE_CHOICE_CONNECTION) &&
      (e_cal_component_has_recurrences (gcal_event_get_component (edited)) || (rid && *rid)) && mod != GCAL_RECURRENCE_MOD_ALL)
    {
      reject_save (task, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Conference changes for recurring events require the entire series");
      return;
    }
  if (op->resource && !op->preserve_ownership &&
      !(op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT))
    {
      /* Refresh only the desired copy. A notes-only save must also migrate an
       * exact legacy block before any provider or calendar side effect. */
      if (!gcal_conference_event_apply (run->edited, op->resource, &error))
        { g_task_return_error (task, g_steal_pointer (&error)); return; }
      g_free (op->desired_ics);
      op->desired_ics = event_string (run->edited);
    }
  /* Persist intent before asynchronous organizer/revision authorization. */
  if (!gcal_conference_store_save_operation (self->store, op, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_list_store_append (self->pending, op);
  g_hash_table_insert (self->running, g_strdup (run->key), g_object_ref (task));
  watch_cancellation (task);
  start_checks (task);
}
GcalConferenceOperation *
gcal_conference_manager_save_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_save_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
GListModel *
gcal_conference_manager_list_for_account (GcalConferenceManager *self, const char *account)
{
  return gcal_conference_store_list_connections (self->store, account, NULL);
}
GListModel *
gcal_conference_manager_get_pending_operations (GcalConferenceManager *self)
{
  return G_LIST_MODEL (self->pending);
}
void
gcal_conference_manager_add_provider (GcalConferenceManager *self, GcalConferenceProvider *provider)
{
  g_hash_table_replace (self->providers, g_strdup (gcal_conference_provider_get_id (provider)), g_object_ref (provider));
}
static void
gcal_conference_manager_finalize (GObject *object)
{
  GcalConferenceManager *self = GCAL_CONFERENCE_MANAGER (object);
  g_clear_object (&self->oauth);
  g_clear_object (&self->store);
  g_clear_object (&self->calendar_manager);
  g_clear_object (&self->sources);
  g_clear_object (&self->pending);
  g_hash_table_unref (self->providers);
  g_hash_table_unref (self->running);
  g_hash_table_unref (self->connection_requests);
  G_OBJECT_CLASS (gcal_conference_manager_parent_class)->finalize (object);
}
static void
gcal_conference_manager_class_init (GcalConferenceManagerClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_conference_manager_finalize;
}
static void
gcal_conference_manager_init (GcalConferenceManager *self)
{
  self->providers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  self->running = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  self->connection_requests = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->pending = g_list_store_new (GCAL_TYPE_CONFERENCE_OPERATION);
}
GcalConferenceManager *
gcal_conference_manager_new (GcalConferenceStore *store, GcalManager *calendar_manager, GListModel *sources, GError **error)
{
  g_autoptr (GcalConferenceManager) self = g_object_new (GCAL_TYPE_CONFERENCE_MANAGER, NULL);
  g_autoptr (GListModel) pending = gcal_conference_store_list_pending (store, error);
  if (!pending)
    return NULL;
  self->store = g_object_ref (store);
  self->calendar_manager = g_object_ref (calendar_manager);
  self->sources = sources ? g_object_ref (sources) : NULL;
  for (guint i = 0; i < g_list_model_get_n_items (pending); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (pending, i);
      g_list_store_append (self->pending, op);
    }
  return g_steal_pointer (&self);
}

static void
remove_snapshot_async (GcalConferenceManager *self, GcalEvent *event, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  GcalCalendar *calendar = gcal_event_get_calendar (event);
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (event));
  SaveRun *run = g_new0 (SaveRun, 1);
  g_task_set_source_tag (task, gcal_conference_manager_remove_async);
  g_task_set_check_cancellable (task, FALSE);
  op->source_uid = g_strdup (e_source_get_uid (gcal_calendar_get_source (calendar)));
  op->target_uid = g_strdup (op->source_uid);
  op->event_uid = g_strdup (e_cal_component_get_uid (gcal_event_get_component (event)));
  op->recurrence_id = g_strdup (rid ? rid : "");
  op->before_ics = event_string (event);
  op->desired_ics = g_strdup (op->before_ics);
  op->mod = mod;
  op->write_kind = GCAL_CALENDAR_WRITE_REMOVE;
  op->removing = TRUE;
  /* An occurrence removal never revokes the series meeting, including a master
   * snapshot passed with THIS_ONLY by the normal recurrence UI. One with a
   * RECURRENCE-ID changes no ownership at all, a stored occurrence's too:
   * its commit only ends the operation (#38). */
  op->preserve_ownership = (rid && *rid) ||
                           (mod != GCAL_RECURRENCE_MOD_ALL && e_cal_component_has_recurrences (gcal_event_get_component (event)));
  if (!op->preserve_ownership)
    op->previous_resource = gcal_conference_store_lookup_owned (self->store, op->source_uid, op->event_uid, "", NULL, &error);
  run->op = g_object_ref (op);
  run->target = g_object_ref (calendar);
  run->original = gcal_event_new_from_event (event);
  run->edited = gcal_event_new_from_event (event);
  run->choice = g_new0 (GcalConferenceChoice, 1);
  run->waiters = g_ptr_array_new_with_free_func (g_object_unref);
  run->key = event_key (op->source_uid, op->event_uid, op->recurrence_id);
  run->intent = g_strdup (op->desired_ics);
  g_task_set_task_data (task, run, (GDestroyNotify) save_run_free);
  if (error)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  if (has_pending_event_operation (self, event, mod) || g_hash_table_contains (self->running, run->key) ||
      has_running_event_operation (self, op->source_uid, op->event_uid, op->recurrence_id, mod, NULL))
    {
      reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Resolve the pending calendar operation before removing this event");
      return;
    }
  if (cancel && g_cancellable_is_cancelled (cancel))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Calendar removal was cancelled");
      return;
    }
  if (!gcal_conference_store_save_operation (self->store, op, &error))
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_list_store_append (self->pending, op);
  g_hash_table_insert (self->running, g_strdup (run->key), g_object_ref (task));
  watch_cancellation (task);
  start_checks (task);
}
static void
on_series_removal_finished (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  GcalConferenceOperation *op = g_task_propagate_pointer (G_TASK (result), &error);
  if (op)
    g_task_return_pointer (task, op, g_object_unref);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}
static ICalTimezone *
resolve_calendar_timezone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  ECalClient *client = data;
  if (!tzid || !*tzid)
    return client ? e_cal_client_get_default_timezone (client) : i_cal_timezone_get_utc_timezone ();
  if (g_str_equal (tzid, "UTC"))
    return i_cal_timezone_get_utc_timezone ();
  ICalTimezone *zone = NULL;
  if (client && E_IS_TIMEZONE_CACHE (client))
    zone = e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (client), tzid);
  if (!zone)
    zone = i_cal_timezone_get_builtin_timezone (tzid);
  if (!zone)
    zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
  if (!zone && client)
    zone = e_cal_client_tzlookup_cb (tzid, client, cancel, error);
  return zone;
}
static gboolean
instance_is_first_occurrence (GcalEvent *instance, ECalComponent *master)
{
  ECalComponentRange *range = e_cal_component_get_recurid (gcal_event_get_component (instance));
  ECalComponentDateTime *rid_datetime = range ? e_cal_component_range_get_datetime (range) : NULL;
  ICalTime *value = rid_datetime ? e_cal_component_datetime_get_value (rid_datetime) : NULL;
  GcalCalendar *calendar = gcal_event_get_calendar (instance);
  ECalClient *client = calendar ? gcal_calendar_get_client (calendar) : NULL;
  gboolean first = FALSE;

  if (master && value)
    {
      g_autoptr (ICalTime) rid = i_cal_time_clone (value);
      const char *tzid = e_cal_component_datetime_get_tzid (rid_datetime);
      if (tzid && !i_cal_time_is_date (rid) && !i_cal_time_is_utc (rid))
        {
          ICalTimezone *zone = resolve_calendar_timezone (tzid, client, NULL, NULL);
          if (zone)
            i_cal_time_set_timezone (rid, zone);
        }
      first = e_cal_util_is_first_instance (master, rid, resolve_calendar_timezone, client);
    }

  if (range)
    e_cal_component_range_free (range);
  return first;
}
static void
on_removal_master_loaded (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceManager *self = g_task_get_source_object (task);
  GcalEvent *instance = g_task_get_task_data (task);
  GcalRecurrenceModType mod = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (task), "removal-mod"));
  g_autoptr (GError) error = NULL;
  ICalComponent *ical = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (!ical)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (ical);
  g_autofree char *rid = e_cal_component_get_recurid_as_string (component);
  if ((rid && *rid) || !e_cal_component_has_recurrences (component) ||
      g_strcmp0 (e_cal_component_get_uid (component), e_cal_component_get_uid (gcal_event_get_component (instance))))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "The recurring series changed before removal");
      return;
    }
  g_autoptr (GcalEvent) master = gcal_event_new (gcal_event_get_calendar (instance), component, &error);
  if (!master)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  /* "All future" from the first occurrence leaves nothing behind: remove the
   * whole series so its shared room is revoked with it. From a later
   * occurrence the past keeps the series meeting, so remove only from here. */
  if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && !instance_is_first_occurrence (instance, component))
    {
      remove_snapshot_async (self, instance, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, g_task_get_cancellable (task), on_series_removal_finished, g_object_ref (task));
      return;
    }
  remove_snapshot_async (self, master, GCAL_RECURRENCE_MOD_ALL, g_task_get_cancellable (task), on_series_removal_finished, g_object_ref (task));
}
void
gcal_conference_manager_remove_async (GcalConferenceManager *self, GcalEvent *event, GcalRecurrenceModType mod, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (has_pending_event_operation (self, event, mod))
    {
      g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
      g_task_set_source_tag (task, gcal_conference_manager_remove_async);
      reject_save (task, GCAL_CONFERENCE_ERROR_CONFLICT, "Resolve the pending calendar operation before removing this event");
      return;
    }
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (event));
  /* "All future" on the stored master is the whole series. */
  if (mod == GCAL_RECURRENCE_MOD_THIS_AND_FUTURE && (!rid || !*rid))
    mod = GCAL_RECURRENCE_MOD_ALL;
  if ((mod != GCAL_RECURRENCE_MOD_ALL && mod != GCAL_RECURRENCE_MOD_THIS_AND_FUTURE) || !rid || !*rid)
    {
      remove_snapshot_async (self, event, mod, cancel, callback, data);
      return;
    }
  /* ALL, or all-future, from an expanded occurrence addresses the master event
   * and its series ownership. The callback decides whether "all future" from
   * this occurrence leaves any past occurrences behind. */
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_manager_remove_async);
  g_task_set_check_cancellable (task, FALSE);
  g_object_set_data (G_OBJECT (task), "removal-mod", GINT_TO_POINTER (mod));
  g_task_set_task_data (task, gcal_event_new_from_event (event), g_object_unref);
  gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (self->calendar_manager), gcal_event_get_calendar (event),
                                            e_cal_component_get_uid (gcal_event_get_component (event)), NULL, cancel, on_removal_master_loaded, g_object_ref (task));
}
GcalConferenceOperation *
gcal_conference_manager_remove_operation_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_remove_async, NULL);
  g_autoptr (GcalConferenceOperation) op = g_task_propagate_pointer (G_TASK (result), error);
  if (!op)
    return NULL;
  if (!op->calendar_committed)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                           "Calendar removal has not been confirmed");
      return NULL;
    }
  return g_steal_pointer (&op);
}

gboolean
gcal_conference_manager_remove_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_remove_operation_finish (self, result, error);
  return op != NULL;
}

typedef struct
{
  GPtrArray *operations;
  guint next;
  gboolean explicit_action;
} Recovery;
static void recover_next (GTask *task);
static void
recovery_free (Recovery *recovery)
{
  g_ptr_array_unref (recovery->operations);
  g_free (recovery);
}
static void
on_recovered (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = g_task_propagate_pointer (G_TASK (result), &error);
  if (error)
    g_task_return_error (task, g_steal_pointer (&error));
  else
    recover_next (task);
}
static void
recovery_commit (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_store_commit_saved (self->store, run->op, &error))
    {
      finish_run (task, g_steal_pointer (&error));
      return;
    }
  cleanup (task);
}
static void
on_moved_source_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  ICalComponent *component = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  if (component || !g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND))
    {
      /* The original is still there, so the event is in both calendars: the
       * move is not proven, and "the original is gone" is never offered.
       * Keeping the meeting with the original is (#35), also for a move
       * that changed its room, whose new room is then recorded for the copy
       * (#36). A failed lookup offers nothing. */
      gboolean found = component != NULL;
      g_clear_object (&component);
      attention_stop (task, GCAL_CONFERENCE_ERROR_CONFLICT, 0,
                      found ? GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED) : 0);
      return;
    }
  /* The miss proves the source copy is gone only from a calendar whose
   * absence is authoritative (a local one) and that was online when asked
   * and when it answered. A server calendar's miss may be a failed read
   * even online. Otherwise the move stays uncommitted and the room stays
   * with the source event (#32), until the user says the original is gone
   * (#34). A move that changed its room asks too (#36): "it's gone"
   * commits the new room and cleanup deletes the old one; keeping the
   * original records the new room for the copy. */
  g_autoptr (GcalCalendar) original = find_calendar (self, run->op->source_uid);
  ECalClient *client = original ? gcal_calendar_get_client (original) : NULL;
  if ((!run->lookup_online || !client || !e_client_is_online (E_CLIENT (client)) ||
       !gcal_calendar_write_backend_absence_is_authoritative (original)) &&
      run->op->outcome_choice != GCAL_CONFERENCE_OUTCOME_APPLIED)
    {
      attention_stop (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, 0, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      return;
    }
  recovery_commit (task);
}
static void
on_saved_lookup (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  ICalComponent *component = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  gboolean not_found = g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND);
  if (!component && !not_found)
    {
      finish_run (task, NULL);
      return;
    }
  if (run->op->removing)
    {
      gboolean found = component != NULL;
      g_clear_object (&component);
      /* A whole removal: the event has no RECURRENCE-ID, whatever the scope
       * it was removed with (a single event, or a series master, removed
       * with THIS_ONLY: EDS removes it whole, #38). Occurrences are judged
       * from their series instead (on_occurrences_checked). EDS meta
       * backends answer a cache miss with OBJECT_NOT_FOUND when the
       * server cannot be reached, or when reading it failed even online
       * (e-cal-meta-backend.c, ecmb_get_object_sync). As for a move (#32),
       * the miss proves the removal only from a calendar whose absence is
       * authoritative (a local one), online when asked and when it answered
       * (#29 R6, #33). Otherwise nothing is committed and the room is kept,
       * until the user says the event is gone (#34). */
      ECalClient *client = gcal_calendar_get_client (run->target);
      gboolean removed = not_found && run->lookup_online && client && e_client_is_online (E_CLIENT (client)) &&
                         gcal_calendar_write_backend_absence_is_authoritative (run->target);
      /* Found, the event was not removed: "it's removed" is never offered,
       * only keeping its meeting (#35); a choice to remove it lapses. */
      if (not_found && (removed || run->op->outcome_choice == GCAL_CONFERENCE_OUTCOME_APPLIED))
        recovery_commit (task);
      else if (found)
        attention_stop (task, run->op->outcome_choice == GCAL_CONFERENCE_OUTCOME_APPLIED ? GCAL_CONFERENCE_ERROR_CONFLICT
                                                                                         : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                        0, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      else
        attention_stop (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, 0, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      return;
    }
  g_autofree char *actual = component ? component_string (component) : NULL;
  g_clear_object (&component);
  g_autoptr (ECalComponent) expected = e_cal_component_new_from_string (run->op->desired_ics);
  if (expected && run->op->saved_event_uid)
    e_cal_component_set_uid (expected, run->op->saved_event_uid);
  g_autofree char *wanted = expected ? component_string (e_cal_component_get_icalcomponent (expected)) : NULL;
  if (!actual || !wanted || g_strcmp0 (actual, wanted))
    {
      /* Not found cannot prove that a create failed: a backend may have
       * assigned another UID before the connection was lost. */
      attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      return;
    }
  if (run->op->write_kind == GCAL_CALENDAR_WRITE_MOVE)
    {
      g_autoptr (GcalCalendar) original = find_calendar (self, run->op->source_uid);
      if (!original)
        {
          finish_run (task, NULL);
          return;
        }
      ECalClient *original_client = gcal_calendar_get_client (original);
      run->lookup_online = original_client && e_client_is_online (E_CLIENT (original_client));
      gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (self->calendar_manager), original,
                                                run->op->event_uid, *run->op->recurrence_id ? run->op->recurrence_id : NULL, NULL,
                                                on_moved_source_checked, g_object_ref (task));
    }
  else
    recovery_commit (task);
}
static void
on_reconciled_create (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  GcalConferenceResource *resource = gcal_conference_provider_reconcile_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  if (!resource)
    {
      attention (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      return;
    }
  if (!gcal_conference_provider_owns_resource (run->provider, run->connection, resource))
    {
      gcal_conference_resource_free (resource);
      attention (task, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
      return;
    }
  g_clear_pointer (&run->op->resource, gcal_conference_resource_free);
  run->op->resource = resource;
  resource->capabilities =
    (gcal_conference_provider_get_capabilities (run->provider) & ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) |
    (resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  if (!transition (task, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
    return;
  if (run->op->cancel_requested)
    {
      run->cleanup_current = TRUE;
      cleanup (task);
    }
  else
    attention (task, GCAL_CONFERENCE_ERROR_CONFLICT); /* explicit retry, no silent save */
}
static gboolean
restore_retry_snapshots (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GcalCalendar) source = find_calendar (self, run->op->source_uid);
  g_autoptr (ECalComponent) edited = run->op->desired_ics ? e_cal_component_new_from_string (run->op->desired_ics) : NULL;
  g_autoptr (ECalComponent) before = run->op->before_ics ? e_cal_component_new_from_string (run->op->before_ics) : NULL;
  if (!source || !edited || (run->op->before_ics && !before))
    {
      attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
      return FALSE;
    }
  run->edited = gcal_event_new (run->target, edited, NULL);
  if (before)
    run->original = gcal_event_new (source, before, NULL);
  if (!run->edited || (before && !run->original))
    {
      attention (task, GCAL_CONFERENCE_ERROR_STORAGE);
      return FALSE;
    }
  run->choice->kind = run->op->choice_kind;
  run->choice->connection_uuid = g_strdup (run->op->connection_uuid);
  if (run->op->connection_uuid)
    {
      run->connection = find_connection (self, run->op->connection_uuid, run->op->account_key);
      GcalConferenceProvider *provider = run->connection ? gcal_conference_manager_get_provider (self, gcal_conference_connection_get_provider (run->connection)) : NULL;
      if (!provider || !run->connection || (run->op->resource && !gcal_conference_provider_owns_resource (provider, run->connection, run->op->resource)))
        {
          attention (task, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
          return FALSE;
        }
      run->provider = g_object_ref (provider);
    }
  return TRUE;
}
/* #38: a removal of occurrences (THIS_ONLY or THIS_AND_FUTURE, with a
 * RECURRENCE-ID) whose receipt was lost, judged from its series. Its commit
 * changes no ownership and deletes no room either way: the series keeps its
 * meeting. So what the series shows settles it, on any calendar: read whole,
 * the occurrences gone are evidence, as an update found as written is, not
 * a miss. Still there, only keeping them is offered, and a choice that they
 * are gone lapses. A missing series proves the removal only as a whole
 * removal's miss does (#33); otherwise, or when the series cannot be judged,
 * only the user can tell (#34). A read that fails answers nothing: the
 * operation stays as it is, a choice made included. */
static void
occurrences_commit (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  /* Journals from before #38 may say otherwise for a stored occurrence. */
  run->op->preserve_ownership = TRUE;
  recovery_commit (task);
}
/* What the series shows cannot settle it: only the user's word can. */
static void
occurrences_unjudged (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  if (run->op->outcome_choice == GCAL_CONFERENCE_OUTCOME_APPLIED)
    occurrences_commit (task);
  else
    attention_stop (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, 0, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
}
/* The occurrence the removal named, as the check compares it (#38 review M2).
 * The journal keeps EDS's string of its RECURRENCE-ID, which drops a TZID, so
 * it is read from the snapshot taken before the removal: one in a zone is
 * passed as the UTC instant it names, never given a zone read from what the
 * calendar holds now (another client may have rewritten the same occurrence
 * in another zone). A date, a UTC time or a floating time passes as it is.
 * NULL when the snapshot does not name the journaled occurrence, or its zone
 * cannot be resolved: nothing then proves which occurrence was meant. */
static char *
removed_occurrence (SaveRun *run)
{
  ICalComponent *before = run->op->before_ics ? i_cal_component_new_from_string (run->op->before_ics) : NULL;
  ICalProperty *property = before && i_cal_component_isa (before) == I_CAL_VEVENT_COMPONENT
    ? i_cal_component_get_first_property (before, I_CAL_RECURRENCEID_PROPERTY) : NULL;
  ICalTime *rid = property ? i_cal_property_get_recurrenceid (property) : NULL;
  ICalParameter *tz = property ? i_cal_property_get_first_parameter (property, I_CAL_TZID_PARAMETER) : NULL;
  const char *tzid = tz ? i_cal_parameter_get_tzid (tz) : NULL;
  char *local = rid && i_cal_time_is_valid_time (rid) && !i_cal_time_is_null_time (rid) ? i_cal_time_as_ical_string (rid) : NULL;
  char *identity = NULL;
  gboolean named = local && !g_strcmp0 (local, run->op->recurrence_id);
  if (named && (i_cal_time_is_date (rid) || i_cal_time_is_utc (rid) || !tzid || !*tzid))
    identity = g_steal_pointer (&local);
  else if (named)
    {
      ICalTimezone *utc = i_cal_timezone_get_utc_timezone ();
      ECalClient *client = gcal_calendar_get_client (run->target);
      ICalTimezone *zone = g_str_equal (tzid, "UTC") ? utc : i_cal_timezone_get_builtin_timezone (tzid);
      if (!zone) zone = i_cal_timezone_get_builtin_timezone_from_tzid (tzid);
      if (!zone && client) zone = e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (client), tzid);
      if (zone)
        {
          ICalTime *instant = i_cal_time_new_from_timet_with_zone (i_cal_time_as_timet_with_zone (rid, zone), FALSE, utc);
          identity = i_cal_time_as_ical_string (instant);
          g_object_unref (instant);
        }
    }
  g_free (local);
  g_clear_object (&tz);
  g_clear_object (&rid);
  g_clear_object (&property);
  g_clear_object (&before);
  return identity;
}
static void
on_occurrences_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  SaveRun *run = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  GcalCalendarOccurrencesState state = GCAL_CALENDAR_OCCURRENCES_PRESENT;
  gboolean applied = run->op->outcome_choice == GCAL_CONFERENCE_OUTCOME_APPLIED;
  if (gcal_calendar_write_backend_check_occurrences_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &state, &error))
    {
      if (state == GCAL_CALENDAR_OCCURRENCES_ABSENT)
        occurrences_commit (task);
      else
        attention_stop (task, applied ? GCAL_CONFERENCE_ERROR_CONFLICT : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                        0, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      return;
    }
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    {
      /* EDS removes the whole series when nothing would be left of it. */
      ECalClient *client = gcal_calendar_get_client (run->target);
      gboolean removed = run->lookup_online && client && e_client_is_online (E_CLIENT (client)) &&
                         gcal_calendar_write_backend_absence_is_authoritative (run->target);
      if (removed || applied)
        occurrences_commit (task);
      else
        attention_stop (task, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, 0, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      return;
    }
  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
    {
      occurrences_unjudged (task);
      return;
    }
  finish_run (task, NULL);
}
/* A write whose receipt was lost: confirmed only by what the calendar holds. */
static void
recover_saved_write (GTask *task)
{
  SaveRun *run = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  ECalClient *client = gcal_calendar_get_client (run->target);
  run->lookup_online = client && e_client_is_online (E_CLIENT (client));
  if (run->op->removing && *run->op->recurrence_id)
    {
      g_autofree char *occurrence = removed_occurrence (run);
      if (!occurrence)
        occurrences_unjudged (task);
      else
        gcal_calendar_write_backend_check_occurrences_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
                                                            run->op->saved_event_uid ? run->op->saved_event_uid : run->op->event_uid,
                                                            occurrence, run->op->mod, NULL, on_occurrences_checked, g_object_ref (task));
      return;
    }
  gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (self->calendar_manager), run->target,
                                            run->op->saved_event_uid ? run->op->saved_event_uid : run->op->event_uid,
                                            *run->op->recurrence_id ? run->op->recurrence_id : NULL, NULL, on_saved_lookup, g_object_ref (task));
}
static void
recover_next (GTask *task)
{
  Recovery *recovery = g_task_get_task_data (task);
  GcalConferenceManager *self = g_task_get_source_object (task);
  if (g_task_return_error_if_cancelled (task))
    return;
  while (recovery->next < recovery->operations->len)
    {
      GcalConferenceOperation *op = g_ptr_array_index (recovery->operations, recovery->next++);
      g_autofree char *key = event_key (op->source_uid, op->event_uid, op->recurrence_id);
      if (g_hash_table_contains (self->running, key))
        continue;
      if (op->state == GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION || op->state == GCAL_CONFERENCE_OPERATION_DONE)
        continue;
      g_autoptr (GcalCalendar) calendar = find_calendar (self, op->target_uid ? op->target_uid : op->source_uid);
      /* Stopping a split's time zone follow-up needs no calendar; doing it does. */
      gboolean cleanup_only = op->rezone_pending ? (op->cancel_requested && op->calendar_committed) :
                              op->cleanup_only || op->calendar_committed || (op->cancel_requested && op->state == GCAL_CONFERENCE_OPERATION_REMOTE_READY);
      if ((!calendar || !gcal_calendar_get_client (calendar)) && !cleanup_only)
        continue; /* account may arrive later; leave the operation visible */
      g_autoptr (GTask) child = g_task_new (self, NULL, on_recovered, g_object_ref (task));
      SaveRun *run = g_new0 (SaveRun, 1);
      run->op = g_object_ref (op);
      run->target = calendar ? g_object_ref (calendar) : NULL;
      run->key = g_steal_pointer (&key);
      run->waiters = g_ptr_array_new_with_free_func (g_object_unref);
      run->choice = g_new0 (GcalConferenceChoice, 1);
      g_task_set_task_data (child, run, (GDestroyNotify) save_run_free);
      g_hash_table_insert (self->running, g_strdup (run->key), g_object_ref (child));
      if (op->rezone_pending)
        {
          rezone_retry (child);
          return;
        }
      if (op->cleanup_only)
        {
          cleanup (child);
          return;
        }
      if (op->split_series)
        {
          if (op->calendar_committed)
            split_complete (child);
          else if (split_restore (child))
            start_checks (child);
          return;
        }
      switch (op->state)
        {
        case GCAL_CONFERENCE_OPERATION_PREPARED:
          if (op->cancel_requested && !op->remote_update_attempted && (!op->resource || same_resource (op->resource, op->previous_resource)))
            {
              if (transition (child, GCAL_CONFERENCE_OPERATION_DONE))
                finish_run (child, NULL);
            }
          else if (recovery->explicit_action && restore_retry_snapshots (child))
            start_checks (child);
          else if (!recovery->explicit_action)
            attention (child, GCAL_CONFERENCE_ERROR_CONFLICT);
          break;
        case GCAL_CONFERENCE_OPERATION_CREATING:
        case GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN:
          {
            if (op->remote_update_attempted)
              {
                attention (child, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
                break;
              }
            run->connection = find_connection (self, op->connection_uuid, NULL);
            GcalConferenceProvider *provider = run->connection ? g_hash_table_lookup (self->providers,
                                                                                      gcal_conference_connection_get_provider (run->connection))
                                                               : NULL;
            gboolean can_reconcile = provider && (gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE);
            if (op->cancel_requested && !can_reconcile)
              {
                /* The user chose to stop tracking an outcome this provider
                 * cannot reconcile (or whose account is gone): nothing can
                 * look for the meeting, which may exist. Do not recreate it. */
                if (transition (child, GCAL_CONFERENCE_OPERATION_DONE))
                  finish_run (child, NULL);
                break;
              }
            /* A provider that can look is asked first, even for a cancelled
             * create (docs/development/create-reconciliation.md): a meeting it
             * finds is journaled and removed by on_reconciled_create, so
             * cancelling never orphans one. */
            if (!provider || !run->connection)
              {
                attention (child, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
                break;
              }
            run->provider = g_object_ref (provider);
            if (!can_reconcile)
              {
                attention (child, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
                break;
              }
            if (!still_eligible (child))
              break;
            g_autoptr (ECalComponent) snapshot = e_cal_component_new_from_string (op->intent_ics ? op->intent_ics : op->desired_ics);
            g_autoptr (GcalEvent) intent = snapshot ? gcal_event_new (calendar, snapshot, NULL) : NULL;
            if (!intent || !gcal_event_get_date_start (intent) || !gcal_event_get_date_end (intent))
              {
                attention (child, GCAL_CONFERENCE_ERROR_STORAGE);
                break;
              }
            g_autoptr (GcalConferenceRequest) request = gcal_conference_request_new (op->uuid,
                                                                                     gcal_event_get_summary (intent), gcal_event_get_date_start (intent), gcal_event_get_date_end (intent),
                                                                                     g_time_zone_get_identifier (g_date_time_get_timezone (gcal_event_get_date_start (intent))),
                                                                                     e_cal_component_has_recurrences (snapshot));
            gcal_conference_provider_reconcile_async (provider, run->connection, request, NULL, on_reconciled_create, g_object_ref (child));
            break;
          }
        case GCAL_CONFERENCE_OPERATION_SAVING:
        case GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN:
          if (op->calendar_committed && ((op->resource && (op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT)) ||
                                         fused_removal (run)))
            {
              /* An authoritative provider receipt is durable already. Retry
               * only local ownership bookkeeping, never the invitation. */
              recovery_commit (child);
              break;
            }
          /* A delete through the calendar service is told by the service,
           * asked again: it deletes only what it still finds, so a lost
           * receipt never cancels twice (#68). */
          if (fused_removal (run))
            {
              begin_fused_remove (child);
              break;
            }
          {
            g_autoptr (GcalConferenceResource) series = NULL;
            /* Asked again, as a whole delete is: idempotent (#68). */
            if (series_event_room (self, op, &series, NULL) && series)
              {
                begin_fused_partial_removal (child, series);
                break;
              }
          }
          if (!op->removing && op->connection_uuid)
            {
              g_autoptr (GcalConferenceConnection) conn = lookup_connection (self, op->connection_uuid, NULL);
              GcalConferenceProvider *provider = conn ? gcal_conference_manager_get_provider (self, gcal_conference_connection_get_provider (conn)) : NULL;
              if (provider && GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider))
                {
                  if (restore_retry_snapshots (child))
                    begin_fused_save (child);
                  break;
                }
            }
          if (op->rezone_intent) rezone_check (child);
          else recover_saved_write (child);
          break;
        case GCAL_CONFERENCE_OPERATION_COMMITTED:
        case GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING:
          run->cleanup_current = op->cancel_requested && !op->calendar_committed &&
                                 op->resource && !same_resource (op->resource, op->previous_resource);
          cleanup (child);
          break;
        case GCAL_CONFERENCE_OPERATION_REMOTE_READY:
          if (op->cancel_requested)
            {
              run->cleanup_current = !op->calendar_committed && op->resource &&
                                     !same_resource (op->resource, op->previous_resource);
              if (!run->cleanup_current)
                {
                  if (transition (child, GCAL_CONFERENCE_OPERATION_DONE))
                    finish_run (child, NULL);
                }
              else
                cleanup (child);
            }
          else if (recovery->explicit_action)
            {
              if (!restore_retry_snapshots (child))
                break;
              g_autoptr (GError) error = NULL;
              if (op->resource && !gcal_conference_event_apply (run->edited, op->resource, &error))
                {
                  attention (child, GCAL_CONFERENCE_ERROR_CONFLICT);
                  break;
                }
              g_free (op->desired_ics);
              op->desired_ics = event_string (run->edited);
              if (!transition (child, GCAL_CONFERENCE_OPERATION_REMOTE_READY))
                break;
              run->retry_write_only = TRUE;
              start_checks (child);
            }
          else
            attention (child, GCAL_CONFERENCE_ERROR_CONFLICT);
          break;
        default:
          attention (child, GCAL_CONFERENCE_ERROR_CONFLICT);
          break;
        }
      return;
    }
  g_task_return_boolean (task, TRUE);
}
void
gcal_conference_manager_recover_async (GcalConferenceManager *self, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  Recovery *recovery = g_new0 (Recovery, 1);
  recovery->operations = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    g_ptr_array_add (recovery->operations, g_list_model_get_item (G_LIST_MODEL (self->pending), i));
  g_task_set_source_tag (task, gcal_conference_manager_recover_async);
  g_task_set_task_data (task, recovery, (GDestroyNotify) recovery_free);
  recover_next (task);
}
gboolean
gcal_conference_manager_recover_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_recover_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

GcalConferenceStore *gcal_conference_manager_get_store (GcalConferenceManager *self) { return self->store; }
GcalConferenceProvider *gcal_conference_manager_get_provider (GcalConferenceManager *self, const char *id) { return g_hash_table_lookup (self->providers, id); }
GcalConferenceResource *
gcal_conference_manager_dup_owned (GcalConferenceManager *self, GcalEvent *event)
{
  g_autofree char *rid = e_cal_component_get_recurid_as_string (gcal_event_get_component (event));
  return gcal_conference_store_lookup_owned (self->store,
    e_source_get_uid (gcal_calendar_get_source (gcal_event_get_calendar (event))),
    e_cal_component_get_uid (gcal_event_get_component (event)), rid ? rid : "", NULL, NULL);
}
GcalConferenceResource *
gcal_conference_manager_dup_series_owned (GcalConferenceManager *self, GcalEvent *event)
{
  return gcal_conference_store_lookup_owned (self->store,
    e_source_get_uid (gcal_calendar_get_source (gcal_event_get_calendar (event))),
    e_cal_component_get_uid (gcal_event_get_component (event)), "", NULL, NULL);
}

void gcal_conference_manager_set_oauth (GcalConferenceManager *self, GcalConferenceOAuth *oauth) { g_set_object (&self->oauth, oauth); }
GListModel *gcal_conference_manager_get_calendars (GcalConferenceManager *self) { return gcal_manager_get_calendars_model (self->calendar_manager); }
gboolean gcal_conference_manager_can_connect (GcalConferenceManager *self, const char *provider_id) {
  GcalConferenceProvider *provider = gcal_conference_manager_get_provider (self, provider_id);
  return provider && (GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider) || gcal_conference_provider_has_local_auth (provider) ||
         ((gcal_conference_provider_get_capabilities (provider) & GCAL_CONFERENCE_CAPABILITY_CREATE) &&
          self->oauth && gcal_conference_oauth_is_configured (self->oauth, provider_id)));
}
static gboolean live_account (GcalConferenceManager *self, const char *account, GError **error) {
  GListModel *calendars = gcal_conference_manager_get_calendars (self);
  for (guint i = 0; i < g_list_model_get_n_items (calendars); i++) {
    g_autoptr (GcalCalendar) calendar = g_list_model_get_item (calendars, i);
    g_autofree char *key = gcal_conference_manager_dup_account_key (self, calendar, NULL);
    if (key && g_strcmp0 (key, account) == 0) return TRUE;
  }
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "This calendar account is no longer available"); return FALSE;
}
gboolean gcal_conference_manager_assign (GcalConferenceManager *self, const char *account, const char *uuid, gboolean enabled, GError **error) {
  return live_account (self, account, error) && gcal_conference_store_assign (self->store, account, uuid, enabled, error);
}
gboolean gcal_conference_manager_set_default (GcalConferenceManager *self, const char *account, const char *uuid, GError **error) {
  return live_account (self, account, error) && gcal_conference_store_set_default (self->store, account, uuid, error);
}
gboolean gcal_conference_manager_has_owned_meetings (GcalConferenceManager *self, const char *uuid) { return gcal_conference_store_has_owned_meetings (self->store, uuid); }
/* Keep connection lifecycle requests locked through persistence, not just until
 * the browser callback. A reconnect must not resurrect a concurrent Disconnect. */
static GcalConferenceConnection *
lookup_connection (GcalConferenceManager *self, const char *uuid, GError **error)
{
  g_autoptr (GListModel) all = gcal_conference_store_list_all_connections (self->store, error);
  if (!all) return NULL;
  for (guint i = 0; i < g_list_model_get_n_items (all); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (all, i);
      if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid) == 0)
        return g_steal_pointer (&connection);
    }
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Conference identity no longer exists");
  return NULL;
}
static gboolean
lock_connection_request (GcalConferenceManager *self, GTask *task, const char *uuid)
{
  if (g_hash_table_contains (self->connection_requests, uuid))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This identity is already connecting or disconnecting");
      return FALSE;
    }
  g_hash_table_add (self->connection_requests, g_strdup (uuid));
  g_task_set_task_data (task, g_strdup (uuid), g_free);
  return TRUE;
}
static void
on_manager_disconnected (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  gboolean success = GCAL_IS_CONFERENCE_OAUTH (source)
    ? gcal_conference_oauth_disconnect_finish (GCAL_CONFERENCE_OAUTH (source), result, &error)
    : gcal_conference_provider_disconnect_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  g_hash_table_remove (self->connection_requests, g_task_get_task_data (task));
  if (success) g_task_return_boolean (task, TRUE);
  else g_task_return_error (task, g_steal_pointer (&error));
}
void
 gcal_conference_manager_disconnect_async (GcalConferenceManager *self, const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_check_cancellable (task, FALSE);
  g_autoptr (GError) error = NULL;
  if (g_task_return_error_if_cancelled (task)) return;
  g_autoptr (GcalConferenceConnection) connection = lookup_connection (self, uuid, &error);
  if (!connection) { g_task_return_error (task, g_steal_pointer (&error)); return; }
  GcalConferenceProvider *provider = gcal_conference_manager_get_provider (self, gcal_conference_connection_get_provider (connection));
  gboolean local = provider && gcal_conference_provider_has_local_auth (provider);
  if (provider && GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider))
    {
      if (!lock_connection_request (self, task, uuid)) return;
      if (gcal_conference_store_disconnect (self->store, uuid, &error)) g_task_return_boolean (task, TRUE);
      else g_task_return_error (task, g_steal_pointer (&error));
      g_hash_table_remove (self->connection_requests, uuid);
      return;
    }
  if (!local && !self->oauth)
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Secure connection management is unavailable"); return; }
  if (!lock_connection_request (self, task, uuid)) return;
  if (local)
    {
      /* Persist revocation first. Failed or cancelled browser-data removal must
       * leave assignments/defaults disabled across restart, as OAuth does. */
      if (!gcal_conference_store_disconnect (self->store, uuid, &error))
        {
          g_hash_table_remove (self->connection_requests, uuid);
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      gcal_conference_provider_disconnect_async (provider, connection, cancel, on_manager_disconnected, g_object_ref (task));
    }
  else
    gcal_conference_oauth_disconnect_async (self->oauth, uuid, cancel, on_manager_disconnected, g_object_ref (task));
}
/* Needs Attention (the live pending list) has unfinished work naming this identity. */
static gboolean
live_operation_needs (GcalConferenceManager *self, const char *uuid, GError **error)
{
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (G_LIST_MODEL (self->pending), i);
      if (op->state != GCAL_CONFERENCE_OPERATION_DONE &&
          (!g_strcmp0 (op->connection_uuid, uuid) ||
           (op->resource && !g_strcmp0 (op->resource->connection_uuid, uuid)) ||
           (op->previous_resource && !g_strcmp0 (op->previous_resource->connection_uuid, uuid))))
        {
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Calendar still has unfinished changes for this identity");
          return TRUE;
        }
    }
  return FALSE;
}
gboolean
gcal_conference_manager_check_remove_connection (GcalConferenceManager *self, const char *uuid, GError **error)
{
  return !live_operation_needs (self, uuid, error) && gcal_conference_store_check_remove_connection (self->store, uuid, error);
}
/* After a confirmed disconnect: forgets Calendar's record of the identity. Never calls the
 * provider or GNOME Online Accounts; refused while the identity is connecting or disconnecting,
 * and (CONFLICT) while an unfinished operation still names it. */
gboolean
gcal_conference_manager_remove_connection (GcalConferenceManager *self, const char *uuid, gboolean forget_meetings, GError **error)
{
  if (!uuid || g_hash_table_contains (self->connection_requests, uuid))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This identity is already connecting or disconnecting");
      return FALSE;
    }
  /* The store re-checks its journal in the delete's transaction; this covers live operations too. */
  if (live_operation_needs (self, uuid, error))
    return FALSE;
  return gcal_conference_store_remove_connection (self->store, uuid, forget_meetings, error);
}
gboolean gcal_conference_manager_disconnect_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error) { g_return_val_if_fail (g_task_is_valid (result, self), FALSE); return g_task_propagate_boolean (G_TASK (result), error); }
static void
on_abandoned_connection_disconnected (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  gboolean cleared = gcal_conference_provider_disconnect_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error);
  g_hash_table_remove (self->connection_requests, g_task_get_task_data (task));
  if (!cleared)
    g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                             "The abandoned conference sign-in data could not be cleared");
  else
    {
      GError *failure = g_object_steal_data (G_OBJECT (task), "connection-failure");
      g_task_return_error (task, failure);
    }
}
static void
on_manager_connected (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  GcalConferenceManager *self = g_task_get_source_object (task);
  g_autoptr (GError) error = NULL;
  gboolean local = GCAL_IS_CONFERENCE_PROVIDER (source);
  gboolean workstation = GCAL_IS_CONFERENCE_WORKSTATION (source);
  g_autoptr (GcalConferenceConnection) connection = workstation
    ? gcal_conference_workstation_connect_finish (GCAL_CONFERENCE_WORKSTATION (source), result, &error) : local
    ? gcal_conference_provider_connect_finish (GCAL_CONFERENCE_PROVIDER (source), result, &error)
    : gcal_conference_oauth_connect_finish (GCAL_CONFERENCE_OAUTH (source), result, &error);
  const char *uuid = g_task_get_task_data (task);
  if (connection && workstation)
    {
      if ((g_task_get_cancellable (task) && g_cancellable_set_error_if_cancelled (g_task_get_cancellable (task), &error)) ||
          !gcal_conference_store_put_workstation_connection (self->store, connection, g_object_get_data (G_OBJECT (task), "workstation-account"), &error))
        g_clear_object (&connection);
    }
  if (connection && local)
    {
      /* A provider's successful sign-in owns a profile even if persistence is
       * cancelled or fails. Keep its identity available until cleanup finishes. */
      g_autoptr (GcalConferenceConnection) verified = g_object_ref (connection);
      gboolean same_profile = g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid) == 0 &&
        g_strcmp0 (gcal_conference_connection_get_provider (connection), gcal_conference_provider_get_id (GCAL_CONFERENCE_PROVIDER (source))) == 0;
      if (g_task_get_cancellable (task) && g_cancellable_set_error_if_cancelled (g_task_get_cancellable (task), &error))
        g_clear_object (&connection);
      else if (g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid) ||
               g_strcmp0 (gcal_conference_connection_get_provider (connection), gcal_conference_provider_get_id (GCAL_CONFERENCE_PROVIDER (source))))
        {
          g_set_error_literal (&error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Website returned a different conference connection");
          g_clear_object (&connection);
        }
      else if (!gcal_conference_store_put_connection (self->store, connection, &error))
        g_clear_object (&connection);
      if (!connection && same_profile && g_object_get_data (G_OBJECT (task), "new-local-connection"))
        {
          g_object_set_data_full (G_OBJECT (task), "connection-failure", g_steal_pointer (&error), (GDestroyNotify) g_error_free);
          gcal_conference_provider_disconnect_async (GCAL_CONFERENCE_PROVIDER (source), verified, NULL,
                                                       on_abandoned_connection_disconnected, g_object_ref (task));
          return;
        }
    }
  g_hash_table_remove (self->connection_requests, uuid);
  if (connection) g_task_return_pointer (task, g_steal_pointer (&connection), g_object_unref);
  else g_task_return_error (task, g_steal_pointer (&error));
}
void
 gcal_conference_manager_connect_for_account_async (GcalConferenceManager *self, const char *provider_id, const char *account_key, const char *existing_uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_check_cancellable (task, FALSE);
  g_autoptr (GError) error = NULL;
  if (g_task_return_error_if_cancelled (task)) return;
  if (!gcal_conference_manager_can_connect (self, provider_id))
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This service has no validated sign-in flow in this build"); return; }
  g_autoptr (GcalConferenceConnection) existing = existing_uuid ? lookup_connection (self, existing_uuid, &error) : NULL;
  if (existing_uuid && !existing)
    { g_task_return_error (task, g_steal_pointer (&error)); return; }
  if (existing && g_strcmp0 (gcal_conference_connection_get_provider (existing), provider_id))
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Reconnect must use the original conference service"); return; }
  g_autofree char *uuid = existing_uuid ? g_strdup (existing_uuid) : g_uuid_string_random ();
  if (!lock_connection_request (self, task, uuid)) return;
  GcalConferenceProvider *provider = gcal_conference_manager_get_provider (self, provider_id);
  if (GCAL_IS_CONFERENCE_CALENDAR_SERVICE (provider))
    {
      g_autofree char *bound = existing_uuid ? gcal_conference_store_dup_workstation_account (self->store, existing_uuid, &error) : NULL;
      const char *selected = account_key ? account_key : bound;
      if (error || !selected || !live_account (self, selected, &error) || (bound && g_strcmp0 (bound, selected)))
        {
          g_hash_table_remove (self->connection_requests, uuid);
          if (error) g_task_return_error (task, g_steal_pointer (&error));
          else g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Choose this service's Google or Microsoft calendar account first");
          return;
        }
      g_object_set_data_full (G_OBJECT (task), "workstation-account", g_strdup (selected), g_free);
      gcal_conference_workstation_connect_async (gcal_conference_calendar_service_get_auth (GCAL_CONFERENCE_CALENDAR_SERVICE (provider)), provider_id, selected, uuid, existing,
        cancel, on_manager_connected, g_object_ref (task));
    }
  else if (gcal_conference_provider_has_local_auth (provider))
    {
      g_object_set_data (G_OBJECT (task), "new-local-connection", GUINT_TO_POINTER (existing_uuid == NULL));
      gcal_conference_provider_connect_async (provider, uuid, existing, cancel, on_manager_connected, g_object_ref (task));
    }
  else
    gcal_conference_oauth_connect_async (self->oauth, provider_id, existing_uuid, cancel, on_manager_connected, g_object_ref (task));
}
void gcal_conference_manager_connect_async (GcalConferenceManager *s, const char *p, const char *u, GCancellable *c, GAsyncReadyCallback cb, gpointer d)
{ gcal_conference_manager_connect_for_account_async (s, p, NULL, u, c, cb, d); }
GcalConferenceConnection *gcal_conference_manager_connect_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error) { g_return_val_if_fail (g_task_is_valid (result, self), NULL); return g_task_propagate_pointer (G_TASK (result), error); }

char *gcal_conference_manager_dup_collection_backend (GcalConferenceManager *self, GcalCalendar *calendar)
{
  g_autoptr (GListModel) sources = self->sources ? g_object_ref (self->sources) : NULL;
  if (!sources)
    {
      ESourceRegistry *registry = gcal_manager_get_source_registry (self->calendar_manager);
      if (!registry) return NULL;
      GList *items = e_source_registry_list_sources (registry, NULL);
      GListStore *model = g_list_store_new (E_TYPE_SOURCE);
      for (GList *item=items; item; item=item->next) g_list_store_append (model, item->data);
      g_list_free_full (items, g_object_unref); sources = G_LIST_MODEL (model);
    }
  return gcal_calendar_dup_collection_backend (calendar, sources);
}
char *gcal_conference_manager_dup_account_name (GcalConferenceManager *self, GcalCalendar *calendar)
{
  g_autofree char *key = gcal_conference_manager_dup_account_key (self, calendar, NULL);
  g_autoptr (GListModel) sources = self->sources ? g_object_ref (self->sources) : NULL;
  if (!key) return NULL;
  if (!sources)
    {
      ESourceRegistry *registry = gcal_manager_get_source_registry (self->calendar_manager);
      if (!registry) return g_strdup (gcal_calendar_get_name (calendar));
      GList *items = e_source_registry_list_sources (registry, NULL);
      GListStore *model = g_list_store_new (E_TYPE_SOURCE);
      for (GList *item=items; item; item=item->next) g_list_store_append (model, item->data);
      g_list_free_full (items, g_object_unref); sources = G_LIST_MODEL (model);
    }
  for (guint i=0; i<g_list_model_get_n_items (sources); i++)
    {
      g_autoptr (ESource) source = g_list_model_get_item (sources, i);
      gboolean matches = g_str_has_prefix (key, "collection:") && g_strcmp0 (e_source_get_uid (source), key+11) == 0;
      if (g_str_has_prefix (key, "goa:") && e_source_has_extension (source, E_SOURCE_EXTENSION_GOA))
        matches = g_strcmp0 (e_source_goa_get_account_id (e_source_get_extension (source, E_SOURCE_EXTENSION_GOA)), key+4) == 0;
      if (matches)
        {
          const char *name = e_source_get_display_name (source);
          const char *identity = NULL;
          if (e_source_has_extension (source, E_SOURCE_EXTENSION_COLLECTION))
            identity = e_source_collection_get_identity (e_source_get_extension (source, E_SOURCE_EXTENSION_COLLECTION));
          if ((!identity || !*identity) && e_source_has_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION))
            identity = e_source_authentication_get_user (e_source_get_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION));
          return identity && *identity && g_strcmp0 (name, identity)
            ? g_strdup_printf ("%s — %s", name, identity)
            : g_strdup (name);
        }
    }
  return g_strdup (gcal_calendar_get_name (calendar));
}

static GcalConferenceOperation *
find_pending_operation (GcalConferenceManager *self, const char *uuid)
{
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    {
      GcalConferenceOperation *op = g_list_model_get_item (G_LIST_MODEL (self->pending), i);
      if (g_strcmp0 (op->uuid, uuid) == 0)
        return op;
      g_object_unref (op);
    }
  return NULL;
}
gboolean
gcal_conference_manager_can_cancel_operation (GcalConferenceManager *self, const char *uuid)
{
  g_autoptr (GcalConferenceOperation) op = find_pending_operation (self, uuid);
  /* A saved split whose new series is still in UTC: stop putting it back. */
  if (op && op->rezone_pending)
    return TRUE;
  if (!op || op->cleanup_only || op->calendar_committed || op->removing || op->remote_update_attempted)
    return FALSE;
  GcalConferenceOperationState state = op->state;
  if (op->split_series && (op->split_future_committed || op->split_source_committed || op->split_action_index ||
      (op->resource && (op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT)))) return FALSE;
  if (state == GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION)
    {
      if (!op->has_resume_state)
        return FALSE;
      state = op->resume_state;
    }
  if (op->split_series)
    return state == GCAL_CONFERENCE_OPERATION_PREPARED || state == GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  return state == GCAL_CONFERENCE_OPERATION_PREPARED || state == GCAL_CONFERENCE_OPERATION_CREATING ||
         state == GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN || state == GCAL_CONFERENCE_OPERATION_REMOTE_READY;
}
static void
resolve_operation_async (GcalConferenceManager *self, const char *uuid, gboolean cancel_staged, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_autoptr (GcalConferenceOperation) op = find_pending_operation (self, uuid);
  g_autoptr (GError) error = NULL;
  g_task_set_source_tag (task, gcal_conference_manager_retry_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  if (!op)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This operation is no longer pending");
      return;
    }
  g_autofree char *key = event_key (op->source_uid, op->event_uid, op->recurrence_id);
  if (cancel_staged)
    {
      if (!gcal_conference_manager_can_cancel_operation (self, uuid))
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "A calendar write or remote update may already have happened; check its status first");
          return;
        }
      gboolean was_cancelled = op->cancel_requested;
      op->cancel_requested = TRUE;
      if (!gcal_conference_store_save_operation (self->store, op, &error))
        {
          op->cancel_requested = was_cancelled;
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      if (g_hash_table_contains (self->running, key))
        {
          g_task_return_boolean (task, TRUE);
          return;
        }
    }
  else if (g_hash_table_contains (self->running, key))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This operation is still running");
      return;
    }
  else if (op->split_series && op->cancel_requested && (op->split_future_committed || op->split_action_index ||
           (op->resource && (op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT))))
    {
      /* A committed split can no longer be cancelled; a calendar-bound receipt
       * already saved the future series. Explicit Retry is the user's request
       * to finish it, so the interruption stops holding it. A cancel during an
       * unknown room creation is never cleared here. */
      op->cancel_requested = FALSE;
      if (!gcal_conference_store_save_operation (self->store, op, &error))
        {
          op->cancel_requested = TRUE;
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
    }
  if (op->state == GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION)
    {
      if (!op->has_resume_state)
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This older operation needs manual review before retrying");
          return;
        }
      op->state = op->resume_state;
      if (!gcal_conference_store_save_operation (self->store, op, &error))
        {
          op->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
    }
  Recovery *recovery = g_new0 (Recovery, 1);
  recovery->explicit_action = TRUE;
  recovery->operations = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (recovery->operations, g_object_ref (op));
  g_task_set_task_data (task, recovery, (GDestroyNotify) recovery_free);
  recover_next (task);
}
void
gcal_conference_manager_retry_async (GcalConferenceManager *self, const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  resolve_operation_async (self, uuid, FALSE, cancel, callback, data);
}
void
gcal_conference_manager_cancel_operation_async (GcalConferenceManager *self, const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  resolve_operation_async (self, uuid, TRUE, cancel, callback, data);
}
gboolean
gcal_conference_manager_retry_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_retry_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

guint
gcal_conference_manager_get_split_choices (GcalConferenceManager *self, const char *uuid)
{
  g_autoptr (GcalConferenceOperation) op = find_pending_operation (self, uuid);
  if (!op || !op->split_series || op->split_choice || op->state != GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION ||
      op->reason != GCAL_CONFERENCE_ERROR_CONFLICT)
    return 0;
  if (op->split_future_removed)
    return op->split_choice_offers & ~GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH);
  return op->split_choice_offers;
}
static void
on_split_resolved (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  if (gcal_conference_manager_retry_finish (GCAL_CONFERENCE_MANAGER (source), result, &error)) g_task_return_boolean (task, TRUE);
  else g_task_return_error (task, g_steal_pointer (&error));
}
void
gcal_conference_manager_resolve_split_async (GcalConferenceManager *self, const char *uuid, GcalConferenceSplitChoice choice,
                                             GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_manager_resolve_split_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  g_autoptr (GcalConferenceOperation) op = find_pending_operation (self, uuid);
  g_autoptr (GError) error = NULL;
  g_autofree char *key = op ? event_key (op->source_uid, op->event_uid, op->recurrence_id) : NULL;
  guint offers = gcal_conference_manager_get_split_choices (self, uuid);
  if (!op || !offers || g_hash_table_contains (self->running, key))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This split is not waiting for a choice");
      return;
    }
  if (choice == GCAL_CONFERENCE_SPLIT_LEAVE_PENDING)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  if (choice > GCAL_CONFERENCE_SPLIT_UNDO || !(offers & GCAL_CONFERENCE_SPLIT_OFFERS (choice)))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "That choice is not offered for this split");
      return;
    }
  /* Journaled before anything is written, so a restart carries it out. The
   * planned action the split stopped at was not sent: the check that stopped
   * it comes before any write. */
  GcalConferenceOperationState state = op->state;
  gboolean lapsed = op->split_choice_lapsed;
  op->split_choice = choice;
  op->split_choice_offers = 0;
  op->split_choice_lapsed = FALSE;
  op->state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  if (!gcal_conference_store_save_operation (self->store, op, &error))
    {
      op->split_choice = 0; op->split_choice_offers = offers; op->split_choice_lapsed = lapsed; op->state = state;
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  resolve_operation_async (self, uuid, FALSE, cancel, on_split_resolved, g_steal_pointer (&task));
}
gboolean
gcal_conference_manager_resolve_split_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_resolve_split_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

guint
gcal_conference_manager_get_outcome_choices (GcalConferenceManager *self, const char *uuid)
{
  g_autoptr (GcalConferenceOperation) op = find_pending_operation (self, uuid);
  g_autofree char *key = op ? event_key (op->source_uid, op->event_uid, op->recurrence_id) : NULL;
  /* A split asks only while undoing (#45). */
  if (!op || op->outcome_choice || op->calendar_committed || (op->split_series && op->split_choice != GCAL_CONFERENCE_SPLIT_UNDO) ||
      op->state != GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION || !op->has_resume_state ||
      g_hash_table_contains (self->running, key))
    return 0;
  return op->outcome_offers & GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH;
}
static void
on_outcome_applied (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data; g_autoptr (GError) error = NULL;
  if (gcal_conference_manager_retry_finish (GCAL_CONFERENCE_MANAGER (source), result, &error)) g_task_return_boolean (task, TRUE);
  else g_task_return_error (task, g_steal_pointer (&error));
}
void
gcal_conference_manager_resolve_outcome_async (GcalConferenceManager *self, const char *uuid, GcalConferenceOutcomeChoice choice,
                                               GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_manager_resolve_outcome_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  g_autoptr (GcalConferenceOperation) op = find_pending_operation (self, uuid);
  g_autoptr (GError) error = NULL;
  guint offers = gcal_conference_manager_get_outcome_choices (self, uuid);
  if (!offers)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This change is not waiting for your choice");
      return;
    }
  if (choice == GCAL_CONFERENCE_OUTCOME_UNDECIDED)
    {
      g_task_return_boolean (task, TRUE);
      return;
    }
  /* Only the answers on offer: never "it took effect" for a found copy. */
  if (choice > GCAL_CONFERENCE_OUTCOME_NOT_APPLIED || !(offers & GCAL_CONFERENCE_OUTCOME_OFFERS (choice)))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "That choice is not offered for this change");
      return;
    }
  GcalConferenceOperationState state = op->state;
  if (choice == GCAL_CONFERENCE_OUTCOME_NOT_APPLIED)
    {
      /* The original stays: the change ends as not made, in the same journal
       * write as the choice. Ownership was never moved before a commit, so
       * the room stays recorded for the original event; nothing is sent.
       * A move that brought a new room leaves it with the copy in the new
       * calendar, whose link attendees may hold: in that same write it is
       * recorded for the copy, never deleted and never left unrecorded (#36). */
      GcalConferenceResource *copy_room = gcal_conference_operation_changes_room (op) ? op->resource : NULL;
      gboolean ownership_inserted = FALSE;
      if (!gcal_conference_store_finish_not_applied (self->store, op, copy_room, &ownership_inserted, &error))
        {
          g_task_return_error (task, g_steal_pointer (&error));
          return;
        }
      remove_pending (self, op);
      if (ownership_inserted)
        gcal_conference_store_notify_ownership_changed (self->store);
      g_task_return_boolean (task, TRUE);
      return;
    }
  op->outcome_choice = choice;
  /* Journaled before anything is checked again, so a restart carries it out.
   * Checking again still needs the change found as made where it went. */
  op->state = op->resume_state;
  if (!gcal_conference_store_save_operation (self->store, op, &error))
    {
      op->outcome_choice = GCAL_CONFERENCE_OUTCOME_UNDECIDED; op->state = state;
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  resolve_operation_async (self, uuid, FALSE, cancel, on_outcome_applied, g_steal_pointer (&task));
}
gboolean
gcal_conference_manager_resolve_outcome_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_resolve_outcome_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}

void
gcal_conference_manager_cleanup_owned_async (GcalConferenceManager *self, const GcalConferenceOwned *owned,
                                             GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_manager_cleanup_owned_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task)) return;
  g_autoptr (ECalComponent) snapshot = owned->revision ? e_cal_component_new_from_string (owned->revision) : NULL;
  if (!snapshot || !owned->resource || g_strcmp0 (owned->resource->provider_id, "zoom") ||
      (owned->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) ||
      !owned->account_key || !owned->operation_uuid || !owned->recurrence_id || *owned->recurrence_id ||
      !owned_cleanup_scope_matches (owned->resource, snapshot, owned->recurrence_id))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                              "Only a recorded Zoom meeting or whole-series master with matching scope can be cleaned up here");
      return;
    }
  /* Block every operation sharing this UID, including master/instance aliases. */
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (self->pending)); i++)
    {
      g_autoptr (GcalConferenceOperation) pending = g_list_model_get_item (G_LIST_MODEL (self->pending), i);
      if (operation_overlaps_event (pending, owned->source_uid, owned->event_uid, owned->recurrence_id, GCAL_RECURRENCE_MOD_ALL))
        {
          g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Resolve the existing operation for this event first");
          return;
        }
    }
  SaveRun *run = g_new0 (SaveRun, 1);
  run->op = gcal_conference_operation_new ();
  run->op->cleanup_only = TRUE;
  run->op->mod = GCAL_RECURRENCE_MOD_ALL;
  run->op->source_uid = g_strdup (owned->source_uid);
  run->op->event_uid = g_strdup (owned->event_uid);
  run->op->recurrence_id = g_strdup (owned->recurrence_id);
  run->op->account_key = g_strdup (owned->account_key);
  run->op->connection_uuid = g_strdup (owned->resource->connection_uuid);
  run->op->ownership_uuid = g_strdup (owned->operation_uuid);
  run->op->before_ics = g_strdup (owned->revision);
  run->op->desired_ics = g_strdup (owned->revision);
  run->op->previous_resource = gcal_conference_resource_copy (owned->resource);
  run->op->state = GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING;
  run->choice = g_new0 (GcalConferenceChoice, 1);
  run->intent = g_strdup (owned->revision);
  run->key = event_key (owned->source_uid, owned->event_uid, owned->recurrence_id);
  run->waiters = g_ptr_array_new_with_free_func (g_object_unref);
  g_task_set_task_data (task, run, (GDestroyNotify) save_run_free);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_store_prepare_owned_cleanup (self->store, run->op, &error))
    { g_task_return_error (task, g_steal_pointer (&error)); return; }
  /* The persisted cleanup_only flag is the explicit consent. Recovery may only
   * repeat this exact owned ID, and never performs a calendar write. */
  g_list_store_append (self->pending, run->op);
  g_hash_table_insert (self->running, g_strdup (run->key), g_object_ref (task));
  cleanup (task);
}

GcalConferenceOperation *
gcal_conference_manager_cleanup_owned_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_cleanup_owned_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}

typedef struct
{
  EClient *client;
  gboolean whole_event, online, authoritative;
} OwnedCheck;
static void
owned_check_free (OwnedCheck *check)
{
  g_clear_object (&check->client);
  g_free (check);
}
static void
on_owned_checked (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  OwnedCheck *check = g_task_get_task_data (task);
  ICalComponent *component = gcal_calendar_write_backend_lookup_finish (GCAL_CALENDAR_WRITE_BACKEND (source), result, &error);
  /* EDS meta backends (CalDAV, Google) answer a cache miss with OBJECT_NOT_FOUND
   * even when the server could not be reached, or its read failed while online
   * (#33), so the miss only counts from a local calendar, and while the client
   * was online both when asked and when it answered. An instance
   * lookup resolves a projection, so its miss is never proof of absence. */
  gboolean answered = check->whole_event && check->online && e_client_is_online (check->client);
  gboolean missed = g_error_matches (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND);
  if (component)
    g_task_return_pointer (task, component, g_object_unref);
  else if (answered && missed && check->authoritative)
    g_task_return_error (task, g_steal_pointer (&error));
  /* A server calendar's miss while online: worth showing, never proof (#39). */
  else if (answered && missed)
    g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The calendar did not return the event, but cannot confirm it is gone");
  else if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_task_return_error (task, g_steal_pointer (&error));
  else
    /* The calendar's own message can carry its server URL, query string
     * included; the caller learns only that the check failed. */
    g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "The calendar could not be checked");
}

void
gcal_conference_manager_check_owned_async (GcalConferenceManager *self, const GcalConferenceOwned *owned,
                                           GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_manager_check_owned_async);
  g_autoptr (GcalCalendar) calendar = find_calendar (self, owned->source_uid);
  ECalClient *client = calendar ? gcal_calendar_get_client (calendar) : NULL;
  if (!client)
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Original calendar is unavailable"); return; }
  OwnedCheck *check = g_new0 (OwnedCheck, 1);
  check->client = E_CLIENT (g_object_ref (client));
  check->whole_event = !owned->recurrence_id || !*owned->recurrence_id;
  check->online = e_client_is_online (check->client);
  check->authoritative = gcal_calendar_write_backend_absence_is_authoritative (calendar);
  g_task_set_task_data (task, check, (GDestroyNotify) owned_check_free);
  gcal_calendar_write_backend_lookup_async (gcal_manager_get_write_backend (self->calendar_manager), calendar,
    owned->event_uid, check->whole_event ? NULL : owned->recurrence_id, cancel, on_owned_checked, g_object_ref (task));
}
ICalComponent *
gcal_conference_manager_check_owned_finish (GcalConferenceManager *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), NULL);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_manager_check_owned_async, NULL);
  return g_task_propagate_pointer (G_TASK (result), error);
}
