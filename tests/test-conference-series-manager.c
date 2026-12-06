/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <libical/ical.h>
#include "gcal-conference-manager.h"
#include "gcal-conference-calendar-service.h"
#include "gcal-conference-event.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-conference-test-provider.h"
#include "gcal-event-save.h"
#include "gcal-series-test-backend.h"
#include "gcal-calendar-write-private.h"
#include <glib/gstdio.h>
#include <sqlite3.h>

static SeriesBackend *fused_backend;
static ECalComponent *fused_pending;
static guint fused_saves, fused_patches, fused_cancels, fused_amends, refreshes, cache_after_refresh;
static gboolean fused_lost_reply, fake_online;
static const char *fused_remote_id;
static gboolean fail_list_owned;
/* An edit made elsewhere once Google changed the future override (#76). */
static void (*fused_edit) (GHashTable *events);

GPtrArray *__real_gcal_conference_store_list_owned (GcalConferenceStore *, GError **);
GPtrArray *
__wrap_gcal_conference_store_list_owned (GcalConferenceStore *store, GError **error)
{
  if (fail_list_owned)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                           "Forced ownership-store failure");
      return NULL;
    }
  return __real_gcal_conference_store_list_owned (store, error);
}
extern void __real_gcal_conference_calendar_service_save_async (void);
void
__wrap_gcal_conference_calendar_service_save_async (GcalConferenceCalendarService *service,
  GcalConferenceConnection *connection, const char *account, ESource *source, ECalComponent *desired,
  ECalComponent *before, const GcalConferenceResource *previous, const char *uuid,
  GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (service, cancel, callback, data);
  g_task_set_source_tag (task, __real_gcal_conference_calendar_service_save_async);
  g_assert_cmpstr (account, ==, "goa:split");
  if (before)
    {
      /* The past series, shortened in place through the calendar API (#68):
       * Google's copy of it, its rule now ending, reaches the calendar. */
      g_assert_nonnull (previous);
      fused_patches++;
      g_autofree char *key = g_strdup_printf ("%s|", e_cal_component_get_uid (before));
      ECalComponent *stored = g_hash_table_lookup (fused_backend->events, key);
      g_assert_nonnull (stored);
      g_autoptr (ECalComponent) synced = e_cal_component_clone (stored);
      ICalComponent *ical = e_cal_component_get_icalcomponent (synced);
      ICalPropertyKind kinds[] = { I_CAL_RRULE_PROPERTY, I_CAL_EXDATE_PROPERTY, I_CAL_RDATE_PROPERTY };
      for (guint i = 0; i < G_N_ELEMENTS (kinds); i++)
        {
          ICalProperty *property;
          while ((property = i_cal_component_get_first_property (ical, kinds[i])))
            { i_cal_component_remove_property (ical, property); g_object_unref (property); }
          for (ICalProperty *wanted = i_cal_component_get_first_property (e_cal_component_get_icalcomponent (desired), kinds[i]); wanted;
               wanted = i_cal_component_get_next_property (e_cal_component_get_icalcomponent (desired), kinds[i]))
            { i_cal_component_take_property (ical, i_cal_property_clone (wanted)); g_object_unref (wanted); }
        }
      e_cal_component_set_sequence (synced, e_cal_component_get_sequence (desired));
      g_hash_table_replace (fused_backend->events, g_strdup (key), g_object_ref (synced));
      GcalConferenceCalendarReceipt *receipt = g_new0 (GcalConferenceCalendarReceipt, 1);
      receipt->event_uid = g_strdup (e_cal_component_get_uid (before));
      receipt->resource = gcal_conference_resource_copy (previous);
      g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_conference_calendar_receipt_free);
      return;
    }
  g_assert_null (previous);
  fused_saves++;
  g_clear_object (&fused_pending); fused_pending = e_cal_component_clone (desired);
  e_cal_component_set_uid (fused_pending, "fused-future@google.com");
  if (!cache_after_refresh)
    g_hash_table_replace (fused_backend->events, g_strdup ("fused-future@google.com|"), g_object_ref (fused_pending));
  if (fused_lost_reply)
    { g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Fused receipt lost"); return; }
  GcalConferenceCalendarReceipt *receipt = g_new0 (GcalConferenceCalendarReceipt, 1);
  receipt->event_uid = g_strdup ("fused-future@google.com");
  receipt->resource = gcal_conference_resource_new ("meet", gcal_conference_connection_get_uuid (connection),
    gcal_conference_connection_get_subject (connection), gcal_conference_connection_get_issuer (connection),
    fused_remote_id ? fused_remote_id : "fused-future-id", "https://meet.google.com/abc-defg-hij", NULL);
  receipt->resource->capabilities = gcal_conference_provider_get_capabilities (GCAL_CONFERENCE_PROVIDER (service));
  g_task_return_pointer (task, receipt, (GDestroyNotify) gcal_conference_calendar_receipt_free);
}
/* #69: the old override, a meeting after the cut that Google kept, is its
 * occurrence, cancelled through the calendar API: Google's copy of the past
 * series then lacks its record and holds an EXDATE for it, as Google's
 * CalDAV feed shows a cancelled occurrence. */
extern void __real_gcal_conference_calendar_service_cancel_occurrence_async (void);
void
__wrap_gcal_conference_calendar_service_cancel_occurrence_async (GcalConferenceCalendarService *service, GcalConferenceConnection *connection,
  const char *account, ESource *source, const GcalConferenceResource *series, const char *occurrence,
  GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (service, cancel, callback, data);
  g_task_set_source_tag (task, __real_gcal_conference_calendar_service_cancel_occurrence_async);
  g_assert_cmpstr (account, ==, "goa:split");
  g_assert_cmpstr (series->remote_id, ==, "past-only-room");
  g_assert_cmpstr (occurrence, ==, "20261123T120000Z");
  fused_cancels++;
  g_autofree char *key = g_strdup_printf ("series@example.org|%s", occurrence);
  g_hash_table_remove (fused_backend->events, key);
  ECalComponent *stored = g_hash_table_lookup (fused_backend->events, "series@example.org|");
  g_assert_nonnull (stored);
  g_autoptr (ECalComponent) synced = e_cal_component_clone (stored);
  ICalTime *at = i_cal_time_new_from_string (occurrence);
  i_cal_component_take_property (e_cal_component_get_icalcomponent (synced), i_cal_property_new_exdate (at));
  g_object_unref (at);
  g_hash_table_replace (fused_backend->events, g_strdup ("series@example.org|"), g_object_ref (synced));
  g_task_return_boolean (task, TRUE);
}
/* #76: the old override moves into the future series, Google's event: it is
 * that series' occurrence, changed through the calendar API, and Google's
 * CalDAV feed then shows it as the future series' own record. */
extern void __real_gcal_conference_calendar_service_update_occurrence_async (void);
void
__wrap_gcal_conference_calendar_service_update_occurrence_async (GcalConferenceCalendarService *service, GcalConferenceConnection *connection,
  const char *account, ESource *source, const GcalConferenceResource *series, const char *occurrence, ECalComponent *desired,
  const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (service, cancel, callback, data);
  g_task_set_source_tag (task, __real_gcal_conference_calendar_service_update_occurrence_async);
  g_assert_cmpstr (account, ==, "goa:split");
  g_assert_cmpstr (series->remote_id, ==, fused_remote_id ? fused_remote_id : "fused-future-id");
  g_assert_cmpstr (occurrence, ==, "20261123T120000Z");
  g_assert_cmpstr (e_cal_component_get_uid (desired), ==, "fused-future@google.com");
  fused_amends++;
  g_autofree char *key = g_strdup_printf ("fused-future@google.com|%s", occurrence);
  g_hash_table_replace (fused_backend->events, g_strdup (key), e_cal_component_clone (desired));
  if (fused_edit) fused_edit (fused_backend->events);
  g_task_return_boolean (task, TRUE);
}
/* The test clients have no D-Bus proxy: a zone the calendar has not loaded
 * into the client cache is simply unavailable, as when EDS cannot answer. */
gboolean
__wrap_e_cal_client_get_timezone_sync (ECalClient *client, const char *tzid, ICalTimezone **out_zone,
                                       GCancellable *cancel, GError **error)
{
  *out_zone = e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (client), tzid);
  if (!*out_zone)
    g_set_error (error, E_CAL_CLIENT_ERROR, E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND, "Timezone %s is not loaded", tzid);
  return *out_zone != NULL;
}
gboolean __real_e_client_is_online (EClient *client);
/* The plain (not fused) calendar is online (#29 R8), unless a test says otherwise. */
static gboolean plain_online;
gboolean __wrap_e_client_is_online (EClient *client) { return fused_backend ? fake_online : plain_online || __real_e_client_is_online (client); }
/* The calendar's connection: connected unless a test says otherwise (#49).
 * connect_on_refresh: EDS connects it once asked to, its status reaching
 * this process a moment after the refresh's answer. */
static ESourceConnectionStatus plain_status = E_SOURCE_CONNECTION_STATUS_CONNECTED;
static gboolean connect_on_refresh;
static ESource *connecting_source;
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source);
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source) { return plain_status; }
static gboolean
connected_later (gpointer data)
{
  plain_status = E_SOURCE_CONNECTION_STATUS_CONNECTED;
  g_object_notify (G_OBJECT (connecting_source), "connection-status");
  g_clear_object (&connecting_source);
  return G_SOURCE_REMOVE;
}
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (connect_on_refresh && plain_status != E_SOURCE_CONNECTION_STATUS_CONNECTED && !connecting_source)
    {
      connecting_source = g_object_ref (e_client_get_source (client));
      g_timeout_add (20, connected_later, NULL);
    }
  refreshes++;
  if (fused_pending && refreshes == cache_after_refresh)
    g_hash_table_replace (fused_backend->events, g_strdup ("fused-future@google.com|"), g_object_ref (fused_pending));
  g_autoptr (GTask) task = g_task_new (client, cancel, callback, data);
  g_task_return_boolean (task, TRUE);
}
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error)
{ return g_task_propagate_boolean (G_TASK (result), error); }
/* Crash between calendar actions: copy the journal and the calendar exactly
 * when cursor @crash_cursor is first persisted, before the next action can be
 * dispatched, so a restart can resume from that durable state. */
static guint crash_cursor, crash_writes;
/* Or crash right after the user's split choice is first journaled (#11). */
static gboolean crash_on_choice;
static char *crash_db, *crash_live_db;
static GHashTable *crash_events;
static SeriesBackend *crash_backend;
static void
copy_database (const char *from, const char *to)
{
  sqlite3 *source = NULL, *destination = NULL;
  g_assert_cmpint (sqlite3_open (from, &source), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_open (to, &destination), ==, SQLITE_OK);
  sqlite3_backup *backup = sqlite3_backup_init (destination, "main", source, "main");
  g_assert_nonnull (backup);
  g_assert_cmpint (sqlite3_backup_step (backup, -1), ==, SQLITE_DONE);
  g_assert_cmpint (sqlite3_backup_finish (backup), ==, SQLITE_OK);
  sqlite3_close (destination); sqlite3_close (source);
}
static GHashTable *
copy_events (GHashTable *events)
{
  GHashTable *copy = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    g_hash_table_insert (copy, g_strdup (key), e_cal_component_clone (value));
  return copy;
}
static void
crash_snapshot (GcalConferenceOperation *op)
{
  if (crash_on_choice ? (crash_events || !op->split_choice)
                      : (!crash_cursor || crash_events || !op->split_series || op->split_action_index != crash_cursor)) return;
  copy_database (crash_live_db, crash_db);
  crash_events = copy_events (crash_backend->events);
  crash_writes = crash_backend->writes;
}
gboolean __real_gcal_conference_store_commit_split_future (GcalConferenceStore *, GcalConferenceOperation *, const char *, GError **);
gboolean
__wrap_gcal_conference_store_commit_split_future (GcalConferenceStore *store, GcalConferenceOperation *op, const char *revision, GError **error)
{
  gboolean ok = __real_gcal_conference_store_commit_split_future (store, op, revision, error);
  if (ok) crash_snapshot (op);
  return ok;
}
gboolean __real_gcal_conference_store_save_operation (GcalConferenceStore *, GcalConferenceOperation *, GError **);
gboolean
__wrap_gcal_conference_store_save_operation (GcalConferenceStore *store, GcalConferenceOperation *op, GError **error)
{
  gboolean ok = __real_gcal_conference_store_save_operation (store, op, error);
  if (ok) crash_snapshot (op);
  return ok;
}
static void done (GObject *source, GAsyncResult *result, gpointer data) { *(GAsyncResult **) data = g_object_ref (result); }
static GAsyncResult *wait_result (GAsyncResult **pending) {
  while (!*pending) {
    if (gcal_test_calendar_transport.identity_task) gcal_test_calendar_complete_identity ("owner@example.org");
    g_main_context_iteration (NULL, TRUE);
  }
  return g_steal_pointer (pending);
}
typedef struct { char *dir,*path; GcalConferenceStore *store; GcalManager *calendar_manager; GcalConferenceManager *manager; GListStore *calendars,*sources; GcalCalendar *calendar; GcalConferenceConnection *connection; GcalConferenceProvider *provider; SeriesBackend *backend; GcalEvent *master,*selected,*edited; } Fixture;
static void setup (Fixture *f, gconstpointer data) {
  f->dir = g_dir_make_tmp ("calendar-series-manager-XXXXXX", NULL); f->path = g_build_filename (f->dir, "operations.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (f->path); f->store = gcal_conference_store_new (file, NULL);
  f->calendars = gcal_test_calendar_model_new (); f->calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  /* A local calendar, online: a series it no longer has is gone (#29 R8). */
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "local");
  plain_online = TRUE;
  gboolean fused = GPOINTER_TO_UINT (data) >= 100;
  const char *account = fused ? "goa:split" : "source:source";
  if (fused) e_source_goa_set_account_id (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_GOA), "split");
  f->sources = g_list_store_new (E_TYPE_SOURCE); g_list_store_append (f->sources, gcal_calendar_get_source (f->calendar));
  f->backend = series_backend_new ();
  f->calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", f->backend, NULL);
  g_list_store_append (G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager)), f->calendar);
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", fused ? "meet" : "zoom", "host", fused ? "https://accounts.google.com" : "issuer", "host@example.org", "Host", NULL);
  if (fused) g_assert_true (gcal_conference_store_put_workstation_connection (f->store, f->connection, account, NULL));
  else g_assert_true (gcal_conference_store_put_connection (f->store, f->connection, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, account, gcal_conference_connection_get_uuid (f->connection), TRUE, NULL));
  if (fused)
    {
      g_autoptr (GcalConferenceHttp) http = gcal_conference_http_new ();
      g_autoptr (GcalConferenceWorkstation) auth = gcal_conference_workstation_new (http, NULL);
      f->provider = GCAL_CONFERENCE_PROVIDER (gcal_conference_calendar_service_new ("meet", auth, TRUE));
      fused_backend = f->backend;
    }
  else f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:series@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T120000Z\r\nDTEND:20261102T121500Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Original series\r\nDESCRIPTION:Preserve these notes\r\nEND:VEVENT\r\n");
  f->master = gcal_event_new (f->calendar, component, NULL);
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->source_uid = g_strdup ("source"); seed->target_uid = g_strdup ("source"); seed->event_uid = g_strdup ("series@example.org"); seed->recurrence_id = g_strdup (""); seed->account_key = g_strdup (account);
  seed->resource = gcal_conference_resource_new (fused ? "meet" : "zoom", gcal_conference_connection_get_uuid (f->connection), "host", fused ? "https://accounts.google.com" : "issuer", "past-only-room", fused ? "https://meet.google.com/xyz-abcd-efg" : "https://zoom.us/j/999", NULL);
  seed->resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK | (fused ? GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT : 0);
  g_assert_true (gcal_conference_event_apply (f->master, seed->resource, NULL)); seed->desired_ics = e_cal_component_get_as_string (gcal_event_get_component (f->master));
  g_assert_true (gcal_conference_store_commit_saved (f->store, seed, NULL)); seed->state = GCAL_CONFERENCE_OPERATION_DONE; g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_hash_table_insert (f->backend->events, series_backend_key_for (gcal_event_get_component (f->master)), e_cal_component_clone (gcal_event_get_component (f->master)));
  g_autoptr (ECalComponent) occurrence = e_cal_component_clone (gcal_event_get_component (f->master));
  ICalComponent *ical = e_cal_component_get_icalcomponent (occurrence);
  ICalTime *rid = i_cal_time_new_from_string ("20261116T120000Z"); i_cal_component_add_property (ical, i_cal_property_new_recurrenceid (rid));
  i_cal_component_set_dtstart (ical, rid); g_object_unref (rid);
  ICalTime *end = i_cal_time_new_from_string ("20261116T121500Z"); i_cal_component_set_dtend (ical, end); g_object_unref (end);
  f->selected = gcal_event_new (f->calendar, occurrence, NULL); f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");
  if (data)
    {
      g_autoptr (ECalComponent) detached = e_cal_component_clone (occurrence);
      ICalComponent *ical = e_cal_component_get_icalcomponent (detached);
      ICalProperty *rule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY); i_cal_component_remove_property (ical, rule); g_object_unref (rule);
      ICalTime *rid = i_cal_time_new_from_string ("20261123T120000Z"); i_cal_component_set_recurrenceid (ical, rid); g_object_unref (rid);
      ICalTime *start = i_cal_time_new_from_string ("20261123T130000Z"), *end = i_cal_time_new_from_string ("20261123T131500Z");
      i_cal_component_set_dtstart (ical, start); i_cal_component_set_dtend (ical, end); g_object_unref (start); g_object_unref (end);
      i_cal_component_set_summary (ical, "Moved future exception");
      g_hash_table_insert (f->backend->events, series_backend_key_for (detached), g_object_ref (detached));
    }
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL); gcal_conference_manager_add_provider (f->manager, f->provider);
}
static void teardown (Fixture *f, gconstpointer data) {
  crash_cursor = crash_writes = 0; crash_on_choice = FALSE; crash_backend = NULL; g_clear_pointer (&crash_events, g_hash_table_unref);
  plain_online = FALSE;
  if (crash_db) g_unlink (crash_db);
  g_clear_pointer (&crash_db, g_free); crash_live_db = NULL;
  fused_remote_id = NULL;
  plain_status = E_SOURCE_CONNECTION_STATUS_CONNECTED; connect_on_refresh = FALSE; g_assert_null (connecting_source);
  fused_backend = NULL; fused_saves = fused_patches = fused_cancels = fused_amends = refreshes = cache_after_refresh = 0; fused_lost_reply = fake_online = FALSE; fail_list_owned = FALSE; fused_edit = NULL; g_clear_object (&fused_pending);
  g_clear_object (&f->edited); g_clear_object (&f->selected); g_clear_object (&f->master); g_clear_object (&f->manager); g_clear_object (&f->calendar_manager); g_clear_object (&f->backend); g_clear_object (&f->provider); g_clear_object (&f->connection); g_clear_object (&f->calendar); g_clear_object (&f->sources); g_clear_object (&f->calendars); g_clear_object (&f->store); gcal_test_calendar_transport_clear (); g_unlink (f->path); g_rmdir (f->dir); g_free (f->path); g_free (f->dir);
}
static void independent_future_room (Fixture *f, gconstpointer data) {
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP };
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error); g_assert_nonnull (op); g_test_message ("state=%u reason=%u cursor=%u provider=%u writes=%u planned=%d", op->state, op->reason, op->split_action_index, gcal_test_conference_provider_get_calls (f->provider), f->backend->writes, op->split_before_set_ics != NULL); g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (op->split_series); g_assert_true (op->split_future_committed); g_assert_true (op->split_source_committed);
  g_assert_cmpuint (f->backend->writes, ==, 2); g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (past); g_assert_nonnull (future); g_assert_cmpstr (past->remote_id, !=, future->remote_id);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
unverifiable_ownership_keeps_created_room (Fixture *f, gconstpointer data)
{
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP };
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;

  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice,
                                      GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  while (gcal_test_conference_provider_get_calls (f->provider) == 0)
    {
      if (gcal_test_calendar_transport.identity_task)
        gcal_test_calendar_complete_identity ("owner@example.org");
      g_main_context_iteration (NULL, TRUE);
    }

  /* The room now exists remotely; the ownership store cannot be read. */
  fail_list_owned = TRUE;
  gcal_test_conference_provider_complete_create (f->provider, TRUE);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  fail_list_owned = FALSE;

  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (op);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_STORAGE);

  /* The created room must be journaled, not freed as an apparent duplicate. */
  g_assert_nonnull (op->resource);
  g_assert_cmpstr (op->resource->remote_id, ==, "owned-resource");
  g_autoptr (GcalConferenceOperation) stored = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_nonnull (stored);
  g_assert_nonnull (stored->resource);
  g_assert_cmpstr (stored->resource->remote_id, ==, "owned-resource");
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}

