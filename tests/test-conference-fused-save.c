/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-manager.h"
#include "gcal-conference-test-calendar.h"
#include <glib/gstdio.h>
#include <sqlite3.h>
static guint saves;
static gboolean lose_reply;
static gboolean updating;
static gboolean recurring;
static gboolean original_recurring;
/* Refuse the next save before sending anything, naming the check (#77). */
static gboolean refuse;
extern void __real_gcal_conference_calendar_service_save_async (void);
extern void __real_gcal_conference_workstation_connect_async (void);
static GTask *connecting;
void
__wrap_gcal_conference_workstation_connect_async (GcalConferenceWorkstation *auth, const char *provider, const char *account, const char *uuid, GcalConferenceConnection *existing, GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
  g_assert_null (connecting);
  connecting = g_task_new (auth, cancel, cb, data);
  g_task_set_source_tag (connecting, __real_gcal_conference_workstation_connect_async);
}
void
__wrap_gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *service, GcalConferenceConnection *connection, const char *account, ESource *source, ECalComponent *desired, ECalComponent *before, const GcalConferenceResource *previous, const char *uuid, GCancellable *cancel, GAsyncReadyCallback cb, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (service, cancel, cb, data);
  g_task_set_source_tag (task, __real_gcal_conference_calendar_service_save_async);
  saves++;
  g_assert_cmpstr (account, ==, "goa:123");
  g_assert_cmpstr (e_source_get_uid (source), ==, "source");
  g_assert_cmpstr (i_cal_component_get_summary (e_cal_component_get_icalcomponent (desired)), ==, updating ? "After save" : "Before save");
  g_assert_cmpint (e_cal_component_has_recurrences (desired), ==, recurring);
  if (updating)
    {
      g_assert_nonnull (before);
      g_assert_cmpint (e_cal_component_has_recurrences (before), ==, original_recurring);
      g_assert_cmpint (!!(previous->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK), ==, original_recurring);
      ICalProperty *x = i_cal_component_get_first_property (e_cal_component_get_icalcomponent (desired), I_CAL_X_PROPERTY);
      g_assert_null (x);
    }
  else g_assert_null (before);
  if (refuse)
    {
      refuse = FALSE;
      gcal_conference_task_set_refusal (task, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This event contains properties the calendar API cannot preserve");
      return;
    }
  if (lose_reply)
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Reply lost after one Calendar API write"); return; }
  GcalConferenceCalendarReceipt *receipt = g_new0 (GcalConferenceCalendarReceipt, 1);
  receipt->event_uid = g_strdup ("server-event@google.com");
  receipt->resource = gcal_conference_resource_new ("meet", gcal_conference_connection_get_uuid (connection), "111111", "https://accounts.google.com", "server-event", "https://meet.google.com/abc-defg-hij", NULL);
  receipt->resource->capabilities = gcal_conference_provider_get_capabilities (GCAL_CONFERENCE_PROVIDER (service));
  if (!recurring) receipt->resource->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_conference_calendar_receipt_free);
}
static void done (GObject *s, GAsyncResult *r, gpointer p) { *(GAsyncResult **) p = g_object_ref (r); }
static guint
journaled_state (const char *path, const char *uuid, guint *reason, guint *refusal)
{
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload FROM operations ORDER BY rowid", -1, &stmt, NULL), ==, SQLITE_OK);
  guint state = G_MAXUINT, rows = 0;
  while (sqlite3_step (stmt) == SQLITE_ROW)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT, (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
      g_assert_no_error (error);
      g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_deserialize (value, &error);
      g_assert_no_error (error);
      if (uuid && g_strcmp0 (op->uuid, uuid)) continue;
      if (!uuid && op->state == GCAL_CONFERENCE_OPERATION_DONE && op->calendar_committed) continue; /* a seed */
      rows++; state = op->state; *reason = op->reason; *refusal = op->refusal;
    }
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  g_assert_cmpuint (rows, ==, 1);
  return state;
}
static void fused_save (gconstpointer data)
{
  int variant = GPOINTER_TO_INT (data);
  saves = 0; lose_reply = variant == 1; updating = variant == 2 || (variant >= 5 && variant != 13); refuse = variant == 13; recurring = variant == 4 || variant == 5 || variant == 6 || variant == 12;
  original_recurring = variant == 5 || variant == 7 || variant == 8 || variant == 9;
  g_autofree char *directory = g_dir_make_tmp ("gcal-fused-save-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conferences.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GListStore) calendars = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (calendars), 0);
  ESource *source = gcal_calendar_get_source (calendar);
  e_source_goa_set_account_id (e_source_get_extension (source, E_SOURCE_EXTENSION_GOA), "123");
  g_autoptr (GListStore) sources = g_list_store_new (E_TYPE_SOURCE);
  g_list_store_append (sources, source);
  g_autoptr (GcalCalendarWriteBackend) backend = gcal_calendar_write_backend_new (G_LIST_MODEL (calendars));
  g_autoptr (GcalManager) calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", backend, NULL);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (calendar_manager)), calendar);
  g_autoptr (GcalConferenceManager) manager = gcal_conference_manager_new (store, calendar_manager, G_LIST_MODEL (sources), NULL);
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  g_autoptr (GcalConferenceWorkstation) auth = gcal_conference_workstation_new (http, NULL);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", auth, TRUE);
  gcal_conference_manager_add_provider (manager, GCAL_CONFERENCE_PROVIDER (service));
  const char *uuid = "887a2fba-60a5-4f88-91ce-c1a113f2732b";
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (uuid, "meet", "111111", "https://accounts.google.com", "first@example.org", "First", NULL);
  g_assert_true (gcal_conference_store_put_workstation_connection (store, connection, "goa:123", NULL));
  g_assert_true (gcal_conference_store_assign (store, "goa:123", uuid, TRUE, NULL));
  g_autoptr (GcalEvent) event = gcal_test_calendar_event_new (G_LIST_MODEL (calendars));
  if (updating ? original_recurring : recurring)
    {
      ICalProperty *rule = i_cal_property_new_from_string ("RRULE:FREQ=WEEKLY;COUNT=5");
      i_cal_component_add_property (e_cal_component_get_icalcomponent (gcal_event_get_component (event)), rule);
      g_object_unref (rule);
    }
  g_autoptr (GcalEvent) original = NULL;
  if (updating)
    {
      e_cal_component_set_uid (gcal_event_get_component (event), "server-event@google.com");
      gcal_event_set_description (event, "Provider-supplied notes and conference footer");
      e_cal_util_component_set_x_property (e_cal_component_get_icalcomponent (gcal_event_get_component (event)), "X-GOOGLE-CONFERENCE", "https://meet.google.com/abc-defg-hij");
      g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
      seed->source_uid = g_strdup ("source"); seed->target_uid = g_strdup ("source");
      seed->event_uid = g_strdup ("server-event@google.com"); seed->recurrence_id = g_strdup ("");
      seed->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (event)));
      seed->resource = gcal_conference_resource_new ("meet", uuid, "111111", "https://accounts.google.com", "server-event", "https://meet.google.com/abc-defg-hij", NULL);
      seed->resource->capabilities = gcal_conference_provider_get_capabilities (GCAL_CONFERENCE_PROVIDER (service));
      if (!original_recurring || variant == 9) seed->resource->capabilities &= ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
      g_assert_true (gcal_conference_store_save_operation (store, seed, NULL));
      g_assert_true (gcal_conference_store_commit_saved (store, seed, NULL));
      seed->state = GCAL_CONFERENCE_OPERATION_DONE;
      g_assert_true (gcal_conference_store_save_operation (store, seed, NULL));
      original = gcal_event_new_from_event (event);
      if (original_recurring != recurring)
        {
          ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (event));
          ICalProperty *rule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
          if (rule) { i_cal_component_remove_property (ical, rule); g_object_unref (rule); }
          if (recurring) i_cal_component_take_property (ical, i_cal_property_new_from_string ("RRULE:FREQ=WEEKLY;COUNT=5"));
        }
      gcal_event_set_summary (event, "After save");
    }
  sqlite3 *db = NULL;
  if (variant == 3)
    {
      g_assert_cmpint (sqlite3_open (path, &db), ==, SQLITE_OK);
      g_assert_cmpint (sqlite3_exec (db, "CREATE TRIGGER stop_ownership BEFORE INSERT ON ownership BEGIN SELECT RAISE(ABORT,'fixture'); END;", NULL, NULL, NULL), ==, SQLITE_OK);
    }
  GcalConferenceChoice choice = {variant == 12 ? GCAL_CONFERENCE_CHOICE_KEEP : GCAL_CONFERENCE_CHOICE_CONNECTION, variant == 12 ? NULL : (char *)uuid, FALSE};
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (manager, original, event, calendar, &choice, (recurring || original_recurring) && variant != 8 && variant != 12 ? GCAL_RECURRENCE_MOD_ALL : GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, done, &pending);
  if (original)
    {
      while (g_main_context_iteration (NULL, FALSE));
      if (variant == 12) g_assert_null (gcal_test_calendar_transport.lookup_task);
      g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (original)));
      if (variant == 14)
        {
          /* Changed elsewhere first: the save stops before sending anything,
           * to be retried. */
          g_autoptr (GcalEvent) elsewhere = gcal_event_new_from_event (original);
          gcal_event_set_location (elsewhere, "Changed elsewhere");
          g_free (ics);
          ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (elsewhere)));
        }
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (ics);
    }
  while (!pending) g_main_context_iteration (NULL, TRUE);
  g_autoptr (GAsyncResult) result = pending;
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) operation = gcal_conference_manager_save_finish (manager, result, &error);
  if (variant == 8 || variant == 9 || variant == 12)
    {
      g_assert_null (operation);
      GcalConferenceError expected = variant != 9 ? GCAL_CONFERENCE_ERROR_UNSUPPORTED : GCAL_CONFERENCE_ERROR_CONFLICT;
      g_assert_error (error, GCAL_CONFERENCE_ERROR, expected);
      g_assert_cmpuint (saves, ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      gcal_test_calendar_transport_clear ();
      g_clear_object (&manager); g_clear_object (&store);
      g_unlink (path); g_rmdir (directory);
      return;
    }
  if (variant == 13)
    {
      /* #77: the service refused the event before sending anything, on the
       * save's first attempt: refused, its check beside the error, nothing
       * pending, journaled DONE with the reason. Never "could not be
       * confirmed". */
      g_assert_null (operation);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpint (gcal_conference_result_get_refusal (result, error), ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
      g_assert_cmpuint (saves, ==, 1);
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (manager)), ==, 0);
      guint reason = 0, refusal = 0;
      g_assert_cmpuint (journaled_state (path, NULL, &reason, &refusal), ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpuint (refusal, ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
      gcal_test_calendar_transport_clear ();
      g_clear_object (&manager); g_clear_object (&store);
      g_unlink (path); g_rmdir (directory);
      return;
    }
  if (variant == 14)
    {
      /* #77: a refusal on a retry still stops for the user. A retry can
       * follow a request that reached the calendar, so its refusal does not
       * show nothing was saved. */
      g_assert_no_error (error);
      g_assert_nonnull (operation);
      g_assert_cmpint (operation->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (operation->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_true (operation->has_resume_state);
      g_assert_cmpint (operation->resume_state, ==, GCAL_CONFERENCE_OPERATION_PREPARED);
      g_assert_cmpuint (saves, ==, 0);
      refuse = TRUE;
      GAsyncResult *retried = NULL;
      gcal_conference_manager_retry_async (manager, operation->uuid, NULL, done, &retried);
      while (!retried && !gcal_test_calendar_transport.lookup_task) g_main_context_iteration (NULL, TRUE);
      g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (original)));
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (ics);
      while (!retried) g_main_context_iteration (NULL, TRUE);
      g_assert_true (gcal_conference_manager_retry_finish (manager, retried, &error));
      g_object_unref (retried);
      g_assert_no_error (error);
      g_assert_false (refuse);
      g_assert_cmpuint (saves, ==, 1);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      guint reason = 0, refusal = 0;
      g_assert_cmpuint (journaled_state (path, operation->uuid, &reason, &refusal), ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpuint (reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
      g_assert_cmpuint (refusal, ==, GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS);
      g_assert_true (operation->has_resume_state);
      g_assert_cmpint (operation->resume_state, ==, GCAL_CONFERENCE_OPERATION_PREPARED);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (manager)), ==, 1);
      /* A second retry succeeds once the refusal clears. */
      retried = NULL;
      gcal_conference_manager_retry_async (manager, operation->uuid, NULL, done, &retried);
      while (!retried && !gcal_test_calendar_transport.lookup_task) g_main_context_iteration (NULL, TRUE);
      if (gcal_test_calendar_transport.lookup_task) gcal_test_calendar_complete_lookup (ics);
      while (!retried) g_main_context_iteration (NULL, TRUE);
      g_assert_true (gcal_conference_manager_retry_finish (manager, retried, &error));
      g_object_unref (retried);
      g_assert_no_error (error);
      g_assert_cmpuint (saves, ==, 2);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (manager)), ==, 0);
      gcal_test_calendar_transport_clear ();
      g_clear_object (&manager); g_clear_object (&store);
      g_unlink (path); g_rmdir (directory);
      return;
    }
  if (variant == 3)
    {
      g_assert_null (operation);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
      g_clear_error (&error);
      g_assert_cmpint (sqlite3_exec (db, "DROP TRIGGER stop_ownership", NULL, NULL, NULL), ==, SQLITE_OK);
      sqlite3_close (db);
      GAsyncResult *recovered = NULL;
      gcal_conference_manager_recover_async (manager, NULL, done, &recovered);
      while (g_main_context_iteration (NULL, FALSE));
      g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, 0);
      g_assert_nonnull (recovered);
      g_assert_true (gcal_conference_manager_recover_finish (manager, recovered, &error));
      g_object_unref (recovered);
      g_assert_no_error (error);
      g_assert_cmpuint (saves, ==, 1);
      gcal_test_calendar_transport_clear ();
      g_clear_object (&manager); g_clear_object (&store);
      g_unlink (path); g_rmdir (directory);
      return;
    }
  g_assert_no_error (error);
  g_assert_nonnull (operation);
  g_assert_cmpuint (saves, ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  if (lose_reply)
    {
      g_assert_cmpint (operation->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
      /* Recovery routes non-removal calendar-service operations back through
       * begin_fused_save() rather than EDS lookup. */
      lose_reply = FALSE;
      GAsyncResult *recovered = NULL;
      gcal_conference_manager_recover_async (manager, NULL, done, &recovered);
      while (!recovered) g_main_context_iteration (NULL, TRUE);
      g_assert_true (gcal_conference_manager_recover_finish (manager, recovered, &error));
      g_object_unref (recovered);
      g_assert_no_error (error);
      g_assert_cmpuint (saves, ==, 2);
      g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, 0);
      g_assert_cmpint (operation->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (store, "source", "server-event@google.com", "", NULL, NULL);
      g_assert_nonnull (owned);
    }
  else
    {
      g_assert_cmpint (operation->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (store, "source", "server-event@google.com", "", NULL, NULL);
      g_assert_nonnull (owned);
      g_assert_cmpstr (owned->remote_id, ==, "server-event");
      g_assert_cmpint (!!(owned->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK), ==, recurring);
    }
  gcal_test_calendar_transport_clear ();
  g_clear_object (&manager); g_clear_object (&store);
  g_unlink (path); g_rmdir (directory);
}
static void
workstation_disconnect_lock (void)
{
  g_autofree char *directory = g_dir_make_tmp ("gcal-workstation-lock-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conferences.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GListStore) calendars = gcal_test_calendar_model_new ();
  g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (calendars), 0);
  ESource *source = gcal_calendar_get_source (calendar);
  e_source_goa_set_account_id (e_source_get_extension (source, E_SOURCE_EXTENSION_GOA), "123");
  g_autoptr (GListStore) sources = g_list_store_new (E_TYPE_SOURCE);
  g_list_store_append (sources, source);
  g_autoptr (GcalManager) calendar_manager = g_object_new (GCAL_TYPE_MANAGER, NULL);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (calendar_manager)), calendar);
  g_autoptr (GcalConferenceManager) manager = gcal_conference_manager_new (store, calendar_manager, G_LIST_MODEL (sources), NULL);
  g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
  g_autoptr (GcalConferenceWorkstation) auth = gcal_conference_workstation_new (http, NULL);
  g_autoptr (GcalConferenceCalendarService) service = gcal_conference_calendar_service_new ("meet", auth, TRUE);
  gcal_conference_manager_add_provider (manager, GCAL_CONFERENCE_PROVIDER (service));
  const char *uuid = "887a2fba-60a5-4f88-91ce-c1a113f2732b";
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (uuid, "meet", "111111", "https://accounts.google.com", "first@example.org", "First", NULL);
  g_assert_true (gcal_conference_store_put_workstation_connection (store, connection, "goa:123", NULL));
  g_assert_true (gcal_conference_store_assign (store, "goa:123", uuid, TRUE, NULL));
  GAsyncResult *reconnected = NULL, *disconnected = NULL;
  gcal_conference_manager_connect_for_account_async (manager, "meet", "goa:123", uuid, NULL, done, &reconnected);
  g_assert_nonnull (connecting);
  gcal_conference_manager_disconnect_async (manager, uuid, NULL, done, &disconnected);
  while (!disconnected) g_main_context_iteration (NULL, TRUE);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_disconnect_finish (manager, disconnected, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error); g_clear_object (&disconnected);
  g_assert_false (gcal_conference_store_is_disconnected (store, uuid));
  g_task_return_pointer (connecting, g_object_ref (connection), g_object_unref);
  g_clear_object (&connecting);
  while (!reconnected) g_main_context_iteration (NULL, TRUE);
  g_autoptr (GcalConferenceConnection) verified = gcal_conference_manager_connect_finish (manager, reconnected, &error);
  g_assert_no_error (error); g_assert_nonnull (verified); g_clear_object (&reconnected);
  gcal_conference_manager_disconnect_async (manager, uuid, NULL, done, &disconnected);
  while (!disconnected) g_main_context_iteration (NULL, TRUE);
  g_assert_true (gcal_conference_manager_disconnect_finish (manager, disconnected, &error));
  g_assert_no_error (error); g_clear_object (&disconnected);
  g_assert_true (gcal_conference_store_is_disconnected (store, uuid));
  gcal_test_calendar_transport_clear ();
  g_clear_object (&manager); g_clear_object (&store);
  g_unlink (path); g_rmdir (directory);
}
int main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_data_func ("/fused-save/no-second-calendar-write", GINT_TO_POINTER (0), fused_save);
  g_test_add_data_func ("/fused-save/recurring-create-no-second-write", GINT_TO_POINTER (4), fused_save);
  g_test_add_data_func ("/fused-save/recurring-update-no-second-write", GINT_TO_POINTER (5), fused_save);
  g_test_add_data_func ("/fused-save/lost-reply-never-falls-back-to-eds", GINT_TO_POINTER (1), fused_save);
  g_test_add_data_func ("/fused-save/update-provider-normalized-event", GINT_TO_POINTER (2), fused_save);
  g_test_add_data_func ("/fused-save/receipt-survives-ownership-commit-failure", GINT_TO_POINTER (3), fused_save);
  g_test_add_func ("/fused-save/reconnect-disconnect-lock", workstation_disconnect_lock);
  g_test_add_data_func ("/fused-save/oneoff-to-weekly", GINT_TO_POINTER (6), fused_save);
  g_test_add_data_func ("/fused-save/master-to-never", GINT_TO_POINTER (7), fused_save);
  g_test_add_data_func ("/fused-save/master-to-never-requires-all", GINT_TO_POINTER (8), fused_save);
  g_test_add_data_func ("/fused-save/original-receipt-scope-mismatch", GINT_TO_POINTER (9), fused_save);
  g_test_add_data_func ("/fused-save/oneoff-to-weekly-keep-requires-all", GINT_TO_POINTER (12), fused_save);
  g_test_add_data_func ("/fused-save/refused-first-attempt-not-saved", GINT_TO_POINTER (13), fused_save);
  g_test_add_data_func ("/fused-save/refused-retry-stops-for-user", GINT_TO_POINTER (14), fused_save);
  return g_test_run ();
}