static GcalConferenceOperation *
run_split (Fixture *f, GcalConferenceChoiceKind kind)
{
  GcalConferenceChoice choice = { .kind = kind }; GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  GcalConferenceOperation *op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error); g_assert_nonnull (op); return op;
}
static GcalConferenceOperation *
reopen_and_retry (Fixture *f, const char *uuid)
{
  g_autoptr (GFile) file = g_file_new_for_path (f->path); f->store = gcal_conference_store_new (file, NULL);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_retry_async (f->manager, uuid, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, &error)); g_assert_no_error (error);
  return gcal_conference_store_load_operation (f->store, uuid, NULL);
}
static GcalConferenceOperation *
restart_and_retry (Fixture *f, const char *uuid)
{
  g_clear_object (&f->manager); g_clear_object (&f->store);
  return reopen_and_retry (f, uuid);
}
static void
crash_between_actions (Fixture *f, gconstpointer data)
{
  /* Actions: future master, future override, source master, old override.
   * A crash right after cursor k is durable must resume with action k, which
   * was never dispatched, instead of treating it as an unknown outcome. */
  crash_cursor = GPOINTER_TO_UINT (data);
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (g_variant_n_children (finished->split_actions), ==, 4);
  g_assert_nonnull (crash_events);
  g_assert_cmpuint (crash_writes, ==, crash_cursor);

  g_clear_object (&f->manager); g_clear_object (&f->store);
  copy_database (crash_db, f->path);
  g_hash_table_remove_all (f->backend->events);
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, crash_events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    g_hash_table_insert (f->backend->events, g_strdup (key), e_cal_component_clone (value));
  f->backend->writes = crash_writes;
  crash_cursor = 0;

  g_autoptr (GcalConferenceOperation) recovered = reopen_and_retry (f, finished->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (recovered->split_future_committed); g_assert_true (recovered->split_source_committed);
  /* Every remaining action ran exactly once; nothing was replayed or skipped. */
  g_assert_cmpuint (f->backend->writes, ==, 4);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", recovered->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (past); g_assert_nonnull (future); g_assert_cmpstr (past->remote_id, !=, future->remote_id);
}
static void
first_future_commit_is_ready (Fixture *f, gconstpointer data)
{
  /* The durable state written with the first future ownership must already
   * say "ready for the next action", never "an action is in flight". */
  crash_cursor = 1;
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_clear_object (&f->manager); g_clear_object (&f->store);
  copy_database (crash_db, f->path);
  g_autoptr (GFile) file = g_file_new_for_path (f->path); f->store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceOperation) crashed = gcal_conference_store_load_operation (f->store, finished->uuid, NULL);
  g_assert_nonnull (crashed);
  g_assert_true (crashed->split_future_committed);
  g_assert_cmpuint (crashed->split_action_index, ==, 1);
  g_assert_cmpint (crashed->state, ==, GCAL_CONFERENCE_OPERATION_REMOTE_READY);
  g_clear_object (&f->store);
}
static void
set_series_notes (Fixture *f, const char *before, const char *edited)
{
  ECalComponent *master = g_hash_table_lookup (f->backend->events, "series@example.org|");
  i_cal_component_set_description (e_cal_component_get_icalcomponent (master), before);
  gcal_event_set_description (f->selected, before);
  gcal_event_set_description (f->edited, edited);
}
static char *
stored_notes (Fixture *f, const char *key)
{
  ECalComponent *component = g_hash_table_lookup (f->backend->events, key);
  g_assert_nonnull (component);
  return g_strdup (i_cal_component_get_description (e_cal_component_get_icalcomponent (component)));
}
static void
past_legacy_notes_are_migrated (Fixture *f, gconstpointer data)
{
  /* The rewritten past master keeps its own room and the user's notes, but
   * its old internal block becomes the current public text. */
  const char *legacy = "Preserve these notes\n\n[Calendar video conference]\nZoom\nhttps://zoom.us/j/999\n[/Calendar video conference]";
  set_series_notes (f, legacy, legacy);
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_autofree char *past = stored_notes (f, "series@example.org|");
  g_assert_nonnull (strstr (past, "Preserve these notes"));
  g_assert_nonnull (strstr (past, "Join Zoom meeting\nhttps://zoom.us/j/999"));
  g_assert_null (strstr (past, "[Calendar video conference]"));
  g_autofree char *future_key = g_strdup_printf ("%s|", op->saved_event_uid);
  g_autofree char *future = stored_notes (f, future_key);
  g_assert_nonnull (strstr (future, "Preserve these notes"));
  g_assert_null (strstr (future, "[Calendar video conference]"));
  g_assert_null (strstr (future, "https://zoom.us/j/999"));
  /* The journal keeps the exact bytes the calendar held before the split. */
  g_autoptr (GRegex) fold = g_regex_new ("\\r\\n[ \\t]", 0, 0, NULL);
  g_autofree char *journal_before = g_regex_replace_literal (fold, op->split_before_set_ics, -1, 0, "", 0, NULL);
  g_autofree char *journal_past = g_regex_replace_literal (fold, op->split_past_set_ics, -1, 0, "", 0, NULL);
  g_assert_nonnull (strstr (journal_before, "[Calendar video conference]"));
  g_assert_null (strstr (journal_past, "[Calendar video conference]"));
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
}
static void
untouched_past_override_keeps_its_bytes (Fixture *f, gconstpointer data)
{
  /* A past override the split does not rewrite keeps its exact bytes, old
   * internal block included: migrating it would mail attendees about a
   * meeting that already happened. */
  g_autoptr (ECalComponent) past = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:series@example.org\r\n"
    "DTSTAMP:20261101T000000Z\r\nRECURRENCE-ID:20261109T120000Z\r\nDTSTART:20261109T130000Z\r\nDTEND:20261109T131500Z\r\n"
    "SUMMARY:Moved past meeting\r\nDESCRIPTION:Past notes\\n\\n[Calendar video conference]\\nZoom\\nhttps://zoom.us/j/999\\n[/Calendar video conference]\r\n"
    "END:VEVENT\r\n");
  g_assert_nonnull (past);
  g_hash_table_insert (f->backend->events, series_backend_key_for (past), e_cal_component_clone (past));
  g_autofree char *key = series_backend_key_for (past);
  g_autofree char *before = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, key));
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  /* Future master and truncated past master only. */
  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_autofree char *after = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, key));
  g_assert_cmpstr (after, ==, before);
}
static void
past_foreign_notes_stop_the_split (Fixture *f, gconstpointer data)
{
  /* The past series would keep advertising a link that is not its owned
   * room. Stop before any room or calendar effect instead of rewriting it. */
  set_series_notes (f, "Notes\n\nJoin Zoom meeting\nhttps://zoom.us/j/555", "Notes");
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_null (op); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_autoptr (GListModel) records = gcal_conference_store_list_pending (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (records), ==, 0);
  g_autofree char *past = stored_notes (f, "series@example.org|");
  g_assert_nonnull (strstr (past, "https://zoom.us/j/555"));
}
static void
lost_calendar_reply (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data), boundary = (mode - 1) % 4 + 1;
  gboolean applied = mode <= 4;
  f->backend->fail_at = boundary; f->backend->apply_lost = applied;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_cmpuint (op->split_action_index, ==, boundary - 1);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  if (applied || boundary >= 3)
    {
      g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_true (recovered->split_future_committed); g_assert_true (recovered->split_source_committed);
      g_assert_cmpuint (f->backend->writes, ==, applied ? 4 : 5);
    }
  else
    {
      g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_false (recovered->calendar_committed);
      g_assert_cmpuint (f->backend->writes, ==, boundary); /* Never replay uncertain CREATE. */
    }
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void past_moved (GHashTable *events);
static void
partial_conflict_retains_both_rooms (Fixture *f, gconstpointer data)
{
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_moved;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_true (op->split_future_committed); g_assert_false (op->split_source_committed);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (old); g_assert_nonnull (future); g_assert_cmpstr (old->remote_id, !=, future->remote_id);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
future_without_conference_keeps_past_room (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_NONE);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (old); g_assert_null (future);
  g_autofree char *key = g_strdup_printf ("%s|", op->saved_event_uid);
  ECalComponent *component = g_hash_table_lookup (f->backend->events, key);
  g_autofree char *uri = gcal_conference_component_dup_join_uri (component); g_assert_null (uri);
}
static void
lost_room_create_never_recreates (Fixture *f, gconstpointer data)
{
  gcal_test_conference_provider_fail_create_once (f->provider, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}
static void
series_deletion_is_independent (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  gboolean future_first = GPOINTER_TO_INT (data);
  const char *first_uid = future_first ? op->saved_event_uid : "series@example.org";
  const char *remaining_uid = future_first ? "series@example.org" : op->saved_event_uid;
  g_autofree char *key = g_strdup_printf ("%s|", first_uid);
  ECalComponent *component = g_hash_table_lookup (f->backend->events, key);
  g_autoptr (GcalEvent) event = gcal_event_new (f->calendar, component, NULL);
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_remove_async (f->manager, event, GCAL_RECURRENCE_MOD_ALL, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, &error)); g_assert_no_error (error);
  g_autoptr (GcalConferenceResource) remaining = gcal_conference_store_lookup_owned (f->store, "source", remaining_uid, "", NULL, NULL);
  g_autoptr (GcalConferenceResource) deleted = gcal_test_conference_provider_dup_deleted_resource (f->provider);
  g_assert_nonnull (remaining); g_assert_nonnull (deleted); g_assert_cmpstr (deleted->remote_id, !=, remaining->remote_id);
}
static void
fused_split_receipt_and_cache (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data) - 100;
  fake_online = TRUE; cache_after_refresh = mode == 1 ? 2 : mode == 2 ? 20 : 0; fused_lost_reply = mode == 3;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (fused_saves, ==, 1);
  if (mode == 3)
    {
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
      g_assert_null (op->resource); g_assert_false (op->split_future_committed);
      g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
      g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
      g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpuint (fused_saves, ==, 1); g_assert_cmpuint (f->backend->writes, ==, 0);
      return;
    }
  g_assert_true (op->split_future_committed);
  g_assert_cmpstr (op->saved_event_uid, ==, "fused-future@google.com");
  if (mode == 2)
    {
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpuint (refreshes, ==, 3); g_assert_cmpuint (f->backend->writes, ==, 0);
      g_assert_false (op->split_source_committed); return;
    }
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  /* Nothing written to the calendar alone: no master CREATE, the future
   * override is Google's changed occurrence of the future series (#76), the
   * past master Google's PATCH (#68), and the old override Google's
   * cancelled occurrence (#69), which all tell the guests. */
  g_assert_cmpuint (f->backend->writes, ==, 0); g_assert_cmpuint (fused_amends, ==, 1);
  g_assert_cmpuint (fused_patches, ==, 1); g_assert_cmpuint (fused_cancels, ==, 1);
  g_assert_false (g_hash_table_contains (f->backend->events, "series@example.org|20261123T120000Z"));
  /* Three more: the change's own, the PATCH's, which brings Google's past
   * series in, and the cancel's. */
  g_assert_cmpuint (refreshes, ==, mode == 1 ? 5 : 3);
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (old); g_assert_nonnull (future); g_assert_cmpstr (old->remote_id, !=, future->remote_id);
  g_assert_true (g_hash_table_contains (f->backend->events, "fused-future@google.com|20261123T120000Z"));
}
static void
select_first_occurrence (Fixture *f)
{
  GcalEvent *events[] = { f->selected, f->edited };
  for (guint i = 0; i < 2; i++) {
    ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (events[i]));
    ICalTime *start = i_cal_time_new_from_string ("20261102T120000Z"), *end = i_cal_time_new_from_string ("20261102T121500Z");
    i_cal_component_set_recurrenceid (ical, start); i_cal_component_set_dtstart (ical, start); i_cal_component_set_dtend (ical, end);
    g_object_unref (start); g_object_unref (end);
  }
}
static void
empty_past_is_not_split (Fixture *f, gconstpointer data)
{
  /* From the first occurrence, "this and future" is the whole series. A split
   * would mint a new UID, remove the original and delete its room; refuse it
   * before any effect so the caller saves the series in place instead. */
  select_first_occurrence (f);
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_null (op); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpuint (f->backend->writes, ==, 0); g_assert_cmpuint (fused_saves, ==, 0);
  if (GPOINTER_TO_UINT (data) < 100)
    {
      g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
    }
  g_autoptr (GListModel) records = gcal_conference_store_list_pending (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (records), ==, 0);
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
  g_assert_true (g_hash_table_contains (f->backend->events, "series@example.org|"));
}
static void
cancel_staged_future_room (Fixture *f, gconstpointer data)
{
  gcal_test_conference_provider_delay_create (f->provider);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, cancel, done, &pending);
  while (!gcal_test_conference_provider_get_calls (f->provider)) g_main_context_iteration (NULL, TRUE);
  g_cancellable_cancel (cancel); gcal_test_conference_provider_complete_create (f->provider, TRUE);
  g_autoptr (GAsyncResult) result = wait_result (&pending); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error); g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (op->cancel_requested); g_assert_false (op->calendar_committed); g_assert_cmpuint (f->backend->writes, ==, 0);
  g_autoptr (GcalConferenceResource) deleted = gcal_test_conference_provider_dup_deleted_resource (f->provider);
  g_assert_nonnull (deleted); g_assert_cmpstr (deleted->remote_id, ==, "owned-resource");
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
}
static void
cancel_with_lost_room_reply_is_retained (Fixture *f, gconstpointer data)
{
  /* Cancelled while the room was being created, then the reply was lost: the
   * room may exist. It must stay pending, never be forgotten as done. */
  gcal_test_conference_provider_delay_create (f->provider);
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, cancel, done, &pending);
  while (!gcal_test_conference_provider_get_calls (f->provider)) g_main_context_iteration (NULL, TRUE);
  g_cancellable_cancel (cancel);
  while (g_main_context_iteration (NULL, FALSE)) ;
  gcal_test_conference_provider_complete_create (f->provider, FALSE);
  g_autoptr (GAsyncResult) result = wait_result (&pending); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error); g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN);
  g_assert_true (op->cancel_requested);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_autoptr (GListModel) records = gcal_conference_store_list_pending (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (records), ==, 1);
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
}
static void
old_room_under_alias_profile_is_rejected (Fixture *f, gconstpointer data)
{
  /* A second connection profile for the same Zoom owner. If creation hands
   * back the original room under that alias, it is not a new room: never
   * adopt it, write it to the future series, or delete it when cancelling. */
  gboolean cancelled = GPOINTER_TO_INT (data);
  g_autoptr (GcalConferenceConnection) alias = gcal_conference_connection_new ("4c0b6e8e-6a43-4a43-9b0e-2f4f9c2f61aa", "zoom", "host", "issuer", "host@example.org", "Host alias", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, alias, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (alias), TRUE, NULL));
  gcal_test_conference_provider_set_create_remote_id (f->provider, "past-only-room");
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  if (cancelled) gcal_test_conference_provider_delay_create (f->provider);
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_CONNECTION, .connection_uuid = (char *) gcal_conference_connection_get_uuid (alias) };
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice,
    GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, cancel, done, &pending);
  if (cancelled)
    {
      while (!gcal_test_conference_provider_get_calls (f->provider)) g_main_context_iteration (NULL, TRUE);
      g_cancellable_cancel (cancel);
      while (g_main_context_iteration (NULL, FALSE)) ;
      gcal_test_conference_provider_complete_create (f->provider, TRUE);
    }
  g_autoptr (GAsyncResult) result = wait_result (&pending); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_assert_null (op->resource);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
}
static void
unrelated_owned_room_is_rejected (Fixture *f, gconstpointer data)
{
  /* Another meeting's room (for example an orphaned earlier one) handed back
   * by creation is not new either: never adopt, write or delete it. */
  g_autoptr (GcalConferenceOperation) other = gcal_conference_operation_new ();
  other->source_uid = g_strdup ("source"); other->target_uid = g_strdup ("source");
  other->event_uid = g_strdup ("testing@example.org"); other->recurrence_id = g_strdup (""); other->account_key = g_strdup ("source:source");
  other->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer", "testing-room", "https://zoom.us/j/777", NULL);
  other->resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  other->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:testing@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261103T120000Z\r\nDTEND:20261103T121500Z\r\nSUMMARY:Testing\r\nEND:VEVENT\r\n");
  g_assert_true (gcal_conference_store_commit_saved (f->store, other, NULL)); other->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, other, NULL));
  gcal_test_conference_provider_set_create_remote_id (f->provider, "testing-room");
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_assert_null (op->resource);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) testing = gcal_conference_store_lookup_owned (f->store, "source", "testing@example.org", "", NULL, NULL);
  g_assert_nonnull (testing); g_assert_cmpstr (testing->remote_id, ==, "testing-room");
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
}
static void
fused_old_room_receipt_is_not_adopted (Fixture *f, gconstpointer data)
{
  /* A calendar-bound receipt that carries the past series' own room must not
   * become the future room; the outcome stays unresolved and is never redone. */
  fake_online = TRUE; fused_remote_id = "past-only-room";
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (fused_saves, ==, 1);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_null (op->resource); g_assert_false (op->split_future_committed);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (fused_saves, ==, 1); g_assert_cmpuint (f->backend->writes, ==, 0);
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (old->remote_id, ==, "past-only-room");
}
static void
fused_receipt_bookkeeping_restart (Fixture *f, gconstpointer data)
{
  sqlite3 *db = NULL; g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "CREATE TRIGGER stop_future BEFORE INSERT ON ownership WHEN NEW.event_uid <> 'series@example.org' BEGIN SELECT RAISE(ABORT,'fixture'); END;", NULL, NULL, NULL), ==, SQLITE_OK);
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) failed = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_null (failed); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_autoptr (GListModel) records = gcal_conference_store_list_pending (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (records), ==, 1);
  g_autoptr (GcalConferenceOperation) staged = g_list_model_get_item (records, 0);
  g_assert_cmpstr (staged->saved_event_uid, ==, "fused-future@google.com"); g_assert_nonnull (staged->resource);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, staged->uuid));
  g_assert_cmpint (sqlite3_exec (db, "DROP TRIGGER stop_future", NULL, NULL, NULL), ==, SQLITE_OK); sqlite3_close (db);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, staged->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  /* The future override is Google's changed occurrence (#76): no calendar write. */
  g_assert_cmpuint (fused_saves, ==, 1); g_assert_cmpuint (f->backend->writes, ==, 0); g_assert_cmpuint (fused_amends, ==, 1);
  g_assert_cmpuint (fused_patches, ==, 1); g_assert_cmpuint (fused_cancels, ==, 1);
}
static void
plain_series_future_edit_is_not_split (Fixture *f, gconstpointer data)
{
  /* A recurring event without a managed conference keeps the native
   * calendar this-and-future edit: same UID, no split journal, no room. */
  g_autoptr (ECalComponent) master = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:plain@example.org\r\nDTSTAMP:20261101T000000Z\r\nDTSTART:20261102T150000Z\r\nDTEND:20261102T153000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Plain series\r\nEND:VEVENT\r\n");
  g_hash_table_insert (f->backend->events, series_backend_key_for (master), e_cal_component_clone (master));
  g_autoptr (ECalComponent) occurrence = e_cal_component_clone (master);
  ICalComponent *ical = e_cal_component_get_icalcomponent (occurrence);
  ICalTime *rid = i_cal_time_new_from_string ("20261116T150000Z"), *end = i_cal_time_new_from_string ("20261116T153000Z");
  i_cal_component_set_recurrenceid (ical, rid); i_cal_component_set_dtstart (ical, rid); i_cal_component_set_dtend (ical, end);
  g_object_unref (rid); g_object_unref (end);
  g_autoptr (GcalEvent) selected = gcal_event_new (f->calendar, occurrence, NULL);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (selected); gcal_event_set_summary (edited, "Renamed plain");
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, selected, edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error); g_assert_nonnull (op);
  g_assert_false (op->split_series);
  g_assert_cmpint (op->mod, ==, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE);
  g_assert_cmpstr (op->event_uid, ==, "plain@example.org");
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "plain@example.org", "", NULL, NULL);
  g_assert_null (owned);
}
static void
move_helper_uses_the_planner (Fixture *f, gconstpointer data)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;

  /* A move keeps the existing conference and must still split a room series
   * exactly like an editor save, instead of writing the calendar directly. */
  gcal_event_save_move_async (f->calendar_manager, f->manager, f->selected, f->edited,
                              GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, NULL);
  while (f->backend->writes < 2 && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }

  /* The move is fire-and-forget: let it finish its bookkeeping here, or its
   * completion runs during a later test against a torn-down journal. */
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  while (g_list_model_get_n_items (pending) && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (1000);
    }
  while (g_main_context_iteration (NULL, FALSE)) ;

  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_assert_nonnull (past);
}
/* Put the journal and calendar back to the durable state captured by
 * crash_snapshot(), as a restart after a crash would find them. */
static void
restore_crash_state (Fixture *f)
{
  g_clear_object (&f->manager); g_clear_object (&f->store);
  copy_database (crash_db, f->path);
  g_hash_table_remove_all (f->backend->events);
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, crash_events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    g_hash_table_insert (f->backend->events, g_strdup (key), e_cal_component_clone (value));
  f->backend->writes = crash_writes;
  crash_cursor = 0;
}
/* A cancellation token that fired after the split was committed: only the
 * durable flag survives, exactly as persist_cancellation() writes it. */
static void
persist_late_cancel (Fixture *f, const char *uuid)
{
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_store_load_operation (store, uuid, NULL);
  g_assert_nonnull (op);
  op->cancel_requested = TRUE;
  g_assert_true (gcal_conference_store_save_operation (store, op, NULL));
}
static void
reopen_manager (Fixture *f)
{
  g_autoptr (GFile) file = g_file_new_for_path (f->path); f->store = gcal_conference_store_new (file, NULL);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
}
static void
recover_at_startup (Fixture *f)
{
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, &error)); g_assert_no_error (error);
}
/* The journal's rows, oldest first, as stored. */
static GPtrArray *
journaled_rows (Fixture *f)
{
  GPtrArray *rows = g_ptr_array_new_with_free_func (g_object_unref);
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload FROM operations ORDER BY rowid", -1, &stmt, NULL), ==, SQLITE_OK);
  while (sqlite3_step (stmt) == SQLITE_ROW)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT, (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
      g_assert_no_error (error);
      GcalConferenceOperation *row = gcal_conference_operation_deserialize (value, &error);
      g_assert_no_error (error);
      g_ptr_array_add (rows, row);
    }
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return rows;
}
/* #77 L3: the room's create outcome was unknown, and Zoom refuses the
 * reconcile asked after it. That refusal does not show the room was never
 * made, so the split is not ended as refused: it stops for the user, its
 * check journaled, nothing written. What a Retry then does is #80. */
static void
split_reconcile_refused_stops (Fixture *f, gconstpointer data)
{
  gcal_test_conference_provider_set_capabilities (f->provider, GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE |
                                                  GCAL_CONFERENCE_CAPABILITY_SERIES_LINK | GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE);
  gcal_test_conference_provider_fail_create_once (f->provider, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN);
  gcal_test_conference_provider_fail_reconcile_once_with_refusal (f->provider, GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_nonnull (recovered);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (recovered->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpint (recovered->refusal, ==, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  g_assert_false (recovered->cancel_requested);
  g_assert_null (recovered->resource);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 2);
  g_autoptr (GcalConferenceRequest) asked = gcal_test_conference_provider_dup_reconcile_request (f->provider);
  g_assert_nonnull (asked);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
}
/* #59, #77: Zoom refuses the future half's room. A confirmed refusal created
 * nothing and the plan is frozen only once the room exists, so the split
 * ends refused, as a Meet split does (#67): the check beside the error,
 * journaled as a split cancelled before its plan, nothing pending, nothing
 * written, and nothing asked again after a restart. */
static void
split_refusal_names_its_check (Fixture *f, gconstpointer data)
{
  gcal_test_conference_provider_fail_create_once_with_refusal (f->provider, GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_null (op);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, error), ==, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  {
    g_autoptr (GPtrArray) rows = journaled_rows (f);
    GcalConferenceOperation *journaled = NULL;
    for (guint i = 0; i < rows->len; i++)
      if (((GcalConferenceOperation *) g_ptr_array_index (rows, i))->split_series)
        { g_assert_null (journaled); journaled = g_ptr_array_index (rows, i); }
    g_assert_nonnull (journaled);
    g_assert_cmpint (journaled->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
    g_assert_cmpint (journaled->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
    g_assert_cmpint (journaled->refusal, ==, GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION);
    g_assert_true (journaled->cancel_requested);
    g_assert_false (journaled->has_resume_state);
    g_assert_null (journaled->split_actions);
    g_assert_null (journaled->resource);
  }
  g_clear_object (&f->manager); g_clear_object (&f->store);
  reopen_manager (f);
  recover_at_startup (f);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 0);
}
static GcalConferenceOperation *
retry_operation (Fixture *f, const char *uuid)
{
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_retry_async (f->manager, uuid, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, &error)); g_assert_no_error (error);
  return gcal_conference_store_load_operation (f->store, uuid, NULL);
}
static void
assert_independent_rooms (Fixture *f, GcalConferenceOperation *op)
{
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (past); g_assert_nonnull (future);
  g_assert_cmpstr (past->remote_id, ==, "past-only-room"); g_assert_cmpstr (past->remote_id, !=, future->remote_id);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
late_cancel_resumes_on_explicit_retry (Fixture *f, gconstpointer data)
{
  /* Cancel arrived after two of four actions were written. The split can no
   * longer be undone: startup recovery must not continue it on its own, and
   * an explicit Retry is the user's authorization to finish it. */
  crash_cursor = 2;
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (g_variant_n_children (finished->split_actions), ==, 4);
  restore_crash_state (f);
  persist_late_cancel (f, finished->uuid);
  reopen_manager (f);

  recover_at_startup (f);
  g_autoptr (GcalConferenceOperation) held = gcal_conference_store_load_operation (f->store, finished->uuid, NULL);
  g_assert_cmpint (held->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_true (held->cancel_requested);
  g_assert_cmpuint (held->split_action_index, ==, 2);
  g_assert_cmpuint (f->backend->writes, ==, 2);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, finished->uuid));

  g_autoptr (GcalConferenceOperation) resumed = retry_operation (f, finished->uuid);
  g_assert_cmpint (resumed->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_false (resumed->cancel_requested);
  g_assert_true (resumed->split_future_committed); g_assert_true (resumed->split_source_committed);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_independent_rooms (f, resumed);
}
static void
late_cancel_after_last_action_finishes (Fixture *f, gconstpointer data)
{
  /* Every calendar action is confirmed; only the local source bookkeeping is
   * left. A late cancellation cannot undo anything, so recovery finishes it. */
  crash_cursor = 4;
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  restore_crash_state (f);
  persist_late_cancel (f, finished->uuid);
  reopen_manager (f);

  recover_at_startup (f);
  g_autoptr (GcalConferenceOperation) recovered = gcal_conference_store_load_operation (f->store, finished->uuid, NULL);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (recovered->split_source_committed); g_assert_true (recovered->calendar_committed);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_independent_rooms (f, recovered);
}
static void
fused_receipt_late_cancel_clears_with_one_retry (Fixture *f, gconstpointer data)
{
  /* The calendar-bound receipt already saved the future series, then local
   * bookkeeping failed and a cancellation arrived. The split can no longer be
   * undone, so the user's single Retry must finish it (#10). */
  sqlite3 *db = NULL; g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "CREATE TRIGGER stop_future BEFORE INSERT ON ownership WHEN NEW.event_uid <> 'series@example.org' BEGIN SELECT RAISE(ABORT,'fixture'); END;", NULL, NULL, NULL), ==, SQLITE_OK);
  GcalConferenceChoice choice = { .kind = GCAL_CONFERENCE_CHOICE_KEEP }; GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->selected, f->edited, f->calendar, &choice, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending); g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) failed = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_null (failed); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_autoptr (GListModel) records = gcal_conference_store_list_pending (f->store, NULL);
  g_assert_cmpuint (g_list_model_get_n_items (records), ==, 1);
  g_autoptr (GcalConferenceOperation) staged = g_list_model_get_item (records, 0);
  g_assert_nonnull (staged->resource); g_assert_cmpuint (staged->split_action_index, ==, 0);
  g_assert_cmpint (sqlite3_exec (db, "DROP TRIGGER stop_future", NULL, NULL, NULL), ==, SQLITE_OK); sqlite3_close (db);
  g_clear_object (&f->manager); g_clear_object (&f->store);
  persist_late_cancel (f, staged->uuid);
  g_autoptr (GcalConferenceOperation) recovered = reopen_and_retry (f, staged->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_false (recovered->cancel_requested);
  /* The future override is Google's changed occurrence (#76): no calendar write. */
  g_assert_cmpuint (fused_saves, ==, 1); g_assert_cmpuint (f->backend->writes, ==, 0); g_assert_cmpuint (fused_amends, ==, 1);
  g_assert_cmpuint (fused_patches, ==, 1); g_assert_cmpuint (fused_cancels, ==, 1);
}
static void
final_source_revision_is_observed (Fixture *f, gconstpointer data)
{
  /* EDS bumps SEQUENCE and LAST-MODIFIED on the written master. The past
   * ownership must record what the calendar holds, not the planned bytes. */
  f->backend->native_revisions = TRUE;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_autofree char *revision = NULL;
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", &revision, NULL);
  g_assert_nonnull (past); g_assert_nonnull (revision);
  g_autoptr (ECalComponent) recorded = e_cal_component_new_from_string (revision);
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_nonnull (recorded); g_assert_nonnull (stored);
  g_assert_cmpint (e_cal_component_get_sequence (recorded), ==, e_cal_component_get_sequence (stored));
  g_assert_nonnull (strstr (revision, "LAST-MODIFIED:20261121T090000Z"));
}
static void
final_read_failure_stays_retryable (Fixture *f, gconstpointer data)
{
  /* All four actions are confirmed but the final read fails: keep the split
   * pending instead of recording an unobserved revision, and finish on Retry. */
  f->backend->fail_lookups_from = 4;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (op->split_action_index, ==, 4);
  g_assert_false (op->split_source_committed);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  f->backend->fail_lookups_from = 0;
  g_autoptr (GcalConferenceOperation) finished = retry_operation (f, op->uuid);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (finished->split_source_committed);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_independent_rooms (f, finished);
}
/* A zone only the calendar defines (Exchange and some CalDAV servers send
 * these), with the US Eastern rules. libical does not know it by name. */
static ICalTimezone *
custom_eastern (void)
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
static void
replace_property (ECalComponent *component, const char *text)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  ICalProperty *replacement = i_cal_property_new_from_string (text);
  g_assert_nonnull (replacement);
  ICalProperty *old = i_cal_component_get_first_property (ical, i_cal_property_isa (replacement));
  if (old) { i_cal_component_remove_property (ical, old); g_object_unref (old); }
  i_cal_component_take_property (ical, replacement);
}
static void
external_past_edit_after_last_action (Fixture *f, guint mode)
{
  /* All four actions are confirmed, then the past series changes elsewhere
   * before the final read (#9). Mode 0: an ordinary edit (renamed, a guest
   * added) keeps the room and the truncation, so Retry records the observed
   * revision and finishes. Mode 1 drops the room link, mode 2 undoes the
   * truncation, mode 3 adds a past record: all stay pending. Nothing is
   * rewritten and no room deleted. */
  f->backend->fail_lookups_from = 4;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (op->split_action_index, ==, 4);
  f->backend->fail_lookups_from = 0;
  ECalComponent *past = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_nonnull (past);
  ICalComponent *ical = e_cal_component_get_icalcomponent (past);
  if (mode == 0)
    {
      i_cal_component_set_summary (ical, "Renamed elsewhere");
      i_cal_component_take_property (ical, i_cal_property_new_from_string ("ATTENDEE;PARTSTAT=ACCEPTED:mailto:guest@example.org"));
    }
  else if (mode == 1)
    i_cal_component_set_description (ical, "Preserve these notes");
  else if (mode == 2)
    replace_property (past, "RRULE:FREQ=WEEKLY;COUNT=4");
  else
    {
      /* A guest's reply detaches one past meeting into a new record. */
      g_autoptr (ECalComponent) reply = e_cal_component_clone (past);
      ICalComponent *detached = e_cal_component_get_icalcomponent (reply);
      ICalProperty *rule = i_cal_component_get_first_property (detached, I_CAL_RRULE_PROPERTY);
      i_cal_component_remove_property (detached, rule); g_object_unref (rule);
      replace_property (reply, "RECURRENCE-ID:20261109T120000Z");
      replace_property (reply, "DTSTART:20261109T120000Z"); replace_property (reply, "DTEND:20261109T121500Z");
      i_cal_component_set_summary (detached, "Guest replied");
      series_backend_put (f->backend, reply);
    }
  g_autofree char *external = e_cal_component_get_as_string (past);

  g_autoptr (GcalConferenceOperation) retried = retry_operation (f, op->uuid);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autofree char *after = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, "series@example.org|"));
  g_assert_cmpstr (after, ==, external);
  g_autofree char *revision = NULL;
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", &revision, NULL);
  g_assert_nonnull (owned); g_assert_cmpstr (owned->remote_id, ==, "past-only-room");
  if (mode == 0)
    {
      g_assert_cmpint (retried->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_true (retried->split_source_committed);
      g_assert_nonnull (revision); g_assert_nonnull (strstr (revision, "Renamed elsewhere"));
      assert_independent_rooms (f, retried);
    }
  else
    {
      g_assert_cmpint (retried->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (retried->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_false (retried->split_source_committed);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
    }
}
static void external_past_edit_finishes (Fixture *f, gconstpointer data) { external_past_edit_after_last_action (f, 0); }
static void external_past_room_removed (Fixture *f, gconstpointer data) { external_past_edit_after_last_action (f, 1); }
static void external_past_truncation_undone (Fixture *f, gconstpointer data) { external_past_edit_after_last_action (f, 2); }
static void external_past_record_added (Fixture *f, gconstpointer data) { external_past_edit_after_last_action (f, 3); }

/* Edits made elsewhere while a split runs (#11). The split's four actions:
 * future master, future override, past master truncation, removal of the old
 * override that moved to the future series. */
static ECalComponent *
stored_record (GHashTable *events, gboolean future, const char *rid)
{
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (g_str_has_prefix (key, "series@example.org|") != future && !g_strcmp0 (strchr (key, '|') + 1, rid))
      return value;
  g_assert_not_reached ();
}
static void
add_guest (ECalComponent *component)
{
  i_cal_component_take_property (e_cal_component_get_icalcomponent (component),
                                 i_cal_property_new_from_string ("ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:guest@example.org"));
}
/* The series invites a guest, so both of its halves list them. */
static void
invite_guest (Fixture *f)
{
  add_guest (g_hash_table_lookup (f->backend->events, "series@example.org|"));
  ECalComponent *moved = g_hash_table_lookup (f->backend->events, "series@example.org|20261123T120000Z");
  if (moved) add_guest (moved);
  add_guest (gcal_event_get_component (f->selected));
  g_clear_object (&f->edited);
  f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");
}
/* The guest's reply: the same attendee, now ACCEPTED. */
static void
guest_accepts (ECalComponent *component)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  gboolean found = FALSE;
  for (ICalProperty *p = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY); p;
       p = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY))
    {
      if (!g_strcmp0 (i_cal_property_get_attendee (p), "mailto:guest@example.org"))
        { i_cal_property_take_parameter (p, i_cal_parameter_new_partstat (I_CAL_PARTSTAT_ACCEPTED)); found = TRUE; }
      g_object_unref (p);
    }
  g_assert_true (found);
}
static void past_reply (GHashTable *events) { guest_accepts (stored_record (events, FALSE, "")); }
/* The split gives the future meetings their own title ("Future meetings"). */
static void
past_renamed (GHashTable *events)
{
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "")), "Renamed elsewhere");
}
static void
past_attendee_added (GHashTable *events)
{
  i_cal_component_take_property (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "")),
                                 i_cal_property_new_from_string ("ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:new@example.org"));
}
static void
past_reply_and_attendee (GHashTable *events)
{
  past_reply (events);
  past_attendee_added (events);
}
/* A fixed-time reminder fires once per stored record: the past keeps it (#8). */
static void
past_fixed_reminder (GHashTable *events)
{
  i_cal_component_take_component (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "")),
    i_cal_component_new_from_string ("BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Fixed elsewhere\r\n"
                                     "TRIGGER;VALUE=DATE-TIME:20261105T090000Z\r\nX-EVOLUTION-ALARM-UID:fixed-elsewhere\r\nEND:VALARM\r\n"));
}
static void
past_relative_reminder (GHashTable *events)
{
  i_cal_component_take_component (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "")),
    i_cal_component_new_from_string ("BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:Added elsewhere\r\n"
                                     "TRIGGER:-PT15M\r\nX-EVOLUTION-ALARM-UID:added-elsewhere\r\nEND:VALARM\r\n"));
}
static void
past_moved (GHashTable *events)
{
  ECalComponent *past = stored_record (events, FALSE, "");
  replace_property (past, "DTSTART:20261102T130000Z"); replace_property (past, "DTEND:20261102T131500Z");
}
static void
past_room_dropped (GHashTable *events)
{
  i_cal_component_set_description (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "")), "Preserve these notes");
}
static void moving_override_reply (GHashTable *events) { guest_accepts (stored_record (events, FALSE, "20261123T120000Z")); }
static void
moving_override_comment (GHashTable *events)
{
  /* A field the record did not have: not one the removal "rewrites". */
  i_cal_component_take_property (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "20261123T120000Z")),
                                 i_cal_property_new_from_string ("COMMENT:Added elsewhere"));
}
static void future_reply (GHashTable *events) { guest_accepts (stored_record (events, TRUE, "")); }
/* The guest accepts the series, then declines the future meetings alone. */
static void
both_halves_replied (GHashTable *events)
{
  guest_accepts (stored_record (events, FALSE, ""));
  ICalComponent *ical = e_cal_component_get_icalcomponent (stored_record (events, TRUE, ""));
  for (ICalProperty *p = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY); p;
       p = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY))
    {
      if (!g_strcmp0 (i_cal_property_get_attendee (p), "mailto:guest@example.org"))
        i_cal_property_take_parameter (p, i_cal_parameter_new_partstat (I_CAL_PARTSTAT_DECLINED));
      g_object_unref (p);
    }
}
static void
future_moved (GHashTable *events)
{
  ECalComponent *future = stored_record (events, TRUE, "");
  replace_property (future, "DTSTART:20261116T130000Z"); replace_property (future, "DTEND:20261116T131500Z");
}
static void
future_room_dropped (GHashTable *events)
{
  i_cal_component_set_description (e_cal_component_get_icalcomponent (stored_record (events, TRUE, "")), "Preserve these notes");
  guest_accepts (stored_record (events, TRUE, ""));
}
static void
future_drop_conference (ECalComponent *component)
{
  /* libical-glib has no CONFERENCE kind: take the properties off by name. */
  ICalComponent *ical = e_cal_component_get_icalcomponent (component);
  GSList *found = NULL;
  for (ICalProperty *p = i_cal_component_get_first_property (ical, I_CAL_ANY_PROPERTY); p;
       p = i_cal_component_get_next_property (ical, I_CAL_ANY_PROPERTY))
    if (!g_strcmp0 (i_cal_property_get_property_name (p), "CONFERENCE")) found = g_slist_prepend (found, p);
    else g_object_unref (p);
  g_assert_nonnull (found);
  for (GSList *l = found; l; l = l->next) i_cal_component_remove_property (ical, l->data);
  g_slist_free_full (found, g_object_unref);
}
/* The room's link taken out of the future master's notes; its CONFERENCE stays. */
static void
future_link_dropped (GHashTable *events)
{
  i_cal_component_set_description (e_cal_component_get_icalcomponent (stored_record (events, TRUE, "")), "Preserve these notes");
}
static void
future_room_gone (GHashTable *events)
{
  future_link_dropped (events);
  future_drop_conference (stored_record (events, TRUE, ""));
}
/* As servers that do not keep CONFERENCE do: the link in the notes stays. */
static void future_conference_dropped (GHashTable *events) { future_drop_conference (stored_record (events, TRUE, "")); }
/* @writes when safe (a past edit made before the truncation is carried into
 * the written future master), and where @needle must then be found. */
typedef struct
{
  guint after_write; void (*edit) (GHashTable *); gboolean safe;
  guint writes; const char *needle; gboolean in_past, in_future;
} OutsideEdit;
#define ACCEPTED "PARTSTAT=ACCEPTED:mailto:guest@example.org"
static const OutsideEdit outside_edits[] = {
  /* (a) partway through the split */
  { 1, past_reply, TRUE, 5, ACCEPTED, TRUE, TRUE },   /* the past master, before its truncation */
  { 3, past_reply, TRUE, 4, ACCEPTED, TRUE, FALSE },  /* after it: the past meetings alone */
  { 1, future_reply, TRUE, 4, ACCEPTED, FALSE, TRUE },
  { 1, past_moved, FALSE },            /* what the split relies on */
  { 1, past_room_dropped, FALSE },     /* the past room's link */
  { 1, moving_override_reply, FALSE }, /* a record the split removes */
  { 1, moving_override_comment, FALSE },
  { 3, moving_override_reply, FALSE }, /* ... right before its removal */
  { 3, moving_override_comment, FALSE }, /* a field it lacked: the removal rule alone */
  { 1, past_renamed, FALSE },          /* a field the split sets for the future */
  { 3, past_renamed, TRUE, 4, "Renamed elsewhere", TRUE, FALSE },
  { 1, past_attendee_added, TRUE, 5, "mailto:new@example.org", TRUE, TRUE },
  { 1, past_relative_reminder, TRUE, 5, "DESCRIPTION:Added elsewhere", TRUE, TRUE },
  { 1, past_fixed_reminder, TRUE, 4, "DESCRIPTION:Fixed elsewhere", TRUE, FALSE },
  { 1, both_halves_replied, FALSE },   /* carrying would overwrite the future's own reply */
  { 1, future_link_dropped, FALSE },   /* the future room's link */
  /* (b) after the last action, before the final read */
  { 4, future_reply, TRUE, 4, ACCEPTED, FALSE, TRUE },
  { 4, future_moved, FALSE },
  { 4, future_room_dropped, FALSE },
  { 4, future_link_dropped, FALSE },
  { 4, future_room_gone, FALSE },
  { 4, future_conference_dropped, TRUE, 4, "Join Zoom meeting\nhttps://zoom.us/j/123", FALSE, TRUE },
};
static void
assert_split_records (Fixture *f, GcalConferenceOperation *op)
{
  /* Past: the master alone, truncated before the selected meeting. Future:
   * its master and the moved override. No meeting repeats or goes missing. */
  g_autofree char *future_master = g_strdup_printf ("%s|", op->saved_event_uid);
  g_autofree char *future_override = g_strdup_printf ("%s|20261123T120000Z", op->saved_event_uid);
  g_assert_cmpuint (g_hash_table_size (f->backend->events), ==, 3);
  g_assert_true (g_hash_table_contains (f->backend->events, future_master));
  g_assert_true (g_hash_table_contains (f->backend->events, future_override));
  g_autofree char *past = series_backend_meetings (e_cal_component_get_icalcomponent (g_hash_table_lookup (f->backend->events, "series@example.org|")));
  g_autofree char *future = series_backend_meetings (e_cal_component_get_icalcomponent (g_hash_table_lookup (f->backend->events, future_master)));
  g_assert_cmpstr (past, ==, "20261102T120000Z 20261109T120000Z");
  g_assert_cmpstr (future, ==, "20261116T120000Z 20261123T120000Z");
}
static gchar *
unfolded (ECalComponent *component)
{
  /* Long lines fold at 75 octets; the needles are content, not layout. */
  g_autofree gchar *text = e_cal_component_get_as_string (component);
  g_autoptr (GString) out = g_string_new (text);
  g_string_replace (out, "\r\n ", "", 0);
  g_string_replace (out, "\\n", "\n", 0);
  return g_string_free (g_steal_pointer (&out), FALSE);
}
static void
assert_series_carry (Fixture *f, GcalConferenceOperation *op, const char *needle, gboolean in_past, gboolean in_future)
{
  g_autofree char *future_key = g_strdup_printf ("%s|", op->saved_event_uid);
  g_autofree char *past = unfolded (g_hash_table_lookup (f->backend->events, "series@example.org|"));
  g_autofree char *future = unfolded (g_hash_table_lookup (f->backend->events, future_key));
  g_assert_true ((strstr (past, needle) != NULL) == in_past);
  g_assert_true ((strstr (future, needle) != NULL) == in_future);
}
static void
outside_edit_during_split (Fixture *f, gconstpointer data)
{
  const OutsideEdit *edit = &outside_edits[GPOINTER_TO_UINT (data) - 1];
  invite_guest (f);
  f->backend->edit_after_write = edit->after_write; f->backend->outside_edit = edit->edit;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  if (!edit->safe)
    {
      /* Unchanged: pending, nothing written after the edit, no room deleted. */
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_false (op->split_source_committed);
      g_assert_cmpuint (f->backend->writes, ==, edit->after_write);
      return;
    }
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (op->split_source_committed);
  g_assert_cmpuint (f->backend->writes, ==, edit->writes);
  assert_independent_rooms (f, op);
  assert_split_records (f, op);
  /* The outside edit survives where it belongs: the split wrote only what it
   * changes, and an edit made while the past master still held the future
   * meetings reaches the future master too. */
  assert_series_carry (f, op, edit->needle, edit->in_past, edit->in_future);
  if (edit->in_past)
    {
      g_autofree char *revision = NULL;
      g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", &revision, NULL);
      g_assert_nonnull (revision); g_assert_nonnull (strstr (revision, edit->needle));
    }
}
static void
outside_edit_then_lost_write (Fixture *f, gconstpointer data)
{
  /* A reply lands before the past truncation, whose write is then sent with
   * the reply kept but its receipt is lost. A restart must recognize the
   * write by what it changes: confirm it when applied, send it again when
   * not, and never take the reply for an unknown outcome. */
  gboolean applied = GPOINTER_TO_UINT (data) == 2;
  invite_guest (f);
  /* Write 3 carries the reply into the future master, write 4 truncates. */
  f->backend->edit_after_write = 2; f->backend->outside_edit = past_reply_and_attendee;
  f->backend->fail_at = 4; f->backend->apply_lost = applied;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_cmpuint (op->split_action_index, ==, 2);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, applied ? 5 : 6);
  assert_independent_rooms (f, recovered);
  assert_split_records (f, recovered);
  assert_series_carry (f, recovered, ACCEPTED, TRUE, TRUE);
  assert_series_carry (f, recovered, "mailto:new@example.org", TRUE, TRUE);
}
static void
outside_edit_then_lost_carry (Fixture *f, gconstpointer data)
{
  /* The write carrying a reply into the future master loses its receipt. It
   * is no journaled action: a restart reads again, carries what is still
   * missing, and the split finishes with the reply in both series. */
  gboolean applied = GPOINTER_TO_UINT (data) == 2;
  invite_guest (f);
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_reply;
  f->backend->fail_at = 2; f->backend->apply_lost = applied;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (op->split_action_index, ==, 1);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, applied ? 5 : 6);
  assert_independent_rooms (f, recovered);
  assert_split_records (f, recovered);
  assert_series_carry (f, recovered, ACCEPTED, TRUE, TRUE);
}
/* After write 1 the guest replies; write 2 carries the reply into the future
 * master, and Calendar crashes right after it is applied. */
static void
reply_then_crash_after_carry (GHashTable *events)
{
  if (crash_backend->writes == 1)
    {
      past_reply (events);
      crash_backend->edit_after_write = 2;
      return;
    }
  copy_database (crash_live_db, crash_db);
  crash_events = copy_events (events);
  crash_writes = crash_backend->writes;
}
static void
crash_after_carry (Fixture *f, gconstpointer data)
{
  /* The journal at that moment says the next action (the future override's
   * CREATE) was not sent, which is true: a restart reads, sees the reply
   * already carried, and goes on. */
  invite_guest (f);
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  f->backend->edit_after_write = 1; f->backend->outside_edit = reply_then_crash_after_carry;
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_nonnull (crash_events); g_assert_cmpuint (crash_writes, ==, 2);
  f->backend->outside_edit = NULL;
  restore_crash_state (f);
  g_autoptr (GcalConferenceOperation) recovered = reopen_and_retry (f, finished->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 5);
  assert_split_records (f, recovered);
  assert_series_carry (f, recovered, ACCEPTED, TRUE, TRUE);
}
/* Edits in two steps: the first after write 1, the second at write @second
 * (after it for C3, right before it, past the split's read, for C4). */
static SeriesBackend *chain_backend;
static guint chain_step, chain_second;
static void (*chain_then) (GHashTable *);
static void
attendee_then (GHashTable *events)
{
  if (chain_step++ == 0)
    {
      past_attendee_added (events);
      if (chain_second & 0x100) chain_backend->edit_before_write = chain_second & 0xff;
      else chain_backend->edit_after_write = chain_second;
      return;
    }
  if (chain_step == 2) chain_then (events); /* Once: write numbers shift after a refusal. */
}
static void
past_attendee_removed (GHashTable *events)
{
  ICalComponent *ical = e_cal_component_get_icalcomponent (stored_record (events, FALSE, ""));
  for (ICalProperty *p = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY); p; )
    {
      ICalProperty *next = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY);
      if (!g_strcmp0 (i_cal_property_get_attendee (p), "mailto:new@example.org")) i_cal_component_remove_property (ical, p);
      g_object_unref (p);
      p = next;
    }
}
static GcalConferenceOperation *
run_chained_edit (Fixture *f, guint second, void (*then) (GHashTable *))
{
  invite_guest (f);
  chain_backend = f->backend; chain_step = 0; chain_second = second; chain_then = then;
  f->backend->edit_after_write = 1; f->backend->outside_edit = attendee_then;
  return run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
}
static void
carried_edit_undone_elsewhere (Fixture *f, gconstpointer data)
{
  /* C3: an attendee added to the series is carried into the future master
   * (write 2), then removed elsewhere before the truncation. The journal
   * knows the future master's attendees are the carry's: they follow the
   * source again, and neither series keeps the attendee. */
  g_autoptr (GcalConferenceOperation) op = run_chained_edit (f, 3, past_attendee_removed);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 6);
  assert_split_records (f, op);
  assert_series_carry (f, op, "mailto:new@example.org", FALSE, FALSE);
  g_assert_nonnull (op->split_carried);
}
static void
future_reply_before_carry (Fixture *f, gconstpointer data)
{
  /* C4: the guest accepts on the future series after the split read it and
   * before its carry lands. The calendar refuses the carry, the next read
   * sees the reply, and carrying would overwrite it: pending, reply kept. */
  g_autoptr (GcalConferenceOperation) op = run_chained_edit (f, 0x100 | 2, future_reply);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->refused, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  assert_series_carry (f, op, ACCEPTED, FALSE, TRUE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
past_reply_before_rebased_truncation (Fixture *f, gconstpointer data)
{
  /* An attendee lands after write 2; write 3 carries it, write 4 is the
   * truncation rebased onto it. The guest accepts on the past master right
   * before write 4: refused, read again, the reply carried too, then the
   * truncation sent with both. Nothing is overwritten. */
  g_autoptr (GcalConferenceOperation) op = NULL;
  invite_guest (f);
  chain_backend = f->backend; chain_step = 0; chain_second = 0x100 | 4; chain_then = past_reply;
  f->backend->edit_after_write = 2; f->backend->outside_edit = attendee_then;
  op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->refused, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 6);
  assert_split_records (f, op);
  assert_series_carry (f, op, ACCEPTED, TRUE, TRUE);
  assert_series_carry (f, op, "mailto:new@example.org", TRUE, TRUE);
}
static void
unguarded_calendar_keeps_edit_pending (Fixture *f, gconstpointer data)
{
  /* A calendar that cannot refuse a write over a newer change (offline, or
   * with no server revision): the carry is never sent, the split waits. */
  invite_guest (f);
  f->backend->guard_unsupported = TRUE;
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (f->backend->guarded, ==, 1);
  assert_series_carry (f, op, ACCEPTED, TRUE, FALSE);
}
static void
carry_on_local_calendar (Fixture *f, gconstpointer data)
{
  /* U1: a calendar on this computer needs no guard (no server copy can change
   * behind the read): the reply is carried and the split finishes. */
  invite_guest (f);
  f->backend->guard_local = TRUE;
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 5);
  assert_split_records (f, op);
  assert_series_carry (f, op, ACCEPTED, TRUE, TRUE);
}
static void
created_with_edit_unguarded (Fixture *f, gconstpointer data)
{
  /* U3: Q1 with a calendar that guards nothing (local) or cannot guard
   * (another server). The future master's CREATE makes a new UID and is never
   * guarded; the truncation rebased onto the edit is the one guarded write:
   * sent on a local calendar, refused as unguardable elsewhere. */
  gboolean local = GPOINTER_TO_UINT (data) == 1;
  invite_guest (f);
  f->backend->guard_local = local; f->backend->guard_unsupported = !local;
  f->backend->edit_after_lookup = 2; f->backend->outside_edit = past_reply_and_attendee;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (f->backend->guarded, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  if (!local)
    {
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_cmpuint (f->backend->writes, ==, 2);
      /* N6: the refused rebased truncation leaves the user's choice. */
      g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==,
                        GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH) | GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO));
      return;
    }
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_split_records (f, op);
  assert_series_carry (f, op, "mailto:new@example.org", TRUE, TRUE);
}
/* --- The user's choice for a split an edit made elsewhere stopped (#11) --- */
#define CHOICE(c) GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_##c)
static gboolean
resolve_split (Fixture *f, const char *uuid, GcalConferenceSplitChoice choice, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_resolve_split_async (f->manager, uuid, choice, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_conference_manager_resolve_split_finish (f->manager, result, error);
}
/* A split the past master moved elsewhere (after @after_write) stopped: an
 * edit the split cannot keep. */
static GcalConferenceOperation *
stopped_split (Fixture *f, guint after_write, void (*edit) (GHashTable *))
{
  invite_guest (f);
  f->backend->edit_after_write = after_write; f->backend->outside_edit = edit;
  GcalConferenceOperation *op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->writes, ==, after_write);
  return op;
}
/* A split of the Meet series stopped the same way, the edit made once Google
 * changed the future override, which the calendar never writes itself: the
 * split writes nothing to the calendar alone (#76). */
static GcalConferenceOperation *
stopped_fused_split (Fixture *f, void (*edit) (GHashTable *))
{
  invite_guest (f);
  fused_edit = edit;
  GcalConferenceOperation *op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  fused_edit = NULL;
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (fused_amends, ==, 1);
  return op;
}
/* Each record as the split's setup stored it, before anything was written. */
static GHashTable *
original_records (Fixture *f)
{
  GHashTable *copy = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, &key, &value)) g_hash_table_insert (copy, g_strdup (key), e_cal_component_get_as_string (value));
  return copy;
}
static gint
sequence_of (ECalComponent *component)
{
  return component ? MAX (e_cal_component_get_sequence (component), 0) : 0;
}
static void
assert_restored (Fixture *f, GHashTable *original, GHashTable *before_undo, GcalConferenceOperation *op)
{
  /* Exactly the original records, with their original content, each written
   * as newer than what attendees hold: a SEQUENCE above both the original's
   * and the one the calendar held before the undo, and a fresh DTSTAMP. */
  g_assert_cmpuint (g_hash_table_size (f->backend->events), ==, g_hash_table_size (original));
  GHashTableIter iter; gpointer key, value;
  g_hash_table_iter_init (&iter, original);
  while (g_hash_table_iter_next (&iter, &key, &value))
    {
      ECalComponent *now = g_hash_table_lookup (f->backend->events, key);
      g_assert_nonnull (now);
      g_autoptr (ECalComponent) a = e_cal_component_new_from_string (value);
      g_autoptr (ECalComponent) b = e_cal_component_clone (now);
      const char *held_text = g_hash_table_lookup (before_undo, key);
      if (!held_text) held_text = g_hash_table_lookup (before_undo, "series@example.org|");
      g_autoptr (ECalComponent) held = held_text ? e_cal_component_new_from_string (held_text) : NULL;
      g_autofree char *held_stamp = held_text ? g_strdup (strstr (held_text, "DTSTAMP:")) : NULL;
      if (held_stamp) *strchr (held_stamp, '\r') = '\0';
      g_autofree char *now_text = e_cal_component_get_as_string (now);
      if (g_strcmp0 (held_text, now_text))
        {
          /* Rewritten by the undo. */
          g_assert_cmpint (sequence_of (b), >, MAX (sequence_of (a), sequence_of (held)));
          g_assert_null (strstr (now_text, held_stamp));
        }
      /* As the split's journal keeps texts: normalized, revision aside. */
      e_cal_component_set_sequence (a, 0); e_cal_component_set_sequence (b, 0);
      ICalTime *stamp = i_cal_time_new_from_string ("20261101T000000Z");
      e_cal_component_set_dtstamp (a, stamp); e_cal_component_set_dtstamp (b, stamp);
      g_object_unref (stamp);
      /* Attendees are kept as they are, not restored (user decisions on #11):
       * compared apart. */
      e_cal_util_component_remove_property_by_kind (e_cal_component_get_icalcomponent (a), I_CAL_ATTENDEE_PROPERTY, TRUE);
      e_cal_util_component_remove_property_by_kind (e_cal_component_get_icalcomponent (b), I_CAL_ATTENDEE_PROPERTY, TRUE);
      icalcomponent_normalize (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (a))));
      icalcomponent_normalize (i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (b))));
      g_autofree char *left = unfolded (a), *right = unfolded (b);
      g_assert_cmpstr (left, ==, right);
    }
  g_autofree char *future_key = g_strdup_printf ("%s|", op->saved_event_uid);
  g_assert_false (g_hash_table_contains (f->backend->events, future_key));
  /* The new Zoom room is still recorded as owned, for an explicit cleanup:
   * as a series the Meetings page lists, as the Undo dialog says (#18, D3). */
  g_autofree char *future_revision = NULL;
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", &future_revision, NULL);
  g_assert_nonnull (future);
  g_assert_cmpstr (future->provider_id, ==, "zoom");
  g_assert_false (future->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
  g_autoptr (ECalComponent) future_series = future_revision ? e_cal_component_new_from_string (future_revision) : NULL;
  g_assert_nonnull (future_series);
  g_assert_true (!!e_cal_component_has_recurrences (future_series) == !!(future->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
choice_offered (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (FINISH) | CHOICE (UNDO));
  g_assert_false (op->split_choice_lapsed);
  /* Retry is not a choice: the edit still stops it, nothing is written. */
  g_autoptr (GcalConferenceOperation) retried = retry_operation (f, op->uuid);
  g_assert_cmpint (retried->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (FINISH) | CHOICE (UNDO));
}
static void
choice_leave_pending (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_autoptr (GError) error = NULL;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_LEAVE_PENDING, &error)); g_assert_no_error (error);
  g_autoptr (GcalConferenceOperation) stored = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (stored->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (stored->split_choice, ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (FINISH) | CHOICE (UNDO));
}
static void
choice_finish_past (Fixture *f, gconstpointer data)
{
  /* The past master was moved elsewhere after write 1. Finish anyway writes it
   * back to the plan (write 2), then the plan goes on (3, 4, 5). */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_autoptr (GError) error = NULL;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, &error)); g_assert_no_error (error);
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 5);
  assert_independent_rooms (f, finished);
  assert_split_records (f, finished);
}
static void
choice_finish_future (Fixture *f, gconstpointer data)
{
  /* After the last write the future master was moved elsewhere: finishing
   * writes it back to the plan. */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 4, future_moved);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (FINISH) | CHOICE (UNDO));
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 5);
  assert_independent_rooms (f, finished);
  assert_split_records (f, finished);
}
/* Right before undo removes the future series: every original meeting is
 * already back in the source series, so none is ever missing. */
static guint undo_checks;
static void
source_restored_before_future_removed (GHashTable *events)
{
  undo_checks++;
  g_autofree char *meetings = series_backend_meetings (e_cal_component_get_icalcomponent (stored_record (events, FALSE, "")));
  g_assert_cmpstr (meetings, ==, "20261102T120000Z 20261109T120000Z 20261116T120000Z 20261123T120000Z");
  g_assert_nonnull (g_hash_table_lookup (events, "series@example.org|20261123T120000Z"));
}
static void
choice_undo_mid (Fixture *f, gconstpointer data)
{
  /* Mode 1: stopped mid-split (after write 1). Mode 2: after the last write,
   * so the old override was removed and must come back. Undo restores every
   * original record (moved meeting and all), then removes the future series.
   * Mode 3: mid-split on a CalDAV calendar, whose miss after removing the
   * future series may be a failed read (#29 R8, as #32/#33): undo's own
   * confirmed removal is the proof instead, so it ends as on a local
   * calendar (#45). */
  gboolean after_last = GPOINTER_TO_UINT (data) == 2;
  gboolean server = GPOINTER_TO_UINT (data) == 3;
  if (server)
    e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  f->backend->edit_after_write = after_last ? 4 : 1; f->backend->outside_edit = after_last ? future_moved : past_moved;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_true (gcal_conference_manager_get_split_choices (f->manager, op->uuid) & CHOICE (UNDO));
  g_autoptr (GError) error = NULL;
  g_autoptr (GHashTable) before_undo = original_records (f);
  undo_checks = 0;
  f->backend->edit_before_write = after_last ? 7 : 3; f->backend->outside_edit = source_restored_before_future_removed;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, &error)); g_assert_no_error (error);
  g_assert_cmpuint (undo_checks, ==, 1);
  g_autoptr (GcalConferenceOperation) undone = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (undone->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  /* Undo's confirmed removal is journaled on any calendar; only a server
   * calendar needs it as proof (#45). */
  g_assert_true (undone->split_future_removed);
  g_assert_cmpuint (undone->outcome_offers, ==, 0);
  g_assert_cmpuint (undone->split_choice, ==, GCAL_CONFERENCE_SPLIT_UNDO);
  /* Mid: master back (2), future removed (3). After last: master back (5), the
   * old override recreated (6), future removed (7). */
  g_assert_cmpuint (f->backend->writes, ==, after_last ? 7 : 3);
  assert_restored (f, original, before_undo, op);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}
/* #45: a split being undone on a CalDAV calendar, whose miss of the future
 * series is no proof it is gone (#29 R8). */
static void
go_offline (GHashTable *events)
{
  plain_online = FALSE;
}
static gboolean
retry_quietly (Fixture *f, const char *uuid)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_retry_async (f->manager, uuid, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_conference_manager_retry_finish (f->manager, result, NULL);
}
static gboolean
resolve_outcome (Fixture *f, const char *uuid, GcalConferenceOutcomeChoice choice, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_resolve_outcome_async (f->manager, uuid, choice, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  return gcal_conference_manager_resolve_outcome_finish (f->manager, result, error);
}
#define OUTCOME(c) GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_##c)
static void
undo_server_unproven (Fixture *f, gconstpointer data)
{
  /* LOST: the receipt of undo's removal of the future series (write 3) is
   * lost. Retry misses the series: only the user can say it is gone, so the
   * entry offers exactly that answer, and the stop is no dead end. Offline,
   * nothing is offered (REMOTE_FAILURE). APPLIED ends the undo, writing
   * nothing more.
   * LAPSES: the same, but the series is back before the answer is carried
   * out: the answer lapses and undo removes the series itself.
   * OFFLINE: the removal was confirmed, but the calendar went offline before
   * the read: Retry once online ends it. */
  guint mode = GPOINTER_TO_UINT (data);
  gboolean lost = mode != 3;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_autoptr (GHashTable) before_undo = original_records (f);
  g_autofree char *future_key = g_strdup_printf ("%s|", op->saved_event_uid);
  g_autoptr (ECalComponent) future = e_cal_component_clone (g_hash_table_lookup (f->backend->events, future_key));
  if (lost) { f->backend->fail_at = 3; f->backend->apply_lost = TRUE; }
  else { f->backend->edit_after_write = 3; f->backend->outside_edit = go_offline; }
  g_autoptr (GError) error = NULL;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, &error)); g_assert_no_error (error);
  f->backend->outside_edit = NULL;
  g_assert_cmpuint (f->backend->writes, ==, 3);
  g_assert_null (g_hash_table_lookup (f->backend->events, future_key));
  g_autoptr (GcalConferenceOperation) stopped = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (stopped->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_true (stopped->split_future_removed == !lost);
  g_assert_cmpint (stopped->reason, ==, lost ? GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME : GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, op->uuid), ==, 0);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  if (!lost)
    {
      plain_online = TRUE;
      g_autoptr (GcalConferenceOperation) finished = retry_operation (f, op->uuid);
      g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (f->backend->writes, ==, 3);
      assert_restored (f, original, before_undo, op);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
      return;
    }
  /* Offline, a miss tells nothing: no answer, Retry once back online. */
  plain_online = FALSE;
  retry_quietly (f, op->uuid);
  g_autoptr (GcalConferenceOperation) offline = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (offline->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (offline->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, op->uuid), ==, 0);
  plain_online = TRUE;
  retry_quietly (f, op->uuid);
  g_autoptr (GcalConferenceOperation) asking = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (asking->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (asking->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (asking->outcome_offers, ==, OUTCOME (APPLIED));
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, op->uuid), ==, OUTCOME (APPLIED));
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  g_assert_cmpuint (f->backend->writes, ==, 3);
  /* "They still exist" is never an answer here. */
  g_assert_false (resolve_outcome (f, op->uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_clear_error (&error);
  if (mode == 2) series_backend_put (f->backend, future);
  g_assert_true (resolve_outcome (f, op->uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, &error)); g_assert_no_error (error);
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (finished->split_choice, ==, GCAL_CONFERENCE_SPLIT_UNDO);
  /* Lapsed: the series found again was removed (write 4), confirmed. */
  g_assert_cmpuint (f->backend->writes, ==, mode == 2 ? 4 : 3);
  g_assert_cmpuint (finished->outcome_choice, ==, mode == 2 ? GCAL_CONFERENCE_OUTCOME_UNDECIDED : GCAL_CONFERENCE_OUTCOME_APPLIED);
  g_assert_true (finished->split_future_removed == (mode == 2));
  assert_restored (f, original, before_undo, op);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  /* Its room stays recorded as owned, for an explicit cleanup. */
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
/* #45: the journal keeps undo's confirmed removal, and holds the new state
 * only where it can arise. */
static void
undo_future_removed_journal (Fixture *f, gconstpointer data)
{
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, NULL));
  g_autoptr (GcalConferenceOperation) undone = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (undone->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (undone->split_future_removed);
  g_autoptr (GVariant) kept = g_variant_ref_sink (gcal_conference_operation_serialize (undone));
  g_autoptr (GcalConferenceOperation) loaded = gcal_conference_operation_deserialize (kept, NULL);
  g_assert_nonnull (loaded);
  g_assert_true (loaded->split_future_removed);
  /* Written only when set. */
  undone->split_future_removed = FALSE;
  g_autoptr (GVariant) plain = g_variant_ref_sink (gcal_conference_operation_serialize (undone));
  g_autoptr (GVariant) absent = g_variant_lookup_value (plain, "split_future_removed", NULL);
  g_assert_null (absent);
  /* Refused, waiting for the user: the flag while finishing; an answer in a
   * split other than undo's "it is gone". A lapsed undo keeps the flag. */
  for (guint i = 0; i < 5; i++)
    {
      g_autoptr (GcalConferenceOperation) bad = gcal_conference_operation_deserialize (kept, NULL);
      bad->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
      bad->has_resume_state = TRUE; bad->resume_state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
      switch (i)
        {
        case 0: bad->split_choice = 0; bad->split_choice_lapsed = TRUE; break;
        case 1: bad->split_choice = GCAL_CONFERENCE_SPLIT_FINISH; break;
        case 2: bad->outcome_offers = GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH; break;
        case 3: bad->outcome_offers = OUTCOME (NOT_APPLIED); break;
        case 4: bad->outcome_offers = OUTCOME (APPLIED); bad->split_choice = 0; break;
        }
      g_autoptr (GVariant) text = g_variant_ref_sink (gcal_conference_operation_serialize (bad));
      g_autoptr (GError) error = NULL;
      g_autoptr (GcalConferenceOperation) refused = gcal_conference_operation_deserialize (text, &error);
      if (i == 0) { g_assert_no_error (error); g_assert_nonnull (refused); g_assert_true (refused->split_future_removed); continue; }
      g_assert_null (refused);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
    }
  /* Undo's answer itself is valid. */
  g_autoptr (GcalConferenceOperation) answered = gcal_conference_operation_deserialize (kept, NULL);
  answered->outcome_offers = OUTCOME (APPLIED); answered->outcome_choice = GCAL_CONFERENCE_OUTCOME_APPLIED;
  g_autoptr (GVariant) answer = g_variant_ref_sink (gcal_conference_operation_serialize (answered));
  g_autoptr (GcalConferenceOperation) reloaded = gcal_conference_operation_deserialize (answer, NULL);
  g_assert_nonnull (reloaded);
  g_assert_cmpuint (reloaded->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
}
/* #58: a lapsed Undo can retain a confirmed removal receipt. A stale
 * FINISH bit in its journal never becomes a choice after a restart. */
static void
undo_lapsed_receipt_offers_only_undo (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  op->split_choice = 0;
  op->split_choice_lapsed = TRUE;
  op->split_future_removed = TRUE;
  op->split_choice_offers = CHOICE (FINISH) | CHOICE (UNDO);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autofree char *uuid = g_strdup (op->uuid);
  g_clear_object (&f->manager);
  g_clear_object (&f->store);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, uuid), ==, CHOICE (UNDO));
  g_autoptr (GcalConferenceOperation) loaded = gcal_conference_store_load_operation (f->store, uuid, NULL);
  g_assert_true (loaded->split_choice_lapsed);
  g_assert_true (loaded->split_future_removed);
}
/* #58: a failed future read is not a miss, even after Undo's REMOVE receipt. */
static void
undo_failed_read_after_receipt_keeps_journal (Fixture *f, gconstpointer unused)
{
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  guint deletes = gcal_test_conference_provider_get_deletes (f->provider);
  f->backend->fail_lookups_from = 3;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, NULL));
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpuint (f->backend->writes, ==, 3);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_true (waiting->split_future_removed);
  g_assert_false (waiting->split_source_committed);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, deletes);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
  g_autoptr (GcalConferenceResource) past_room = gcal_conference_store_lookup_owned (f->store, "source", op->event_uid, "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future_room = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (past_room);
  g_assert_nonnull (future_room);
  g_assert_cmpstr (future_room->remote_id, ==, waiting->resource->remote_id);
  f->backend->fail_lookups_from = 0;
  g_autoptr (GcalConferenceOperation) finished = retry_operation (f, op->uuid);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 3);
  g_autoptr (GcalConferenceResource) retained = gcal_conference_store_lookup_owned (f->store, "source", op->saved_event_uid, "", NULL, NULL);
  g_assert_nonnull (retained);
  g_assert_cmpstr (retained->remote_id, ==, future_room->remote_id);
}
static void
choice_crash_resumes (Fixture *f, gconstpointer data)
{
  /* The choice is journaled, then Calendar crashes before writing anything:
   * a restart carries the choice out. */
  gboolean undo = GPOINTER_TO_UINT (data) == 2;
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_moved;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_autoptr (GHashTable) before_undo = original_records (f);
  crash_on_choice = TRUE; crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_assert_nonnull (crash_events); g_assert_cmpuint (crash_writes, ==, 1);
  restore_crash_state (f);
  g_autoptr (GcalConferenceOperation) recovered = reopen_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (recovered->split_choice, ==, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH);
  g_assert_cmpuint (f->backend->writes, ==, undo ? 3 : 5);
  if (undo) assert_restored (f, original, before_undo, recovered);
  else assert_split_records (f, recovered);
}
/* A guest's reply detaches one past meeting into a new record. */
static void
past_record_added (GHashTable *events)
{
  g_autoptr (ECalComponent) reply = e_cal_component_clone (stored_record (events, FALSE, ""));
  ICalComponent *detached = e_cal_component_get_icalcomponent (reply);
  ICalProperty *rule = i_cal_component_get_first_property (detached, I_CAL_RRULE_PROPERTY);
  i_cal_component_remove_property (detached, rule); g_object_unref (rule);
  replace_property (reply, "RECURRENCE-ID:20261109T120000Z");
  replace_property (reply, "DTSTART:20261109T120000Z"); replace_property (reply, "DTEND:20261109T121500Z");
  g_hash_table_insert (events, series_backend_key_for (reply), g_object_ref (reply));
}
static void
choice_record_added (Fixture *f, gconstpointer data)
{
  /* Finishing would have to delete someone's record: only undo is offered. */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_record_added);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (UNDO));
  g_autoptr (GError) error = NULL;
  g_assert_false (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}
static void past_moved_and_reply (GHashTable *events);
static void
undo_keeps_replies (Fixture *f, gconstpointer data)
{
  /* SR: the guest accepts after the split began, the series is moved
   * elsewhere, then undo: the meeting comes back as it was (times, series,
   * room), the guest still accepted. Mode 2: after the last write the guest
   * accepted the future series; the meeting the split removed comes back
   * with that reply. */
  gboolean after_last = GPOINTER_TO_UINT (data) == 2;
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  f->backend->edit_after_write = after_last ? 4 : 1; f->backend->outside_edit = after_last ? future_moved : past_moved_and_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_autofree char *future_override = g_strdup_printf ("%s|20261123T120000Z", op->saved_event_uid);
  if (after_last) guest_accepts (g_hash_table_lookup (f->backend->events, future_override));
  g_autoptr (GHashTable) before_undo = original_records (f);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, NULL));
  assert_restored (f, original, before_undo, op);
  g_autofree char *master = unfolded (g_hash_table_lookup (f->backend->events, after_last ? "series@example.org|20261123T120000Z" : "series@example.org|"));
  g_assert_nonnull (strstr (master, ACCEPTED));
}
/* KR1: elsewhere the guest is removed from the series and new@ added. */
static void
past_moved_and_attendees_changed (GHashTable *events)
{
  past_moved (events);
  ICalComponent *ical = e_cal_component_get_icalcomponent (stored_record (events, FALSE, ""));
  for (ICalProperty *p = i_cal_component_get_first_property (ical, I_CAL_ATTENDEE_PROPERTY); p; )
    {
      ICalProperty *next = i_cal_component_get_next_property (ical, I_CAL_ATTENDEE_PROPERTY);
      if (!g_strcmp0 (i_cal_property_get_attendee (p), "mailto:guest@example.org")) i_cal_component_remove_property (ical, p);
      g_object_unref (p);
      p = next;
    }
  past_attendee_added (events);
}
static void
undo_keeps_attendee_set (Fixture *f, gconstpointer data)
{
  /* KR1: undo restores the meeting, not who attends: the removed guest does
   * not come back (and is not re-invited), the added attendee stays. */
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_moved_and_attendees_changed;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_autoptr (GHashTable) before_undo = original_records (f);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, NULL));
  assert_restored (f, original, before_undo, op);
  g_autofree char *master = unfolded (g_hash_table_lookup (f->backend->events, "series@example.org|"));
  g_assert_null (strstr (master, "guest@example.org"));
  g_assert_nonnull (strstr (master, "mailto:new@example.org"));
}
/* KR4: the guest accepts the future series only (R2: in capitals). */
static void
past_moved_and_future_reply (GHashTable *events)
{
  past_moved (events);
  ICalComponent *ical = e_cal_component_get_icalcomponent (stored_record (events, TRUE, ""));
  e_cal_util_component_remove_property_by_kind (ical, I_CAL_ATTENDEE_PROPERTY, TRUE);
  i_cal_component_take_property (ical, i_cal_property_new_from_string ("ATTENDEE;PARTSTAT=ACCEPTED:MAILTO:GUEST@EXAMPLE.ORG"));
}
static void
undo_keeps_future_reply (Fixture *f, gconstpointer data)
{
  /* KR4: a reply made only to the future series survives undo: the restored
   * series takes it from the future record of the same meeting. */
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_moved_and_future_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_autoptr (GHashTable) before_undo = original_records (f);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, NULL));
  assert_restored (f, original, before_undo, op);
  g_autofree char *master = unfolded (g_hash_table_lookup (f->backend->events, "series@example.org|"));
  g_assert_nonnull (strstr (master, ACCEPTED));
}
static void
finish_keeps_reply (Fixture *f, gconstpointer data)
{
  /* SFR: the guest accepts the past master, an unsafe move lands; finishing
   * writes the plan but keeps the reply (rewrite and truncation alike). */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved_and_reply);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  assert_split_records (f, finished);
  assert_series_carry (f, finished, ACCEPTED, TRUE, FALSE);
}
static void
future_renamed (GHashTable *events)
{
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (stored_record (events, TRUE, "")), "Renamed elsewhere");
}
static void
choice_lapses_on_later_change (Fixture *f, gconstpointer data)
{
  /* A choice covers the series as the user saw it. Changed after it, the
   * choice lapses and they are asked again; the change stays.
   * LATE1: finishing, a write's receipt is lost and the future series is
   * renamed before Retry. LATE2: the same while undoing, the past series
   * renamed. LATE3: the future series renamed while finishing. */
  guint late = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  gboolean undo = late == 2;
  if (late != 3) { f->backend->fail_at = undo ? 2 : 3; f->backend->apply_lost = TRUE; }
  f->backend->edit_after_write = late == 1 ? 3 : 2; f->backend->outside_edit = undo ? past_renamed : future_renamed;
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  f->backend->outside_edit = NULL;
  g_autoptr (GcalConferenceOperation) waiting = late == 3 ? gcal_conference_store_load_operation (f->store, op->uuid, NULL)
                                                          : restart_and_retry (f, op->uuid);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (waiting->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (waiting->split_choice, ==, 0);
  g_assert_true (waiting->split_choice_lapsed);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), !=, 0);
  g_assert_cmpuint (f->backend->writes, ==, late == 1 ? 3 : 2);
  g_autofree char *future_key = g_strdup_printf ("%s|", op->saved_event_uid);
  g_autofree char *renamed = unfolded (g_hash_table_lookup (f->backend->events, undo ? "series@example.org|" : future_key));
  g_assert_nonnull (strstr (renamed, "Renamed elsewhere"));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  /* The next choice is journaled as a fresh one: the entry no longer says the
   * last one lapsed (#18, L-never-cleared). */
  guint offers = gcal_conference_manager_get_split_choices (f->manager, op->uuid);
  GcalConferenceSplitChoice next = offers & CHOICE (FINISH) ? GCAL_CONFERENCE_SPLIT_FINISH : GCAL_CONFERENCE_SPLIT_UNDO;
  resolve_split (f, op->uuid, next, NULL);
  g_autoptr (GcalConferenceOperation) chosen = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_nonnull (chosen);
  g_assert_false (chosen->split_choice_lapsed);
}
static void
choice_write_refused_over_late_edit (Fixture *f, gconstpointer data)
{
  /* WIN: the past series is renamed after a choice step read it and before its
   * write lands. The calendar refuses the write (CONFLICT_FAIL), the next
   * read sees the rename, and the choice lapses: nothing is overwritten. */
  gboolean undo = GPOINTER_TO_UINT (data) == 2;
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  f->backend->edit_before_write = 2; f->backend->outside_edit = past_renamed;
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  f->backend->outside_edit = NULL;
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (waiting->split_choice, ==, 0);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), !=, 0);
  g_assert_cmpuint (f->backend->refused, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_autofree char *past = unfolded (g_hash_table_lookup (f->backend->events, "series@example.org|"));
  g_assert_nonnull (strstr (past, "Renamed elsewhere"));
}
static void
choice_on_unguardable_calendar (Fixture *f, gconstpointer data)
{
  /* A calendar that cannot refuse a write over a newer change: the choice's
   * writes go unguarded, the overwrite the user consented to. */
  gboolean undo = GPOINTER_TO_UINT (data) == 2;
  f->backend->guard_unsupported = TRUE;
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) done_op = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (done_op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, undo ? 3 : 5);
  if (!undo) assert_split_records (f, done_op);
}
static void
choice_paused_offline (Fixture *f, gconstpointer data)
{
  /* Offline, a choice's write is not sent at all: EDS would queue it and
   * replay it, unguarded, over whatever changed meanwhile. The split pauses
   * with its choice journaled and nothing to choose; back online, Retry
   * carries it out. */
  gboolean undo = GPOINTER_TO_UINT (data) == 2;
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  f->backend->offline = TRUE;
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) paused = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (paused->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (paused->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (paused->split_choice, ==, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) done_op = retry_operation (f, op->uuid);
  g_assert_cmpint (done_op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, undo ? 3 : 5);
  if (!undo) assert_split_records (f, done_op);
}
static void
carry_paused_offline (Fixture *f, gconstpointer data)
{
  /* The same for a safe edit's carry: paused offline, nothing to choose,
   * carried once back online. */
  invite_guest (f);
  f->backend->offline_after_write = 1;
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  g_assert_cmpuint (f->backend->guarded, ==, 1);
  f->backend->offline = FALSE; f->backend->offline_after_write = 0;
  g_autoptr (GcalConferenceOperation) done_op = retry_operation (f, op->uuid);
  g_assert_cmpint (done_op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  assert_split_records (f, done_op);
  assert_series_carry (f, done_op, ACCEPTED, TRUE, TRUE);
}
/* #17: offline (or not connected), EDS keeps a write in its offline cache,
 * reports it written and replays it later with KEEP_SERVER, which drops it
 * over a newer change: a split could end done while the server holds the
 * past series whole beside the new one. So no planned write is sent then,
 * the first (the future master's CREATE) included: the split pauses before
 * write number @data (0 for the first), journaled with nothing to choose,
 * and Retry finishes it once the calendar is back. @data: 1 + k pauses
 * before write k of the four (the fixture's detached override included);
 * 10 + that also restarts while paused. */
static void
plan_paused_offline (Fixture *f, gconstpointer data)
{
  guint at = GPOINTER_TO_UINT (data) % 10 - 1;
  gboolean restart = GPOINTER_TO_UINT (data) >= 10;
  if (at) f->backend->offline_after_write = at;
  else f->backend->offline = TRUE;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, at);
  g_assert_cmpuint (f->backend->online_only, ==, at + 1);
  g_assert_cmpuint (f->backend->guarded, ==, 0);
  g_autoptr (GcalConferenceOperation) paused = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (paused->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (paused->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (paused->split_action_index, ==, at);
  g_assert_cmpuint (paused->split_choice, ==, 0);
  /* Still offline, Retry sends nothing and pauses again. */
  g_autoptr (GcalConferenceOperation) again = retry_operation (f, op->uuid);
  g_assert_cmpint (again->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (again->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (f->backend->writes, ==, at);
  f->backend->offline = FALSE; f->backend->offline_after_write = 0;
  g_autoptr (GcalConferenceOperation) done_op = restart ? restart_and_retry (f, op->uuid) : retry_operation (f, op->uuid);
  g_assert_cmpint (done_op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  g_assert_cmpuint (f->backend->online_only, ==, 6);
  assert_split_records (f, done_op);
}
/* #49: back from suspend, the server calendar reads disconnected at the
 * split's first write. @data 1: EDS connects it once asked to, during the
 * write's wait: the split completes at once, nothing to retry. 2: it never
 * connects: the split pauses as before, and Retry once connected finishes.
 * Both are non-zero: setup gives the series its detached override, so the
 * split is the four writes of plan_paused_offline. */
static void
plan_waits_for_reconnect (Fixture *f, gconstpointer data)
{
  gboolean connects = GPOINTER_TO_UINT (data) == 1;
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  f->backend->native_gate = TRUE;
  gcal_calendar_write_backend_set_reconnect_bounds (GCAL_CALENDAR_WRITE_BACKEND (f->backend), 3000, connects ? 2000 : 50);
  plain_status = E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
  connect_on_refresh = connects;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (refreshes, ==, 1);
  if (connects)
    {
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (f->backend->writes, ==, 4);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
      assert_split_records (f, op);
      return;
    }
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_autoptr (GcalConferenceOperation) paused = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (paused->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (paused->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (paused->split_action_index, ==, 0);
  plain_status = E_SOURCE_CONNECTION_STATUS_CONNECTED;
  g_autoptr (GcalConferenceOperation) done_op = retry_operation (f, op->uuid);
  g_assert_cmpint (done_op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_split_records (f, done_op);
}
static void
plan_on_local_calendar_offline (Fixture *f, gconstpointer data)
{
  /* A calendar on this computer has no server to reach: it is never offline. */
  f->backend->guard_local = TRUE; f->backend->offline = TRUE;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_split_records (f, op);
}
static void
unguardable_choice_paused_offline (Fixture *f, gconstpointer data)
{
  /* A calendar that cannot refuse a write sends the choice unguarded, but
   * never while offline: the choice waits, journaled, for Retry. */
  gboolean undo = GPOINTER_TO_UINT (data) == 2;
  f->backend->guard_unsupported = TRUE;
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  f->backend->offline = TRUE;
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) paused = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (paused->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (paused->reason, ==, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE);
  g_assert_cmpuint (paused->split_choice, ==, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_cmpuint (f->backend->writes, ==, 1);
  f->backend->offline = FALSE;
  g_autoptr (GcalConferenceOperation) done_op = retry_operation (f, op->uuid);
  g_assert_cmpint (done_op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, undo ? 3 : 5);
  if (!undo) assert_split_records (f, done_op);
}
static void
finish_carries_moving_reply (Fixture *f, gconstpointer data)
{
  /* SFM: the guest accepts the meeting that moves into the future series,
   * then finishing removes it from the source series: the reply goes with
   * it into its future record, created with it (mode 1) or rewritten before
   * the removal (mode 2). */
  guint after = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, after, moving_override_reply);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, after == 1 ? 4 : 5);
  assert_split_records (f, finished);
  g_autofree char *key = g_strdup_printf ("%s|20261123T120000Z", finished->saved_event_uid);
  g_autofree char *moved = unfolded (g_hash_table_lookup (f->backend->events, key));
  g_assert_nonnull (strstr (moved, ACCEPTED));
}
static void
choice_undo_removes_added_record (Fixture *f, gconstpointer data)
{
  /* Undo restores the series exactly as it was: the record added elsewhere
   * goes (write 2), then the future series (write 3). */
  invite_guest (f);
  g_autoptr (GHashTable) original = original_records (f);
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_record_added;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_autoptr (GHashTable) before_undo = original_records (f);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, NULL));
  g_assert_cmpuint (f->backend->writes, ==, 3);
  assert_restored (f, original, before_undo, op);
}
static void
choice_finish_lost_write (Fixture *f, gconstpointer data)
{
  /* Finishing, a planned write is applied but its receipt is lost: the future
   * override's CREATE (write 3) or the truncation (write 4). A restart tells
   * it by what exists and does not send it again. */
  gboolean update = GPOINTER_TO_UINT (data) == 2;
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  f->backend->fail_at = update ? 4 : 3; f->backend->apply_lost = TRUE;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) lost = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (lost->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 5);
  assert_split_records (f, recovered);
}
static void
choice_finish_lapses (Fixture *f, gconstpointer data)
{
  /* Finishing, a record is added elsewhere right before the first rewrite:
   * finishing would now delete it, so the choice lapses and the split waits
   * again, offering undo only. */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  f->backend->edit_before_write = 2; f->backend->outside_edit = past_record_added;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (waiting->split_choice, ==, 0);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (UNDO));
  /* The rewrite, decided before the record appeared, is refused, not sent. */
  g_assert_cmpuint (f->backend->refused, ==, 1);
  g_assert_cmpuint (f->backend->writes, ==, 1);
}
/* The organizer moved the past master elsewhere, raising its SEQUENCE to 3. */
static void
past_moved_by_organizer (GHashTable *events)
{
  past_moved (events);
  e_cal_component_set_sequence (stored_record (events, FALSE, ""), 3);
}
static void
choice_newer_sequence (Fixture *f, gconstpointer data)
{
  /* Whatever the user chose, the series written for attendees is newer than
   * the organizer's edit (SEQUENCE 3): finish rewrites the past master (4) and
   * truncates it above that (5); undo restores it at 4. */
  gboolean undo = GPOINTER_TO_UINT (data) == 2;
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved_by_organizer);
  g_assert_true (resolve_split (f, op->uuid, undo ? GCAL_CONFERENCE_SPLIT_UNDO : GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  ECalComponent *past = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_assert_cmpint (e_cal_component_get_sequence (past), ==, undo ? 4 : 5);
  g_autofree char *text = e_cal_component_get_as_string (past);
  g_assert_null (strstr (text, "DTSTAMP:20261101T000000Z"));
}
static void
cancel_at_cursor_zero (Fixture *f, gconstpointer data)
{
  /* F2: stopped by an edit while the room was created, before any write (a
   * rename, or a record added: then no choice is offered at all). Cancel
   * ends it: nothing written, the room recorded as owned for cleanup under
   * the planned future UID, never deleted. */
  gboolean added = GPOINTER_TO_UINT (data) == 2;
  invite_guest (f);
  f->backend->edit_after_lookup = 2; f->backend->outside_edit = added ? past_record_added : past_renamed;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (op->split_action_index, ==, 0);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, added ? 0 : CHOICE (FINISH));
  g_assert_true (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_cancel_operation_async (f->manager, op->uuid, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, &error)); g_assert_no_error (error);
  g_autoptr (GcalConferenceOperation) cancelled = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (cancelled->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GVariant) first = g_variant_get_child_value (cancelled->split_actions, 0);
  const char *planned_uid; g_variant_lookup (first, "uid", "&s", &planned_uid);
  g_autoptr (GcalConferenceResource) kept = gcal_conference_store_lookup_owned (f->store, "source", planned_uid, "", NULL, NULL);
  g_assert_nonnull (kept); g_assert_cmpstr (kept->remote_id, ==, "owned-resource");
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}
static void
unguardable_offers_choices (Fixture *f, gconstpointer data)
{
  /* Decision A: on a calendar that cannot refuse a write over a newer change,
   * a safe edit needing a carry is not carried; the user may overwrite it
   * explicitly. Finishing writes the plan. */
  invite_guest (f);
  f->backend->guard_unsupported = TRUE;
  f->backend->edit_after_write = 1; f->backend->outside_edit = past_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  f->backend->outside_edit = NULL;
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (FINISH) | CHOICE (UNDO));
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  /* Only a reply differed, and replies are kept: nothing to rewrite, the plan's
   * three remaining writes only. */
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_split_records (f, finished);
  /* The reply stays where it was made (SFR), and is not carried. */
  assert_series_carry (f, finished, ACCEPTED, TRUE, FALSE);
}
static void
past_moved_and_reply (GHashTable *events)
{
  past_moved (events);
  past_reply (events);
}
/* The future master moved elsewhere (unsafe), the guest replied on the past
 * one (safe on its own). */
static void
future_moved_and_past_reply (GHashTable *events)
{
  future_moved (events);
  past_reply (events);
}
static void
finish_writes_the_plan (Fixture *f, gconstpointer data)
{
  /* X10: finishing anyway carries nothing, even a reply that alone would have
   * been carried, on the record that stopped the split or on another one:
   * both series end as planned, their attendees as they are (SFR: the reply
   * stays on the past master, the future series does not get it). */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, GPOINTER_TO_UINT (data) == 2 ? future_moved_and_past_reply : past_moved_and_reply);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  assert_split_records (f, finished);
  assert_series_carry (f, finished, ACCEPTED, TRUE, FALSE);
}
static void
finish_lost_create_not_resent (Fixture *f, gconstpointer data)
{
  /* X8: finishing, the future override's CREATE (write 3) is lost and not
   * applied. A CREATE not seen is never sent again: its outcome is unknown. */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  f->backend->fail_at = 3; f->backend->apply_lost = FALSE;
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (recovered->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (f->backend->writes, ==, 3);
}
/* The guest accepts on the past master and Google renames the Meet future
 * master: neither is a record finishing may touch alike. */
static void
past_moved_and_meet_renamed (GHashTable *events)
{
  past_moved (events);
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (g_hash_table_lookup (events, "fused-future@google.com|")), "Renamed by Google");
}
static void
finish_leaves_meet_event (Fixture *f, gconstpointer data)
{
  /* X4: the Meet room's own event, written by the provider's calendar, is not
   * finishing's to rewrite; the past master is. */
  fake_online = TRUE;
  g_autoptr (GcalConferenceOperation) op = stopped_fused_split (f, past_moved_and_meet_renamed);
  g_assert_true (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, NULL));
  g_autoptr (GcalConferenceOperation) finished = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_autofree char *meet = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, "fused-future@google.com|"));
  g_assert_nonnull (strstr (meet, "Renamed by Google"));
  g_autofree char *past = series_backend_meetings (e_cal_component_get_icalcomponent (g_hash_table_lookup (f->backend->events, "series@example.org|")));
  g_assert_cmpstr (past, ==, "20261102T120000Z 20261109T120000Z");
}
static void
choice_stands (Fixture *f, gconstpointer data)
{
  /* X5/X6: a journaled choice is final. The store refuses another one (only
   * finishing may lapse), and a split carrying one offers nothing more, even
   * from a journal that claims offers. */
  g_autoptr (GcalConferenceOperation) op = stopped_split (f, 1, past_moved);
  g_autoptr (GcalConferenceOperation) stored = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  stored->split_choice = GCAL_CONFERENCE_SPLIT_UNDO;
  g_assert_true (gcal_conference_store_save_operation (f->store, stored, NULL));
  stored->split_choice = GCAL_CONFERENCE_SPLIT_FINISH;
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_save_operation (f->store, stored, &error)); g_assert_nonnull (error);
  g_clear_error (&error);
  stored->split_choice = GCAL_CONFERENCE_SPLIT_UNDO;
  g_clear_object (&f->manager); g_clear_object (&f->store);
  g_autoptr (GFile) file = g_file_new_for_path (f->path); f->store = gcal_conference_store_new (file, NULL);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  g_autoptr (GcalConferenceOperation) reloaded = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpuint (reloaded->split_choice, ==, GCAL_CONFERENCE_SPLIT_UNDO);
  g_assert_cmpuint (reloaded->split_choice_offers, !=, 0);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_assert_false (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_FINISH, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
}
static void
choice_meet_no_undo (Fixture *f, gconstpointer data)
{
  /* The future master is the Meet room's own event: removing it may delete the
   * room, so undo is never offered. */
  fake_online = TRUE;
  g_autoptr (GcalConferenceOperation) op = stopped_fused_split (f, past_moved);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, CHOICE (FINISH));
  g_autoptr (GError) error = NULL;
  g_assert_false (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_cmpuint (f->backend->writes, ==, 0);
  g_assert_true (g_hash_table_contains (f->backend->events, "fused-future@google.com|"));
}
static void
choice_not_waiting (Fixture *f, gconstpointer data)
{
  /* A lost write is not a choice to make: Retry or check its status. */
  f->backend->fail_at = 2;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (gcal_conference_manager_get_split_choices (f->manager, op->uuid), ==, 0);
  g_autoptr (GError) error = NULL;
  g_assert_false (resolve_split (f, op->uuid, GCAL_CONFERENCE_SPLIT_UNDO, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (f->backend->writes, ==, 2);
}
static void
cleanup_keeps_edited_future (Fixture *f, gconstpointer data)
{
  /* PS1: after a split, the guest replies and the future series is renamed
   * elsewhere; then the new Zoom room is cleaned up explicitly. That deletes
   * the room only: the stored future series stays as edited. */
  invite_guest (f);
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_autofree char *future_key = g_strdup_printf ("%s|", op->saved_event_uid);
  ECalComponent *future = g_hash_table_lookup (f->backend->events, future_key);
  guest_accepts (future);
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (future), "Renamed elsewhere");
  g_autofree char *edited = e_cal_component_get_as_string (future);
  g_autoptr (GPtrArray) owned = gcal_conference_store_list_owned (f->store, NULL);
  GcalConferenceOwned *room = NULL;
  for (guint i = 0; owned && i < owned->len; i++)
    if (!g_strcmp0 (((GcalConferenceOwned *) g_ptr_array_index (owned, i))->event_uid, op->saved_event_uid)) room = g_ptr_array_index (owned, i);
  g_assert_nonnull (room);
  GAsyncResult *pending = NULL; g_autoptr (GError) error = NULL;
  gcal_conference_manager_cleanup_owned_async (f->manager, room, NULL, done, &pending);
  g_autoptr (GAsyncResult) result = wait_result (&pending);
  g_autoptr (GcalConferenceOperation) cleaned = gcal_conference_manager_cleanup_owned_finish (f->manager, result, &error);
  g_assert_no_error (error); g_assert_nonnull (cleaned);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_autofree char *after = e_cal_component_get_as_string (g_hash_table_lookup (f->backend->events, future_key));
  g_assert_cmpstr (after, ==, edited);
}
static void
edit_while_room_is_created (Fixture *f, gconstpointer data)
{
  /* Q1: the guest accepts and the organizer adds an attendee to the series
   * while the room is being created (after the plan's read and the check
   * before creating it), before the first write. The future master is
   * created with both: no extra write. */
  invite_guest (f);
  f->backend->edit_after_lookup = 2; f->backend->outside_edit = past_reply_and_attendee;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_independent_rooms (f, op);
  assert_split_records (f, op);
  assert_series_carry (f, op, ACCEPTED, TRUE, TRUE);
  assert_series_carry (f, op, "mailto:new@example.org", TRUE, TRUE);
}
static void
edit_while_room_is_created_then_lost_create (Fixture *f, gconstpointer data)
{
  /* Q1, and the future master's CREATE, sent with the edit, loses its receipt
   * once applied: a restart recognizes it by what exists, not by its bytes. */
  invite_guest (f);
  f->backend->edit_after_lookup = 2; f->backend->outside_edit = past_reply_and_attendee;
  f->backend->fail_at = 1; f->backend->apply_lost = TRUE;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_split_records (f, recovered);
  assert_series_carry (f, recovered, "mailto:new@example.org", TRUE, TRUE);
}
static void
reply_attendee_then_removed (GHashTable *events)
{
  if (chain_step++ == 0)
    {
      past_reply_and_attendee (events);
      chain_backend->edit_after_write = 2;
    }
  else if (chain_step == 2)
    past_attendee_removed (events);
}
static void
created_with_edit_then_undone (Fixture *f, gconstpointer data)
{
  /* Q1, then the attendee is removed elsewhere after write 2, before the
   * truncation. The future master was created with the edit, and that is
   * journaled too: its attendees follow the source again (write 3), the
   * reply stays, the removed attendee goes. */
  invite_guest (f);
  chain_backend = f->backend; chain_step = 0;
  f->backend->edit_after_lookup = 2; f->backend->outside_edit = reply_attendee_then_removed;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 5);
  assert_split_records (f, op);
  assert_series_carry (f, op, ACCEPTED, TRUE, TRUE);
  assert_series_carry (f, op, "mailto:new@example.org", FALSE, FALSE);
}
static void
lost_write_with_unsafe_edit (Fixture *f, gconstpointer data)
{
  /* The truncation's receipt is lost and it was not applied, while a past
   * meeting moved elsewhere: neither "applied" nor "not sent, safe to go on"
   * holds, so the outcome is unknown, not an ordinary conflict. */
  invite_guest (f);
  f->backend->edit_after_write = 3; f->backend->outside_edit = past_moved;
  f->backend->fail_at = 3; f->backend->apply_lost = FALSE;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (recovered->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_cmpuint (f->backend->writes, ==, 3);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
past_reminders_reordered (GHashTable *events)
{
  /* A server may hand back the same reminders in another order, here with a
   * reply that makes the record differ anyway. */
  guest_accepts (stored_record (events, FALSE, ""));
  ICalComponent *ical = e_cal_component_get_icalcomponent (stored_record (events, FALSE, ""));
  GSList *alarms = NULL;
  for (ICalComponent *alarm = i_cal_component_get_first_component (ical, I_CAL_VALARM_COMPONENT); alarm;
       alarm = i_cal_component_get_next_component (ical, I_CAL_VALARM_COMPONENT))
    alarms = g_slist_prepend (alarms, alarm);
  g_assert_cmpuint (g_slist_length (alarms), >=, 2);
  for (GSList *l = alarms; l; l = l->next) i_cal_component_remove_component (ical, l->data);
  for (GSList *l = alarms; l; l = l->next) i_cal_component_take_component (ical, g_object_ref (l->data));
  g_slist_free_full (alarms, g_object_unref);
}
static ICalTimezone *
builtin_zone (const char *tzid, gpointer data, GCancellable *cancel, GError **error)
{
  return i_cal_timezone_get_builtin_timezone (tzid);
}
/* How often EDS's reminder generator fires at @at, over every stored object. */
static guint
stored_reminders_at (Fixture *f, const char *at)
{
  ICalTime *start = i_cal_time_new_from_string ("20261101T000000Z"), *end = i_cal_time_new_from_string ("20261201T000000Z");
  ICalTime *trigger = i_cal_time_new_from_string (at);
  ECalComponentAlarmAction omit[] = { -1 };
  guint count = 0; GHashTableIter iter; gpointer value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      ECalComponentAlarms *alarms = e_cal_util_generate_alarms_for_comp (value, i_cal_time_as_timet (start), i_cal_time_as_timet (end),
        omit, builtin_zone, NULL, i_cal_timezone_get_utc_timezone ());
      for (GSList *l = alarms ? e_cal_component_alarms_get_instances (alarms) : NULL; l; l = l->next)
        if (e_cal_component_alarm_instance_get_time (l->data) == i_cal_time_as_timet (trigger)) count++;
      g_clear_pointer (&alarms, e_cal_component_alarms_free);
    }
  g_object_unref (start); g_object_unref (end); g_object_unref (trigger);
  return count;
}
static gboolean
uid_carries (Fixture *f, const char *uid, const char *description)
{
  g_autofree char *needle = g_strdup_printf ("DESCRIPTION:%s\r\n", description);
  GHashTableIter iter; gpointer value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      g_autofree char *text = e_cal_component_get_as_string (value);
      if (!g_strcmp0 (e_cal_component_get_uid (value), uid) && strstr (text, needle)) return TRUE;
    }
  return FALSE;
}
static void
add_reminder (ECalComponent *component, const char *description, const char *trigger)
{
  /* EDS stamps a missing X-EVOLUTION-ALARM-UID on every copy; give one. */
  g_autofree char *text = g_strdup_printf ("BEGIN:VALARM\r\nACTION:DISPLAY\r\nDESCRIPTION:%s\r\nTRIGGER;VALUE=DATE-TIME:%s\r\n"
    "X-EVOLUTION-ALARM-UID:%s\r\nEND:VALARM\r\n", description, trigger, description);
  i_cal_component_take_component (e_cal_component_get_icalcomponent (component), i_cal_component_new_from_string (text));
}
/* Past meetings Nov 2 and 9 (ends 12:15Z), the split at Nov 16. Early and Edge
 * (exactly at that end) belong to the past series, Gap (before the first new
 * meeting) and Late to the future one; the edit replaces Late (#8). */
static void
add_series_reminders (Fixture *f)
{
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  ECalComponent *components[] = { stored, gcal_event_get_component (f->selected) };
  for (guint i = 0; i < G_N_ELEMENTS (components); i++)
    {
      add_reminder (components[i], "Early", "20261101T090000Z");
      add_reminder (components[i], "Edge", "20261109T121500Z");
      add_reminder (components[i], "Gap", "20261110T090000Z");
      add_reminder (components[i], "Late", "20261120T090000Z");
    }
  g_clear_object (&f->edited);
  f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");
  ICalComponent *ical = e_cal_component_get_icalcomponent (gcal_event_get_component (f->edited));
  for (ICalComponent *alarm = i_cal_component_get_first_component (ical, I_CAL_VALARM_COMPONENT); alarm; )
    {
      ICalComponent *next = i_cal_component_get_next_component (ical, I_CAL_VALARM_COMPONENT);
      if (!g_strcmp0 (i_cal_component_get_description (alarm), "Late")) i_cal_component_remove_component (ical, alarm);
      g_object_unref (alarm);
      alarm = next;
    }
  add_reminder (gcal_event_get_component (f->edited), "Replaced", "20261120T100000Z");
}
static void
assert_reminders_follow_series (Fixture *f, GcalConferenceOperation *op)
{
  g_assert_cmpuint (stored_reminders_at (f, "20261101T090000Z"), ==, 1);
  g_assert_cmpuint (stored_reminders_at (f, "20261109T121500Z"), ==, 1);
  g_assert_cmpuint (stored_reminders_at (f, "20261110T090000Z"), ==, 1);
  g_assert_cmpuint (stored_reminders_at (f, "20261120T090000Z"), ==, 0);
  g_assert_cmpuint (stored_reminders_at (f, "20261120T100000Z"), ==, 1);
  g_assert_true (uid_carries (f, "series@example.org", "Early")); g_assert_true (uid_carries (f, "series@example.org", "Edge"));
  g_assert_true (uid_carries (f, op->saved_event_uid, "Gap")); g_assert_true (uid_carries (f, op->saved_event_uid, "Replaced"));
}
static void
fixed_reminders_follow_their_series (Fixture *f, gconstpointer data)
{
  add_series_reminders (f);
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  assert_reminders_follow_series (f, op);
}
static void
fixed_reminders_resume_after_crash (Fixture *f, gconstpointer data)
{
  /* A crash after the future series is written but before the past one is
   * truncated: a reminder may fire from both, none is lost. Resuming from the
   * journal leaves each in exactly one series. */
  add_series_reminders (f);
  crash_cursor = 2;
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  restore_crash_state (f);
  const char *originals[] = { "20261101T090000Z", "20261109T121500Z", "20261110T090000Z" };
  for (guint i = 0; i < G_N_ELEMENTS (originals); i++) g_assert_cmpuint (stored_reminders_at (f, originals[i]), >=, 1);
  g_autoptr (GcalConferenceOperation) recovered = reopen_and_retry (f, finished->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, g_variant_n_children (recovered->split_actions));
  assert_reminders_follow_series (f, recovered);
}
static void
past_reminder_added (GHashTable *events)
{
  add_reminder (stored_record (events, FALSE, ""), "Added elsewhere", "20261105T090000Z");
}
static void
lost_truncation_reminders_reordered (Fixture *f, gconstpointer data)
{
  /* The truncation, which also moves fixed-time reminders, is applied but its
   * receipt is lost, and the calendar then lists the past reminders in another
   * order, with a reply. Order is not content: a restart confirms the write. */
  invite_guest (f);
  add_series_reminders (f);
  f->backend->edit_after_write = 3; f->backend->outside_edit = past_reminders_reordered;
  f->backend->fail_at = 3; f->backend->apply_lost = TRUE;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autoptr (GcalConferenceOperation) recovered = restart_and_retry (f, op->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  assert_reminders_follow_series (f, recovered);
}
static void
outside_edit_with_moved_reminders (Fixture *f, gconstpointer data)
{
  /* The past truncation also moves fixed-time reminders, so it writes the
   * past master's reminders: a reply there still finishes and keeps the
   * reminders following their series, but a reminder added there elsewhere
   * is a field the split writes, and the split stays pending (#11). */
  gboolean reminder = GPOINTER_TO_UINT (data) == 2;
  invite_guest (f);
  add_series_reminders (f);
  f->backend->edit_after_write = 1; f->backend->outside_edit = reminder ? past_reminder_added : past_reply;
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  if (reminder)
    {
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_cmpuint (f->backend->writes, ==, 1);
      g_assert_cmpuint (stored_reminders_at (f, "20261105T090000Z"), ==, 1);
      return;
    }
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  assert_reminders_follow_series (f, op);
  assert_series_carry (f, op, ACCEPTED, TRUE, TRUE);
}
static gboolean
count_meeting (ICalComponent *component, ICalTime *start, ICalTime *end, gpointer data, GCancellable *cancel, GError **error)
{
  ICalTime *utc = i_cal_time_convert_to_zone (start, i_cal_timezone_get_utc_timezone ());
  g_autofree char *key = g_strdup_printf ("%s %s", i_cal_component_get_uid (component), i_cal_time_as_ical_string (utc));
  g_object_unref (utc);
  g_hash_table_insert (data, g_steal_pointer (&key), NULL);
  return TRUE;
}
/* "UID start" for every meeting EDS expands from the stored series masters. */
static GHashTable *
stored_meetings (Fixture *f)
{
  GHashTable *meetings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  ICalTime *from = i_cal_time_new_from_string ("20260101T000000Z"), *to = i_cal_time_new_from_string ("20280101T000000Z");
  GHashTableIter iter; gpointer value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    if (!e_cal_component_is_instance (value))
      g_assert_true (e_cal_recur_generate_instances_sync (e_cal_component_get_icalcomponent (value), from, to,
        count_meeting, meetings, builtin_zone, NULL, i_cal_timezone_get_utc_timezone (), NULL, NULL));
  g_object_unref (from); g_object_unref (to);
  return meetings;
}
static void
date_until_split_resumes (Fixture *f, gconstpointer data)
{
  /* Weekly at 12:00Z, UNTIL a DATE: EDS shows Nov 2, 9, 16 and 23. Split on
   * the UNTIL day, crash after the future series is written, resume from the
   * journal: each meeting is then shown exactly once (#7). */
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  replace_property (stored, "RRULE:FREQ=WEEKLY;UNTIL=20261123");
  g_autoptr (GHashTable) original = stored_meetings (f);
  g_assert_cmpuint (g_hash_table_size (original), ==, 4);
  g_assert_true (g_hash_table_contains (original, "series@example.org 20261123T120000Z"));
  g_autoptr (ECalComponent) occurrence = e_cal_component_clone (stored);
  replace_property (occurrence, "RECURRENCE-ID:20261123T120000Z");
  replace_property (occurrence, "DTSTART:20261123T120000Z"); replace_property (occurrence, "DTEND:20261123T121500Z");
  g_clear_object (&f->selected); g_clear_object (&f->edited);
  f->selected = gcal_event_new (f->calendar, occurrence, NULL);
  f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");
  crash_cursor = 1;
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  restore_crash_state (f);
  g_autoptr (GcalConferenceOperation) recovered = reopen_and_retry (f, finished->uuid);
  g_assert_cmpint (recovered->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, g_variant_n_children (recovered->split_actions));
  g_autoptr (GHashTable) after = stored_meetings (f);
  g_autofree char *moved = g_strdup_printf ("%s 20261123T120000Z", recovered->saved_event_uid);
  const char *kept[] = { "series@example.org 20261102T120000Z", "series@example.org 20261109T120000Z", "series@example.org 20261116T120000Z", moved };
  for (guint i = 0; i < G_N_ELEMENTS (kept); i++) g_assert_true (g_hash_table_contains (after, kept[i]));
  g_assert_cmpuint (g_hash_table_size (after), ==, 4);
  assert_independent_rooms (f, recovered);
}
static void
opened_override_without_reminder_keeps_it (Fixture *f, gconstpointer data)
{
  /* The master has a later fixed-time reminder, but the opened Nov 16 meeting
   * is a stored override without it. The future series does not carry it, so
   * it stays on the past series and still fires once (review I1, P2). */
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  add_reminder (stored, "Late", "20261120T090000Z");
  ECalComponent *opened = gcal_event_get_component (f->selected);
  replace_property (opened, "LOCATION:Room 2");
  series_backend_put (f->backend, opened);
  g_clear_object (&f->edited);
  f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (stored_reminders_at (f, "20261120T090000Z"), ==, 1);
}
static void
foreign_past_override_loses_only_its_reminder (Fixture *f, gconstpointer data)
{
  /* A past meeting edited on its own carries another room's link and a copy
   * of the master's later fixed-time reminder. The split moves that reminder
   * to the future series, so this record is rewritten for its reminder only:
   * the foreign link stays as it was and the split goes ahead (review L3). */
  ECalComponent *stored = g_hash_table_lookup (f->backend->events, "series@example.org|");
  add_reminder (stored, "Late", "20261120T090000Z");
  add_reminder (gcal_event_get_component (f->selected), "Late", "20261120T090000Z");
  g_clear_object (&f->edited);
  f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");
  g_autoptr (ECalComponent) override = e_cal_component_clone (stored);
  ICalComponent *ical = e_cal_component_get_icalcomponent (override);
  ICalProperty *rule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
  i_cal_component_remove_property (ical, rule); g_object_unref (rule);
  replace_property (override, "RECURRENCE-ID:20261109T120000Z");
  replace_property (override, "DTSTART:20261109T120000Z"); replace_property (override, "DTEND:20261109T121500Z");
  g_autoptr (GcalEvent) event = gcal_event_new (f->calendar, override, NULL);
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "source", "series@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) other = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer", "other-room", "https://zoom.us/j/888", NULL);
  g_assert_true (gcal_conference_event_remove (event, past, NULL));
  g_assert_true (gcal_conference_event_apply (event, other, NULL));
  series_backend_put (f->backend, gcal_event_get_component (event));
  g_autoptr (GcalConferenceOperation) op = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (stored_reminders_at (f, "20261120T090000Z"), ==, 1);
  g_assert_true (uid_carries (f, op->saved_event_uid, "Late"));
  ECalComponent *kept = g_hash_table_lookup (f->backend->events, "series@example.org|20261109T120000Z");
  g_assert_nonnull (kept);
  g_autofree char *text = e_cal_component_get_as_string (kept);
  g_assert_nonnull (strstr (text, "zoom.us/j/888")); g_assert_null (strstr (text, "DESCRIPTION:Late"));
}
static ECalComponent *
custom_zone_instance (ECalComponent *master, const char *tzid, const char *rid, const char *start, const char *end, gboolean detached)
{
  ECalComponent *instance = e_cal_component_clone (master);
  g_autofree char *rid_text = g_strdup_printf ("RECURRENCE-ID;TZID=%s:%s", tzid, rid);
  g_autofree char *start_text = g_strdup_printf ("DTSTART;TZID=%s:%s", tzid, start);
  g_autofree char *end_text = g_strdup_printf ("DTEND;TZID=%s:%s", tzid, end);
  replace_property (instance, rid_text); replace_property (instance, start_text); replace_property (instance, end_text);
  if (detached)
    {
      ICalComponent *ical = e_cal_component_get_icalcomponent (instance);
      ICalProperty *rule = i_cal_component_get_first_property (ical, I_CAL_RRULE_PROPERTY);
      i_cal_component_remove_property (ical, rule); g_object_unref (rule);
    }
  return instance;
}
static gboolean
backend_has_summary (Fixture *f, const char *uid, const char *summary)
{
  GHashTableIter iter; gpointer value;
  g_hash_table_iter_init (&iter, f->backend->events);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    if (!g_strcmp0 (e_cal_component_get_uid (value), uid) &&
        !g_strcmp0 (i_cal_component_get_summary (e_cal_component_get_icalcomponent (value)), summary))
      return TRUE;
  return FALSE;
}
static void
custom_zone_override_split (Fixture *f, gconstpointer data)
{
  /* Detached meetings whose RECURRENCE-ID names a zone libical cannot look up
   * by that name: mode 0 a zone only the calendar defines, mode 1 libical's own
   * prefixed identifier for New York. One is before the cut in daylight time,
   * one after it in standard time. The split must identify both exactly,
   * journal the zone, and resume after a restart whose fresh client has not
   * loaded it yet. */
  const char *tzid = GPOINTER_TO_UINT (data) ? "/freeassociation.sourceforge.net/America/New_York" : "Custom Eastern";
  if (!GPOINTER_TO_UINT (data))
    e_timezone_cache_add_timezone (E_TIMEZONE_CACHE (gcal_calendar_get_client (f->calendar)), custom_eastern ());
  else
    g_assert_true (g_hash_table_remove (f->backend->events, "series@example.org|20261123T120000Z")); /* setup's UTC exception */
  ECalComponent *master = g_hash_table_lookup (f->backend->events, "series@example.org|");
  g_autofree char *master_start = g_strdup_printf ("DTSTART;TZID=%s:20261026T090000", tzid);
  g_autofree char *master_end = g_strdup_printf ("DTEND;TZID=%s:20261026T091500", tzid);
  replace_property (master, master_start); replace_property (master, master_end);
  replace_property (master, "RRULE:FREQ=WEEKLY;COUNT=5");
  g_autoptr (ECalComponent) earlier = custom_zone_instance (master, tzid, "20261026T090000", "20261026T093000", "20261026T094500", TRUE);
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (earlier), "Earlier exception");
  g_autoptr (ECalComponent) later = custom_zone_instance (master, tzid, "20261116T090000", "20261116T100000", "20261116T101500", TRUE);
  i_cal_component_set_summary (e_cal_component_get_icalcomponent (later), "Moved future exception");
  series_backend_put (f->backend, earlier); series_backend_put (f->backend, later);
  g_autoptr (ECalComponent) occurrence = custom_zone_instance (master, tzid, "20261109T090000", "20261109T090000", "20261109T091500", FALSE);
  g_clear_object (&f->selected); g_clear_object (&f->edited);
  f->selected = gcal_event_new (f->calendar, occurrence, NULL); g_assert_nonnull (f->selected);
  f->edited = gcal_event_new_from_event (f->selected); gcal_event_set_summary (f->edited, "Future meetings");

  crash_cursor = 2;
  crash_backend = f->backend; crash_live_db = f->path;
  crash_db = g_build_filename (f->dir, "crash.db", NULL);
  g_autoptr (GcalConferenceOperation) finished = run_split (f, GCAL_CONFERENCE_CHOICE_KEEP);
  g_assert_cmpint (finished->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_autofree char *journaled = g_strdup_printf ("TZID:%s", tzid);
  g_assert_nonnull (strstr (finished->split_before_set_ics, journaled));
  /* Future master, future exception, past master, old future exception. */
  g_assert_cmpuint (g_variant_n_children (finished->split_actions), ==, 4);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  g_assert_true (backend_has_summary (f, "series@example.org", "Earlier exception"));
  g_assert_false (backend_has_summary (f, "series@example.org", "Moved future exception"));
  g_assert_true (backend_has_summary (f, finished->saved_event_uid, "Moved future exception"));

  restore_crash_state (f);
  gcal_test_calendar_renew_clients ();
  /* libical always knows its own prefixed zones; only the calendar-only one is gone. */
  if (!GPOINTER_TO_UINT (data))
    g_assert_null (e_timezone_cache_get_timezone (E_TIMEZONE_CACHE (gcal_calendar_get_client (f->calendar)), tzid));
  g_autoptr (GcalConferenceOperation) resumed = reopen_and_retry (f, finished->uuid);
  g_assert_cmpint (resumed->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (f->backend->writes, ==, 4);
  g_assert_true (backend_has_summary (f, "series@example.org", "Earlier exception"));
  g_assert_false (backend_has_summary (f, "series@example.org", "Moved future exception"));
  g_assert_true (backend_has_summary (f, resumed->saved_event_uid, "Moved future exception"));
  assert_independent_rooms (f, resumed);
}
int main (int argc, char **argv) {
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/series-manager/independent-future-room", Fixture, NULL, setup, independent_future_room, teardown);
  g_test_add ("/series-manager/unverifiable-ownership-keeps-room", Fixture, NULL, setup, unverifiable_ownership_keeps_created_room, teardown);
  for (guint i = 1; i <= 8; i++) {
    g_autofree char *name = g_strdup_printf ("/series-manager/lost-calendar-boundary-%u", i);
    g_test_add (name, Fixture, GUINT_TO_POINTER (i), setup, lost_calendar_reply, teardown);
  }
  g_test_add ("/series-manager/partial-conflict", Fixture, GUINT_TO_POINTER (1), setup, partial_conflict_retains_both_rooms, teardown);
  g_test_add ("/series-manager/future-no-conference", Fixture, NULL, setup, future_without_conference_keeps_past_room, teardown);
  g_test_add ("/series-manager/room-create-unknown", Fixture, NULL, setup, lost_room_create_never_recreates, teardown);
  g_test_add ("/series-manager/room-create-refused-check", Fixture, NULL, setup, split_refusal_names_its_check, teardown);
  g_test_add ("/series-manager/room-reconcile-refused-stops", Fixture, NULL, setup, split_reconcile_refused_stops, teardown);
  g_test_add ("/series-manager/delete-past-keeps-future", Fixture, NULL, setup, series_deletion_is_independent, teardown);
  g_test_add ("/series-manager/delete-future-keeps-past", Fixture, GUINT_TO_POINTER (TRUE), setup, series_deletion_is_independent, teardown);
  for (guint i = 0; i < 4; i++) {
    g_autofree char *name = g_strdup_printf ("/series-manager/fused-receipt-cache-%u", i);
    g_test_add (name, Fixture, GUINT_TO_POINTER (100 + i), setup, fused_split_receipt_and_cache, teardown);
  }
  g_test_add ("/series-manager/empty-past-not-split", Fixture, NULL, setup, empty_past_is_not_split, teardown);
  g_test_add ("/series-manager/empty-past-calendar-bound-not-split", Fixture, GUINT_TO_POINTER (100), setup, empty_past_is_not_split, teardown);
  g_test_add ("/series-manager/cancel-new-room-before-calendar", Fixture, NULL, setup, cancel_staged_future_room, teardown);
  g_test_add ("/series-manager/fused-receipt-local-bookkeeping-restart", Fixture, GUINT_TO_POINTER (100), setup, fused_receipt_bookkeeping_restart, teardown);
  g_test_add ("/series-manager/plain-series-future-edit-not-split", Fixture, NULL, setup, plain_series_future_edit_is_not_split, teardown);
  g_test_add ("/series-manager/cancel-with-lost-room-reply-retained", Fixture, NULL, setup, cancel_with_lost_room_reply_is_retained, teardown);
  g_test_add ("/series-manager/old-room-under-alias-rejected", Fixture, GINT_TO_POINTER (FALSE), setup, old_room_under_alias_profile_is_rejected, teardown);
  g_test_add ("/series-manager/old-room-under-alias-not-deleted-on-cancel", Fixture, GINT_TO_POINTER (TRUE), setup, old_room_under_alias_profile_is_rejected, teardown);
  for (guint i = 1; i <= 3; i++) {
    g_autofree char *name = g_strdup_printf ("/series-manager/crash-after-cursor-%u", i);
    g_test_add (name, Fixture, GUINT_TO_POINTER (i), setup, crash_between_actions, teardown);
  }
  g_test_add ("/series-manager/first-future-commit-is-ready", Fixture, GUINT_TO_POINTER (1), setup, first_future_commit_is_ready, teardown);
  g_test_add ("/series-manager/past-legacy-notes-migrated", Fixture, NULL, setup, past_legacy_notes_are_migrated, teardown);
  g_test_add ("/series-manager/untouched-past-override-keeps-bytes", Fixture, NULL, setup, untouched_past_override_keeps_its_bytes, teardown);
  g_test_add ("/series-manager/past-foreign-notes-stop-split", Fixture, NULL, setup, past_foreign_notes_stop_the_split, teardown);
  g_test_add ("/series-manager/unrelated-owned-room-rejected", Fixture, NULL, setup, unrelated_owned_room_is_rejected, teardown);
  g_test_add ("/series-manager/fused-old-room-receipt-not-adopted", Fixture, GUINT_TO_POINTER (100), setup, fused_old_room_receipt_is_not_adopted, teardown);
  g_test_add ("/series-manager/move-helper-uses-planner", Fixture, NULL, setup, move_helper_uses_the_planner, teardown);
  g_test_add ("/series-manager/late-cancel-resumes-on-explicit-retry", Fixture, GUINT_TO_POINTER (1), setup, late_cancel_resumes_on_explicit_retry, teardown);
  g_test_add ("/series-manager/late-cancel-after-last-action-finishes", Fixture, GUINT_TO_POINTER (1), setup, late_cancel_after_last_action_finishes, teardown);
  g_test_add ("/series-manager/fused-receipt-late-cancel-one-retry", Fixture, GUINT_TO_POINTER (100), setup, fused_receipt_late_cancel_clears_with_one_retry, teardown);
  g_test_add ("/series-manager/final-source-revision-observed", Fixture, NULL, setup, final_source_revision_is_observed, teardown);
  g_test_add ("/series-manager/external-past-edit-after-last-action-finishes", Fixture, GUINT_TO_POINTER (1), setup, external_past_edit_finishes, teardown);
  g_test_add ("/series-manager/external-past-room-removed-stays-pending", Fixture, GUINT_TO_POINTER (1), setup, external_past_room_removed, teardown);
  g_test_add ("/series-manager/external-past-truncation-undone-stays-pending", Fixture, GUINT_TO_POINTER (1), setup, external_past_truncation_undone, teardown);
  g_test_add ("/series-manager/external-past-record-added-stays-pending", Fixture, GUINT_TO_POINTER (1), setup, external_past_record_added, teardown);
  {
    const char *names[] = { "mid-past-reply-finishes-in-both", "mid-past-reply-after-truncation-finishes", "mid-future-reply-finishes",
                            "mid-past-moved-stays-pending", "mid-past-room-dropped-stays-pending", "mid-moving-override-reply-stays-pending", "mid-moving-override-comment-stays-pending",
                            "moving-override-reply-before-its-removal-stays-pending", "moving-override-comment-before-its-removal-stays-pending", "mid-past-rename-stays-pending", "past-rename-after-truncation-finishes",
                            "mid-past-attendee-finishes-in-both", "mid-past-reminder-finishes-in-both", "mid-past-fixed-reminder-stays-in-past",
                            "mid-both-halves-replied-stays-pending", "mid-future-link-dropped-stays-pending",
                            "after-last-future-reply-finishes", "after-last-future-moved-stays-pending", "after-last-future-room-dropped-stays-pending",
                            "after-last-future-link-dropped-stays-pending", "after-last-future-room-gone-stays-pending", "after-last-future-conference-dropped-finishes" };
    G_STATIC_ASSERT (G_N_ELEMENTS (names) == G_N_ELEMENTS (outside_edits));
    for (guint i = 0; i < G_N_ELEMENTS (names); i++)
      {
        g_autofree char *name = g_strdup_printf ("/series-manager/outside-edit/%s", names[i]);
        /* Fixture data must be non-NULL (the moved override) and below 100. */
        g_test_add (name, Fixture, GUINT_TO_POINTER (i + 1), setup, outside_edit_during_split, teardown);
      }
  }
  g_test_add ("/series-manager/outside-edit/lost-write-not-applied-resent", Fixture, GUINT_TO_POINTER (1), setup, outside_edit_then_lost_write, teardown);
  g_test_add ("/series-manager/outside-edit/lost-write-applied-confirmed", Fixture, GUINT_TO_POINTER (2), setup, outside_edit_then_lost_write, teardown);
  g_test_add ("/series-manager/outside-edit/lost-carry-not-applied-resent", Fixture, GUINT_TO_POINTER (1), setup, outside_edit_then_lost_carry, teardown);
  g_test_add ("/series-manager/outside-edit/lost-carry-applied-seen", Fixture, GUINT_TO_POINTER (2), setup, outside_edit_then_lost_carry, teardown);
  g_test_add ("/series-manager/outside-edit/while-room-is-created-finishes-in-both", Fixture, GUINT_TO_POINTER (1), setup, edit_while_room_is_created, teardown);
  g_test_add ("/series-manager/outside-edit/carried-edit-undone-elsewhere-undone-in-future", Fixture, GUINT_TO_POINTER (1), setup, carried_edit_undone_elsewhere, teardown);
  g_test_add ("/series-manager/outside-edit/created-with-edit-then-undone-in-future", Fixture, GUINT_TO_POINTER (1), setup, created_with_edit_then_undone, teardown);
  g_test_add ("/series-manager/outside-edit/future-reply-before-carry-kept-pending", Fixture, GUINT_TO_POINTER (1), setup, future_reply_before_carry, teardown);
  g_test_add ("/series-manager/outside-edit/past-reply-before-rebased-truncation-kept", Fixture, GUINT_TO_POINTER (1), setup, past_reply_before_rebased_truncation, teardown);
  g_test_add ("/series-manager/outside-edit/local-calendar-carries-unguarded", Fixture, GUINT_TO_POINTER (1), setup, carry_on_local_calendar, teardown);
  g_test_add ("/series-manager/outside-edit/created-with-edit-local-finishes", Fixture, GUINT_TO_POINTER (1), setup, created_with_edit_unguarded, teardown);
  g_test_add ("/series-manager/outside-edit/created-with-edit-unguardable-stays-pending", Fixture, GUINT_TO_POINTER (2), setup, created_with_edit_unguarded, teardown);
  g_test_add ("/series-manager/outside-edit/unguarded-calendar-stays-pending", Fixture, GUINT_TO_POINTER (1), setup, unguarded_calendar_keeps_edit_pending, teardown);
  g_test_add ("/series-manager/choice/offered-and-retry-changes-nothing", Fixture, GUINT_TO_POINTER (1), setup, choice_offered, teardown);
  g_test_add ("/series-manager/choice/leave-pending", Fixture, GUINT_TO_POINTER (1), setup, choice_leave_pending, teardown);
  g_test_add ("/series-manager/choice/finish-overwrites-past-edit", Fixture, GUINT_TO_POINTER (1), setup, choice_finish_past, teardown);
  g_test_add ("/series-manager/choice/finish-overwrites-future-edit-after-last", Fixture, GUINT_TO_POINTER (1), setup, choice_finish_future, teardown);
  g_test_add ("/series-manager/choice/undo-mid-split-keeps-zoom-room", Fixture, GUINT_TO_POINTER (1), setup, choice_undo_mid, teardown);
  g_test_add ("/series-manager/choice/undo-after-last-recreates-override", Fixture, GUINT_TO_POINTER (2), setup, choice_undo_mid, teardown);
  g_test_add ("/series-manager/choice/undo-server-finishes-on-receipt", Fixture, GUINT_TO_POINTER (3), setup, choice_undo_mid, teardown);
  g_test_add ("/series-manager/choice/undo-server-lost-receipt", Fixture, GUINT_TO_POINTER (1), setup, undo_server_unproven, teardown);
  g_test_add ("/series-manager/choice/undo-server-answer-lapses", Fixture, GUINT_TO_POINTER (2), setup, undo_server_unproven, teardown);
  g_test_add ("/series-manager/choice/undo-server-offline-miss", Fixture, GUINT_TO_POINTER (3), setup, undo_server_unproven, teardown);
  g_test_add ("/series-manager/choice/undo-future-removed-journal", Fixture, NULL, setup, undo_future_removed_journal, teardown);
  g_test_add ("/series-manager/choice/undo-lapsed-receipt-offers-only-undo", Fixture, NULL, setup, undo_lapsed_receipt_offers_only_undo, teardown);
  g_test_add ("/series-manager/choice/undo-failed-read-after-receipt", Fixture, NULL, setup, undo_failed_read_after_receipt_keeps_journal, teardown);
  g_test_add ("/series-manager/choice/finish-crash-after-choice-resumes", Fixture, GUINT_TO_POINTER (1), setup, choice_crash_resumes, teardown);
  g_test_add ("/series-manager/choice/undo-crash-after-choice-resumes", Fixture, GUINT_TO_POINTER (2), setup, choice_crash_resumes, teardown);
  g_test_add ("/series-manager/choice/finish-not-offered-when-record-added", Fixture, GUINT_TO_POINTER (1), setup, choice_record_added, teardown);
  g_test_add ("/series-manager/choice/undo-keeps-replies", Fixture, GUINT_TO_POINTER (1), setup, undo_keeps_replies, teardown);
  g_test_add ("/series-manager/choice/undo-keeps-replies-to-removed-meeting", Fixture, GUINT_TO_POINTER (2), setup, undo_keeps_replies, teardown);
  g_test_add ("/series-manager/choice/undo-keeps-attendee-set", Fixture, GUINT_TO_POINTER (1), setup, undo_keeps_attendee_set, teardown);
  g_test_add ("/series-manager/choice/undo-keeps-future-only-reply", Fixture, GUINT_TO_POINTER (1), setup, undo_keeps_future_reply, teardown);
  g_test_add ("/series-manager/choice/finish-keeps-reply", Fixture, GUINT_TO_POINTER (1), setup, finish_keeps_reply, teardown);
  g_test_add ("/series-manager/choice/finish-lapses-on-rename-before-retry", Fixture, GUINT_TO_POINTER (1), setup, choice_lapses_on_later_change, teardown);
  g_test_add ("/series-manager/choice/undo-lapses-on-rename-before-retry", Fixture, GUINT_TO_POINTER (2), setup, choice_lapses_on_later_change, teardown);
  g_test_add ("/series-manager/choice/finish-lapses-on-rename-while-finishing", Fixture, GUINT_TO_POINTER (3), setup, choice_lapses_on_later_change, teardown);
  g_test_add ("/series-manager/choice/finish-write-refused-over-late-edit", Fixture, GUINT_TO_POINTER (1), setup, choice_write_refused_over_late_edit, teardown);
  g_test_add ("/series-manager/choice/undo-write-refused-over-late-edit", Fixture, GUINT_TO_POINTER (2), setup, choice_write_refused_over_late_edit, teardown);
  g_test_add ("/series-manager/choice/finish-on-unguardable-calendar", Fixture, GUINT_TO_POINTER (1), setup, choice_on_unguardable_calendar, teardown);
  g_test_add ("/series-manager/choice/undo-on-unguardable-calendar", Fixture, GUINT_TO_POINTER (2), setup, choice_on_unguardable_calendar, teardown);
  g_test_add ("/series-manager/choice/finish-paused-offline", Fixture, GUINT_TO_POINTER (1), setup, choice_paused_offline, teardown);
  g_test_add ("/series-manager/choice/undo-paused-offline", Fixture, GUINT_TO_POINTER (2), setup, choice_paused_offline, teardown);
  g_test_add ("/series-manager/outside-edit/carry-paused-offline", Fixture, GUINT_TO_POINTER (1), setup, carry_paused_offline, teardown);
  for (guint at = 0; at < 4; at++)
    {
      g_autofree char *name = g_strdup_printf ("/series-manager/offline/plan-paused-before-write-%u", at);
      g_test_add (name, Fixture, GUINT_TO_POINTER (1 + at), setup, plan_paused_offline, teardown);
    }
  g_test_add ("/series-manager/offline/plan-paused-restart", Fixture, GUINT_TO_POINTER (13), setup, plan_paused_offline, teardown);
  g_test_add ("/series-manager/reconnect/split-completes-after-wait", Fixture, GUINT_TO_POINTER (1), setup, plan_waits_for_reconnect, teardown);
  g_test_add ("/series-manager/reconnect/split-paused-when-never-connected", Fixture, GUINT_TO_POINTER (2), setup, plan_waits_for_reconnect, teardown);
  g_test_add ("/series-manager/offline/local-calendar-written", Fixture, GUINT_TO_POINTER (1), setup, plan_on_local_calendar_offline, teardown);
  g_test_add ("/series-manager/offline/unguardable-finish-paused", Fixture, GUINT_TO_POINTER (1), setup, unguardable_choice_paused_offline, teardown);
  g_test_add ("/series-manager/offline/unguardable-undo-paused", Fixture, GUINT_TO_POINTER (2), setup, unguardable_choice_paused_offline, teardown);
  g_test_add ("/series-manager/choice/finish-carries-moving-reply-on-create", Fixture, GUINT_TO_POINTER (1), setup, finish_carries_moving_reply, teardown);
  g_test_add ("/series-manager/choice/finish-carries-moving-reply-before-removal", Fixture, GUINT_TO_POINTER (2), setup, finish_carries_moving_reply, teardown);
  g_test_add ("/series-manager/choice/undo-removes-added-record", Fixture, GUINT_TO_POINTER (1), setup, choice_undo_removes_added_record, teardown);
  g_test_add ("/series-manager/choice/finish-lost-create-confirmed", Fixture, GUINT_TO_POINTER (1), setup, choice_finish_lost_write, teardown);
  g_test_add ("/series-manager/choice/finish-lost-update-confirmed", Fixture, GUINT_TO_POINTER (2), setup, choice_finish_lost_write, teardown);
  g_test_add ("/series-manager/choice/finish-lapses-when-record-added", Fixture, GUINT_TO_POINTER (1), setup, choice_finish_lapses, teardown);
  g_test_add ("/series-manager/choice/finish-newer-than-organizer-edit", Fixture, GUINT_TO_POINTER (1), setup, choice_newer_sequence, teardown);
  g_test_add ("/series-manager/choice/undo-newer-than-organizer-edit", Fixture, GUINT_TO_POINTER (2), setup, choice_newer_sequence, teardown);
  g_test_add ("/series-manager/choice/cancel-at-cursor-zero-keeps-room", Fixture, GUINT_TO_POINTER (1), setup, cancel_at_cursor_zero, teardown);
  g_test_add ("/series-manager/choice/cancel-at-cursor-zero-record-added", Fixture, GUINT_TO_POINTER (2), setup, cancel_at_cursor_zero, teardown);
  g_test_add ("/series-manager/choice/unguardable-calendar-offers-choices", Fixture, GUINT_TO_POINTER (1), setup, unguardable_offers_choices, teardown);
  g_test_add ("/series-manager/choice/finish-writes-the-plan", Fixture, GUINT_TO_POINTER (1), setup, finish_writes_the_plan, teardown);
  g_test_add ("/series-manager/choice/finish-writes-the-plan-on-every-record", Fixture, GUINT_TO_POINTER (2), setup, finish_writes_the_plan, teardown);
  g_test_add ("/series-manager/choice/finish-lost-create-not-resent", Fixture, GUINT_TO_POINTER (1), setup, finish_lost_create_not_resent, teardown);
  g_test_add ("/series-manager/choice/finish-leaves-meet-event", Fixture, GUINT_TO_POINTER (100), setup, finish_leaves_meet_event, teardown);
  g_test_add ("/series-manager/choice/choice-stands", Fixture, GUINT_TO_POINTER (1), setup, choice_stands, teardown);
  g_test_add ("/series-manager/choice/undo-not-offered-for-meet", Fixture, GUINT_TO_POINTER (100), setup, choice_meet_no_undo, teardown);
  g_test_add ("/series-manager/choice/not-waiting-refused", Fixture, GUINT_TO_POINTER (1), setup, choice_not_waiting, teardown);
  g_test_add ("/series-manager/zoom-cleanup-keeps-edited-future-series", Fixture, GUINT_TO_POINTER (1), setup, cleanup_keeps_edited_future, teardown);
  g_test_add ("/series-manager/outside-edit/crash-after-carry-resumes", Fixture, GUINT_TO_POINTER (1), setup, crash_after_carry, teardown);
  g_test_add ("/series-manager/outside-edit/while-room-is-created-lost-create-confirmed", Fixture, GUINT_TO_POINTER (1), setup, edit_while_room_is_created_then_lost_create, teardown);
  g_test_add ("/series-manager/outside-edit/lost-write-with-unsafe-edit-is-unknown", Fixture, GUINT_TO_POINTER (1), setup, lost_write_with_unsafe_edit, teardown);
  g_test_add ("/series-manager/outside-edit/lost-truncation-reminders-reordered-confirmed", Fixture, GUINT_TO_POINTER (1), setup, lost_truncation_reminders_reordered, teardown);
  g_test_add ("/series-manager/outside-edit/reply-with-moved-reminders-finishes", Fixture, GUINT_TO_POINTER (1), setup, outside_edit_with_moved_reminders, teardown);
  g_test_add ("/series-manager/outside-edit/reminder-added-where-split-writes-stays-pending", Fixture, GUINT_TO_POINTER (2), setup, outside_edit_with_moved_reminders, teardown);
  g_test_add ("/series-manager/fixed-reminders-follow-their-series", Fixture, GUINT_TO_POINTER (1), setup, fixed_reminders_follow_their_series, teardown);
  g_test_add ("/series-manager/opened-override-without-reminder-keeps-it", Fixture, NULL, setup, opened_override_without_reminder_keeps_it, teardown);
  g_test_add ("/series-manager/foreign-past-override-loses-only-its-reminder", Fixture, NULL, setup, foreign_past_override_loses_only_its_reminder, teardown);
  g_test_add ("/series-manager/fixed-reminders-resume-after-crash", Fixture, GUINT_TO_POINTER (1), setup, fixed_reminders_resume_after_crash, teardown);
  g_test_add ("/series-manager/date-until-split-resumes", Fixture, NULL, setup, date_until_split_resumes, teardown);
  g_test_add ("/series-manager/final-read-failure-stays-retryable", Fixture, GUINT_TO_POINTER (1), setup, final_read_failure_stays_retryable, teardown);
  g_test_add ("/series-manager/custom-zone-override-rids", Fixture, GUINT_TO_POINTER (0), setup, custom_zone_override_split, teardown);
  g_test_add ("/series-manager/prefixed-zone-override-rids", Fixture, GUINT_TO_POINTER (1), setup, custom_zone_override_split, teardown);
  return g_test_run ();
}
