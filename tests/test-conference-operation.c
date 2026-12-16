/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "config.h"
#include <libical/ical.h>
#include "gcal-conference-event.h"
#include "gcal-conference-manager.h"
#include "gcal-conference-operation.h"
#include "gcal-conference-store.h"
#include "gcal-conference-test-calendar.h"
#include "gcal-conference-test-provider.h"
#include "gcal-event-removal.h"
#include "gcal-event-save.h"
#include "gcal-application-lifetime.h"
#include <glib/gstdio.h>
#include <sqlite3.h>

static void
journal_survives_each_transition (void)
{
  g_autofree char *directory = g_dir_make_tmp ("calendar-journal-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceOperation) operation = gcal_conference_operation_new ();
  g_autoptr (GError) error = NULL;
  operation->source_uid = g_strdup ("source");
  operation->event_uid = g_strdup ("event@example.org");
  operation->recurrence_id = g_strdup ("");
  operation->account_key = g_strdup ("source:source");
  operation->has_resume_state = TRUE;
  operation->resume_state = GCAL_CONFERENCE_OPERATION_PREPARED;
  operation->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:event@example.org\r\nEND:VEVENT\r\n");
  operation->resource = gcal_conference_resource_new ("zoom", "887a2fba-60a5-4f88-91ce-c1a113f2732b", "verified-owner", "issuer", "exact-resource-id", "https://zoom.us/j/123", NULL);
  for (guint state = GCAL_CONFERENCE_OPERATION_PREPARED; state <= GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION; state++)
    {
      g_autoptr (GcalConferenceOperation) loaded = NULL;
      operation->state = state;
      g_assert_true (gcal_conference_store_save_operation (store, operation, &error));
      g_assert_no_error (error);
      g_clear_object (&store);
      store = gcal_conference_store_new (file, &error);
      g_assert_no_error (error);
      loaded = gcal_conference_store_load_operation (store, operation->uuid, &error);
      g_assert_no_error (error);
      g_assert_cmpint (gcal_conference_operation_get_state (loaded), ==, state);
      g_assert_cmpstr (loaded->resource->owner_subject, ==, "verified-owner");
      g_assert_cmpstr (loaded->resource->remote_id, ==, "exact-resource-id");
      g_assert_cmpstr (loaded->desired_ics, ==, operation->desired_ics);
      g_assert_true (loaded->has_resume_state);
      g_assert_cmpint (loaded->resume_state, ==, GCAL_CONFERENCE_OPERATION_PREPARED);
    }
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (directory);
}
static void
stale_journal_writer_is_rejected (void)
{
  g_autofree char *directory = g_dir_make_tmp ("calendar-journal-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceOperation) operation = gcal_conference_operation_new ();
  g_autoptr (GcalConferenceOperation) stale = NULL;
  g_autoptr (GError) error = NULL;
  operation->source_uid = g_strdup ("source");
  operation->event_uid = g_strdup ("event");
  operation->recurrence_id = g_strdup ("");
  g_assert_true (gcal_conference_store_save_operation (store, operation, &error));
  stale = gcal_conference_store_load_operation (store, operation->uuid, &error);
  operation->state = GCAL_CONFERENCE_OPERATION_CREATING;
  g_assert_true (gcal_conference_store_save_operation (store, operation, &error));
  stale->state = GCAL_CONFERENCE_OPERATION_SAVING;
  g_assert_false (gcal_conference_store_save_operation (store, stale, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (directory);
}
static void
completed (GObject *s, GAsyncResult *r, gpointer data)
{
  g_assert_null (*(GAsyncResult **) data);
  *(GAsyncResult **) data = g_object_ref (r);
}
static void
drain (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}
static GAsyncResult *
await_result (GAsyncResult **r)
{
  while (!*r)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (r);
}
typedef struct
{
  char *directory, *path;
  GListStore *calendars, *sources;
  GcalConferenceStore *store;
  GcalManager *calendar_manager;
  GcalConferenceManager *manager;
  GcalConferenceProvider *provider;
  GcalConferenceConnection *connection;
  GcalEvent *event;
  GcalCalendar *target;
} Fixture;
static void
setup (Fixture *f, gconstpointer unused)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GFile) file = NULL;
  g_autoptr (GcalCalendarWriteBackend) backend = NULL;
  f->directory = g_dir_make_tmp ("calendar-operations-XXXXXX", NULL);
  f->path = g_build_filename (f->directory, "conference.db", NULL);
  file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, &error);
  f->calendars = gcal_test_calendar_model_new ();
  f->sources = g_list_store_new (E_TYPE_SOURCE);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (f->calendars)); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      g_list_store_append (f->sources, gcal_calendar_get_source (calendar));
    }
  backend = gcal_calendar_write_backend_new (G_LIST_MODEL (f->calendars));
  f->calendar_manager = g_object_new (GCAL_TYPE_MANAGER, "write-backend", backend, NULL);
  GListStore *manager_calendars = G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager));
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (f->calendars)); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      g_list_store_append (manager_calendars, calendar);
    }
  f->connection = gcal_conference_connection_new ("887a2fba-60a5-4f88-91ce-c1a113f2732b", "zoom", "host", "issuer", "different@example.net", "Host", &error);
  g_assert_true (gcal_conference_store_put_connection (f->store, f->connection, &error));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (f->connection), TRUE, &error));
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), &error);
  g_assert_no_error (error);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE |
                                                   (GPOINTER_TO_UINT (unused) & 1 ? GCAL_CONFERENCE_CAPABILITY_SERIES_LINK : 0));
  gcal_conference_manager_add_provider (f->manager, f->provider);
  f->event = gcal_test_calendar_event_new (G_LIST_MODEL (f->calendars));
  f->target = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
}
static void
teardown (Fixture *f, gconstpointer unused)
{
  g_clear_object (&f->event);
  g_clear_object (&f->target);
  g_clear_object (&f->manager);
  g_clear_object (&f->calendar_manager);
  g_clear_object (&f->provider);
  g_clear_object (&f->connection);
  g_clear_object (&f->store);
  g_clear_object (&f->sources);
  g_clear_object (&f->calendars);
  gcal_test_calendar_transport_clear ();
  g_unlink (f->path);
  g_rmdir (f->directory);
  g_free (f->path);
  g_free (f->directory);
}
static void
save_is_staged_and_confirmed (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *first = NULL, *second = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) operation = NULL, duplicate = NULL;
  g_autoptr (GcalConferenceResource) owned = NULL;
  g_autoptr (GError) error = NULL;
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &first);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &second);
  drain ();
  g_assert_null (first);
  g_assert_null (second);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  gcal_test_calendar_complete_create ("actual-event@example.org");
  result = await_result (&first);
  operation = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (gcal_conference_operation_get_state (operation), ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_clear_object (&result);
  result = await_result (&second);
  duplicate = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_true (operation == duplicate);
  owned = gcal_conference_store_lookup_owned (f->store, "source", "actual-event@example.org", "", NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (owned);
  g_assert_cmpstr (owned->remote_id, ==, "owned-resource");
}
static void
single_meeting_is_not_series_linked_after_save (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) operation = NULL;
  g_autoptr (GcalConferenceResource) owned = NULL;
  g_autoptr (GError) error = NULL;

  /* The provider advertises SERIES_LINK but its create adapter does not return
   * it for this single meeting; the manager must not add it back. */
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  gcal_test_calendar_complete_create ("single-meeting@example.org");
  result = await_result (&pending);
  operation = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (operation);

  owned = gcal_conference_store_lookup_owned (f->store, "source", "single-meeting@example.org", "", NULL, &error);
  g_assert_no_error (error);
  g_assert_nonnull (owned);
  g_assert_false (owned->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
}
static void
ineligible_account_does_not_create (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GcalCalendar) other = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, other, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}

static GcalConferenceOperation *
seed_owned_with_capabilities (Fixture *f, guint capabilities)
{
  GcalConferenceOperation *op = gcal_conference_operation_new ();
  op->account_key = g_strdup ("source:source");
  op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup ("requested-event@example.org");
  op->recurrence_id = g_strdup ("");
  op->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  op->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer", "owned-resource", "https://zoom.us/j/123", NULL);
  op->resource->capabilities = capabilities;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  return op;
}
static GcalConferenceOperation *
seed_owned (Fixture *f)
{
  return seed_owned_with_capabilities (f, GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE);
}
static void
remove_waits_and_imports_are_not_owned (Fixture *f, gconstpointer data)
{
  gboolean owned = GPOINTER_TO_INT (data);
  g_autoptr (GcalConferenceOperation) seeded = owned ? seed_owned (f) : NULL;
  g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  /* Confirm source revision if the coordinator requested it. */
  if (gcal_test_calendar_transport.lookup_task)
    {
      gcal_test_calendar_complete_lookup (ics);
      drain ();
    }
  if (gcal_test_calendar_transport.lookup_task)
    {
      gcal_test_calendar_complete_lookup (ics);
      drain ();
    }
  g_assert_null (pending);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, owned ? 1 : 0);
}
static void
late_create_after_cancel_is_cleaned (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  GAsyncResult *pending = NULL;
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, cancel, completed, &pending);
  g_cancellable_cancel (cancel);
  drain ();
  g_autoptr (GcalConferenceOperation) waiting = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  g_autoptr (GcalConferenceOperation) durable = gcal_conference_store_load_operation (f->store, waiting->uuid, NULL);
  g_assert_true (durable->cancel_requested);
  gcal_test_conference_provider_complete_create (f->provider, TRUE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
}
static void
unknown_create_is_not_retried (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL, duplicate = NULL;
  GAsyncResult *pending = NULL;
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_conference_provider_complete_create (f->provider, FALSE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN);
  g_clear_object (&result);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  result = await_result (&pending);
  duplicate = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpstr (duplicate->uuid, ==, op->uuid);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_clear_object (&result);
  g_autoptr (GcalEvent) changed = gcal_event_new_from_event (f->event);
  gcal_event_set_summary (changed, "A different intent");
  g_autoptr (GError) conflict = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, changed, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &conflict));
  g_assert_error (conflict, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_object (&result);
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_clear_object (&result);
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}

static void
unknown_create_can_be_cancelled (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  GAsyncResult *pending = NULL;

  /* A provider without reconcile support cannot resolve this outcome. */
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_conference_provider_complete_create (f->provider, FALSE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN);
  g_clear_object (&result);

  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_true (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  g_clear_object (&result);

  /* Cancelling forgets the unknown outcome instead of leaving it stuck. */
  gcal_conference_manager_cancel_operation_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}
/* A cancelled unknown create whose provider can look for the meeting looks
 * first: a meeting it finds is removed, not forgotten as an orphan. */
static void
unknown_create_cancel_removes_found_meeting (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  GAsyncResult *pending = NULL;
  gcal_test_conference_provider_set_capabilities (f->provider, GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE);
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_conference_provider_complete_create (f->provider, FALSE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN);
  g_clear_object (&result);

  gcal_conference_manager_cancel_operation_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_autoptr (GcalConferenceRequest) asked = gcal_test_conference_provider_dup_reconcile_request (f->provider);
  g_assert_nonnull (asked);
  g_assert_cmpstr (asked->operation_uuid, ==, op->uuid);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}

/* When the look itself fails the outcome stays unknown: nothing is deleted and
 * the operation stays pending instead of being forgotten. */
static void
unknown_create_cancel_keeps_unresolved_lookup (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  GAsyncResult *pending = NULL;
  gcal_test_conference_provider_set_capabilities (f->provider, GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE);
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_conference_provider_complete_create (f->provider, FALSE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_clear_object (&result);

  gcal_test_conference_provider_fail_reconcile_once_with_refusal (f->provider, GCAL_CONFERENCE_ERROR_REMOTE_FAILURE, GCAL_CONFERENCE_REFUSAL_NONE);
  gcal_conference_manager_cancel_operation_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
  g_clear_object (&result);

  /* Asked again, the provider finds the meeting and it is removed. */
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
}

static void
journal_failure_prevents_next_side_effect (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  sqlite3 *db;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "CREATE TRIGGER fail_journal BEFORE UPDATE ON operations BEGIN SELECT RAISE(ABORT,'failure'); END", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  gcal_test_conference_provider_complete_create (f->provider, TRUE);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_nonnull (error);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}

static void
invited_event_cannot_host (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  ICalComponent *component = e_cal_component_get_icalcomponent (gcal_event_get_component (f->event));
  ICalProperty *organizer = i_cal_property_new_organizer ("mailto:other@example.org");
  i_cal_component_add_property (component, organizer);
  g_object_unref (organizer);
  GcalEvent *with_organizer = gcal_event_new_from_event (f->event);
  g_set_object (&f->event, with_organizer);
  g_object_unref (with_organizer);
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  gcal_test_calendar_complete_identity ("calendar@example.org");
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
}
static void
lost_save_reply_reconciles_exact_uid (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  g_autoptr (GcalConferenceResource) owned = NULL;
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  g_autofree char *ics = NULL;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  ics = i_cal_component_as_ical_string (gcal_test_calendar_transport.created_component);
  gcal_test_calendar_complete_create (NULL);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_clear_object (&result);
  g_clear_object (&f->manager);
  g_clear_object (&f->store);
  f->store = gcal_conference_store_new (file, NULL);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GListStore *live_calendars = G_LIST_STORE (gcal_manager_get_calendars_model (f->calendar_manager));
  g_list_store_remove_all (live_calendars);
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 1);
  g_clear_object (&result);
  for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (f->calendars)); i++)
    {
      g_autoptr (GcalCalendar) calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), i);
      g_list_store_append (live_calendars, calendar);
    }
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  g_assert_cmpstr (gcal_test_calendar_transport.last_lookup_uid, ==, "requested-event@example.org");
  gcal_test_calendar_complete_lookup (ics);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}

static void
remote_update_with_calendar_failure_stays_pending (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_assert_true (gcal_conference_event_apply (f->event, seed->resource, NULL));
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->event);
  g_autoptr (GDateTime) new_start = g_date_time_add_hours (gcal_event_get_date_start (edited), 1);
  g_autoptr (GDateTime) new_end = g_date_time_add_hours (gcal_event_get_date_end (edited), 1);
  gcal_event_set_date_start (edited, new_start);
  gcal_event_set_date_end (edited, new_end);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  gcal_conference_manager_save_async (f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 1);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_update (FALSE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_nonnull (op->before_ics);
  g_assert_nonnull (op->desired_ics);
  g_assert_cmpstr (op->before_ics, !=, op->desired_ics);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}

static void
cleanup_checks_exact_owner (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_free (seed->resource->owner_issuer);
  seed->resource->owner_issuer = g_strdup ("old-tenant");
  g_assert_true (gcal_conference_store_commit_saved (f->store, seed, NULL));
  seed->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
}
static void
non_revocable_resource_is_explicit (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_true (gcal_conference_operation_get_retained_space (op));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
occurrence_removal_preserves_series_resource (Fixture *f, gconstpointer unused)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  g_clear_object (&f->event);
  f->event = gcal_event_new (f->target, component, NULL);
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (component));
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
}

static void
replacement_saves_before_old_cleanup (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_assert_true (gcal_conference_event_apply (f->event, seed->resource, NULL));
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->event);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_autoptr (GcalConferenceConnection) replacement = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "host-two", "issuer", "other@example.net", "Other host", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, replacement, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:source", gcal_conference_connection_get_uuid (replacement), TRUE, NULL));
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (replacement), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  gcal_conference_manager_save_async (f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  gcal_test_calendar_complete_update (TRUE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_cmpstr (owned->connection_uuid, ==, gcal_conference_connection_get_uuid (replacement));
}
static void
ordinary_occurrence_edit_keeps_series_conference (Fixture *f, gconstpointer unused)
{
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  g_clear_object (&f->event);
  f->event = gcal_event_new (f->target, component, NULL);
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_assert_true (gcal_conference_event_apply (f->event, seed->resource, NULL));
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->event);
  gcal_event_set_summary (edited, "One occurrence");
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GcalConferenceOperation) op = NULL;
  gcal_conference_manager_save_async (f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_update (TRUE);
  result = await_result (&pending);
  op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
}

/* The fixture's server calendar is connected unless a test says otherwise: a
 * change to a repeating event is sent only then (#22). Only the connection
 * check of the write backend reads these here. */
static gboolean calendar_online = TRUE, calendar_connected = TRUE;
static guint refreshes, refresh_callbacks;
gboolean __wrap_e_client_is_online (EClient *client);
gboolean __wrap_e_client_is_online (EClient *client) { return calendar_online; }
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source);
ESourceConnectionStatus __wrap_e_source_get_connection_status (ESource *source)
{
  return calendar_connected ? E_SOURCE_CONNECTION_STATUS_CONNECTED : E_SOURCE_CONNECTION_STATUS_DISCONNECTED;
}
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data);
void __wrap_e_client_refresh (EClient *client, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  refreshes++;
  /* An online-only write waits for a connection (#49): connecting fails
   * here, so it is refused as before. The #24 check asks without one. */
  if (callback)
    {
      refresh_callbacks++;
      g_autoptr (GTask) task = g_task_new (client, cancel, callback, data);
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND, "Fixture cannot connect");
    }
}
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error);
gboolean __wrap_e_client_refresh_finish (EClient *client, GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean (G_TASK (result), error);
}

/* #24: rescheduling a repeating event whose owned room the provider can
 * reschedule. The calendar write that follows the room's update is online
 * only (#22), so the room is not touched unless that write can be sent now.
 * @data: 0, CalDAV offline; 1, CalDAV online but not connected (refused the
 * same way, and EDS is asked to connect); 2, CalDAV connected (room updated,
 * then the event written); 3, a local calendar offline (as 2); 4, as 0
 * through the one save path, which says why, as for #22. */
static void
room_schedule_waits_for_connection (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (
      "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\n"
      "DTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->target), E_SOURCE_EXTENSION_CALENDAR),
                                     mode == 3 ? "local" : "caldav");
  g_clear_object (&f->event);
  f->event = gcal_event_new (f->target, component, NULL);
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_assert_true (gcal_conference_event_apply (f->event, seed->resource, NULL));
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->event);
  g_autoptr (GDateTime) new_start = g_date_time_add_hours (gcal_event_get_date_start (edited), 1);
  g_autoptr (GDateTime) new_end = g_date_time_add_hours (gcal_event_get_date_end (edited), 1);
  gcal_event_set_date_start (edited, new_start);
  gcal_event_set_date_end (edited, new_end);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  calendar_online = mode == 1 || mode == 2; calendar_connected = mode == 2; refreshes = refresh_callbacks = 0;
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  if (mode == 4)
    gcal_event_save_async (f->calendar_manager, f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  else
    gcal_conference_manager_save_async (f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  if (mode <= 1 || mode == 4)
    {
      /* Refused up front: the room is untouched and the save already ended. */
      g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 0);
      g_assert_nonnull (pending);
      result = await_result (&pending);
      if (mode == 4)
        {
          gboolean committed = TRUE;
          g_assert_null (gcal_event_save_finish (result, &committed, &error));
          g_assert_false (committed);
          g_assert_error (error, GCAL_EVENT_SAVE_ERROR, GCAL_EVENT_SAVE_ERROR_OFFLINE);
          g_assert_cmpstr (error->message, ==, "This change to all meetings in this series was not saved: the calendar cannot reach its server right now. "
                                               "Your changes are still here. Save again once it is back online.");
        }
      else
        {
          g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
          g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NETWORK_UNREACHABLE);
        }
      g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 0);
      g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
      /* Online but not connected, EDS is asked to connect, for the next save. */
      g_assert_cmpuint (refreshes, ==, mode == 1 ? 1 : 0);
      /* The room's check is synchronous: it never waits (#49). */
      g_assert_cmpuint (refresh_callbacks, ==, 0);
    }
  else
    {
      g_assert_cmpuint (gcal_test_conference_provider_get_updates (f->provider), ==, 1);
      gcal_test_calendar_complete_lookup (before);
      drain ();
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      gcal_test_calendar_complete_update (TRUE);
      result = await_result (&pending);
      g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
      g_assert_no_error (error);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (refreshes, ==, 0);
    }
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
  g_assert_cmpstr (owned->remote_id, ==, "owned-resource");
  calendar_online = calendar_connected = TRUE;
}

static void
generated_occurrence_edit_checks_authoritative_master (Fixture *f, gconstpointer data)
{
  gboolean concurrent_change = GPOINTER_TO_INT (data);
  const char *master = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART;TZID=America/New_York:20261025T090000\r\nDTEND;TZID=America/New_York:20261025T100000\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Series\r\nSEQUENCE:3\r\nEND:VEVENT\r\n";
  GcalCalendarWriteBackend *backend = gcal_manager_get_write_backend (f->calendar_manager);
  GAsyncResult *pending_lookup = NULL;
  gcal_calendar_write_backend_lookup_async (backend, f->target, "requested-event@example.org", "20261101T140000Z", NULL, completed, &pending_lookup);
  gcal_test_calendar_complete_lookup (master);
  g_autoptr (GAsyncResult) lookup = await_result (&pending_lookup);
  ICalComponent *instance = gcal_calendar_write_backend_lookup_finish (backend, lookup, NULL);
  g_assert_nonnull (instance);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (instance);
  g_clear_object (&f->event); f->event = gcal_event_new (f->target, component, NULL);
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->event);
  gcal_event_set_summary (edited, "Updated occurrence");
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (master);
  g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
  const char *changed = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART;TZID=America/New_York:20261025T090000\r\nDTEND;TZID=America/New_York:20261025T100000\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Concurrent change\r\nSEQUENCE:4\r\nEND:VEVENT\r\n";
  gcal_test_calendar_complete_lookup (concurrent_change ? changed : master);
  if (!concurrent_change)
    {
      g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
      gcal_test_calendar_complete_update (TRUE);
    }
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) operation = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_nonnull (operation);
  g_assert_cmpint (operation->state, ==, concurrent_change ? GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION : GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, concurrent_change ? 0 : 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_assert_true (operation->preserve_ownership);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
  g_assert_cmpstr (owned->remote_id, ==, seed->resource->remote_id);
}

static void
ownership_commit_failure_keeps_server_uid (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  sqlite3 *db;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "CREATE TRIGGER fail_ownership BEFORE INSERT ON ownership BEGIN SELECT RAISE(ABORT,'failure'); END", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  gcal_test_calendar_complete_create ("actual-server-uid@example.org");
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_nonnull (error);
  g_autoptr (GcalConferenceOperation) durable = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpstr (durable->saved_event_uid, ==, "actual-server-uid@example.org");
  g_assert_cmpint (durable->state, ==, GCAL_CONFERENCE_OPERATION_SAVING);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}

static void
disabled_provider_retains_retryable_cleanup (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (0);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autofree char *ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_lookup (ics);
  drain ();
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_false (op->retained_space);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  g_clear_object (&result);
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
}

static void
known_auth_rejection_can_be_retried (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_provider_fail_create_once (f->provider, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_clear_object (&result);
  g_clear_error (&error);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  gcal_test_calendar_complete_create ("after-reconnect@example.org");
  result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
}

/* Every journaled operation, as the store would read it back (#59). */
static GPtrArray *
journaled (Fixture *f)
{
  GPtrArray *operations = g_ptr_array_new_with_free_func (g_object_unref);
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT payload FROM operations ORDER BY rowid", -1, &stmt, NULL), ==, SQLITE_OK);
  while (sqlite3_step (stmt) == SQLITE_ROW)
    {
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT, (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, &error);
      g_assert_no_error (error);
      GcalConferenceOperation *operation = gcal_conference_operation_deserialize (value, &error);
      g_assert_no_error (error);
      g_ptr_array_add (operations, operation);
    }
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return operations;
}
/* #59: the check behind a confirmed refusal is journaled with the refusal's
 * own transition and returned beside its error. Nothing else differs from a
 * refusal that names none: reason, state, writes, ownership and retries. */
static void
confirmed_refusal_names_its_check (Fixture *f, gconstpointer data)
{
  GcalConferenceRefusal named = GPOINTER_TO_UINT (data);
  GcalConferenceRefusal expected = named > GCAL_CONFERENCE_REFUSAL_LAST ? GCAL_CONFERENCE_REFUSAL_UNSPECIFIED : named;
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_provider_fail_create_once_with_refusal (f->provider, GCAL_CONFERENCE_ERROR_UNSUPPORTED, named);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
  g_assert_cmpstr (error->message, ==, "Request rejected before meeting creation");
  g_assert_cmpint (gcal_conference_result_get_refusal (result, error), ==, expected);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  {
    g_autoptr (GPtrArray) owned = gcal_conference_store_list_owned (f->store, NULL);
    g_assert_nonnull (owned);
    g_assert_cmpuint (owned->len, ==, 0);
  }
  {
    g_autoptr (GPtrArray) journal = journaled (f);
    g_assert_cmpuint (journal->len, ==, 1);
    GcalConferenceOperation *op = g_ptr_array_index (journal, 0);
    g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
    g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNSUPPORTED);
    g_assert_cmpint (op->refusal, ==, expected);
    g_assert_false (op->calendar_committed);
    g_assert_null (op->resource);
  }
  /* Saving again is a new operation of the user's; it names no stale check. */
  g_clear_object (&result);
  g_clear_error (&error);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  drain ();
  gcal_test_calendar_complete_create ("after-refusal@example.org");
  result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, &error);
  g_assert_no_error (error);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpint (op->refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 2);
}
/* A check is kept only beside the refusal class it explains. */
static void
refusal_names_only_its_own_class (Fixture *f, gconstpointer data)
{
  GcalConferenceError code = GPOINTER_TO_UINT (data);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GError) probe = g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "probe");
  gcal_test_conference_provider_fail_create_once_with_refusal (f->provider, code, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, code);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, error), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_assert_cmpint (gcal_conference_result_get_refusal (result, probe), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_autoptr (GPtrArray) journal = journaled (f);
  g_assert_cmpuint (journal->len, ==, 1);
  GcalConferenceOperation *op = g_ptr_array_index (journal, 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpint (op->reason, ==, code);
  g_assert_cmpint (op->refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}
/* A save that joined the running one gets the same refusal and check. */
static void
waiting_save_gets_the_same_check (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *first = NULL;
  GAsyncResult *second = NULL;
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_test_conference_provider_fail_create_once_with_refusal (f->provider, GCAL_CONFERENCE_ERROR_INELIGIBLE, GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &first);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &second);
  gcal_test_conference_provider_complete_create (f->provider, TRUE);
  GAsyncResult *results[] = { await_result (&first), await_result (&second) };
  for (guint i = 0; i < G_N_ELEMENTS (results); i++)
    {
      g_autoptr (GError) error = NULL;
      g_assert_null (gcal_conference_manager_save_finish (f->manager, results[i], &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      g_assert_cmpint (gcal_conference_result_get_refusal (results[i], error), ==, GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC);
      g_object_unref (results[i]);
    }
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}
/* A refusal whose DONE transition is not journaled (a stale writer, a
 * failed write) returns that failure alone: no check that was never saved,
 * no write, no cleanup and no new attempt. */
static void
unjournaled_refusal_names_nothing (Fixture *f, gconstpointer data)
{
  gboolean stale = GPOINTER_TO_INT (data);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GError) probe = g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "probe");
  sqlite3 *db = NULL;
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_test_conference_provider_fail_create_once_with_refusal (f->provider, GCAL_CONFERENCE_ERROR_UNSUPPORTED, GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, stale ? "UPDATE operations SET version=version+1"
                                           : "CREATE TRIGGER fail_done BEFORE UPDATE ON operations WHEN NEW.state=8 BEGIN SELECT RAISE(ABORT,'failure'); END",
                                 NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  gcal_test_conference_provider_complete_create (f->provider, TRUE);
  result = await_result (&pending);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
  g_assert_nonnull (error);
  if (stale)
    g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  else
    g_assert_false (g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED));
  g_assert_cmpint (gcal_conference_result_get_refusal (result, probe), ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_autoptr (GPtrArray) journal = journaled (f);
  g_assert_cmpuint (journal->len, ==, 1);
  GcalConferenceOperation *op = g_ptr_array_index (journal, 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CREATING);
  g_assert_cmpint (op->refusal, ==, GCAL_CONFERENCE_REFUSAL_NONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
}

static void
reconciliation_keeps_original_timed_intent (Fixture *f, gconstpointer unused)
{
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  gcal_test_conference_provider_delay_create (f->provider);
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  g_autoptr (GAsyncResult) result = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
  gcal_test_conference_provider_complete_create (f->provider, FALSE);
  result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_clear_object (&result);
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
  g_autoptr (GcalConferenceRequest) request = gcal_test_conference_provider_dup_reconcile_request (f->provider);
  g_assert_nonnull (request);
  g_assert_nonnull (request->start);
  g_assert_nonnull (request->end);
  g_assert_true (g_date_time_equal (request->start, gcal_event_get_date_start (f->event)));
  g_assert_true (g_date_time_equal (request->end, gcal_event_get_date_end (f->event)));
  g_assert_cmpstr (request->operation_uuid, ==, op->uuid);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
}

static void
external_replacement_requires_consent_and_never_deletes (Fixture *f, gconstpointer unused)
{
  gcal_event_set_description (f->event, "User notes https://meet.google.com/abc-defg-hij");
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_autoptr (GAsyncResult) rejected = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_manager_save_finish (f->manager, rejected, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  choice.replace_external = TRUE;
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 1);
  gcal_test_calendar_complete_create ("replacement@example.org");
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_nonnull (strstr (op->desired_ics, "User notes"));
}

static void
staged_removal_only_commits_after_undo_window (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seeded = seed_owned (f);
  g_autoptr (GcalEventRemoval) undone = gcal_event_removal_new (f->calendar_manager, f->manager, f->event, GCAL_RECURRENCE_MOD_ALL);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_true (gcal_event_removal_undo (undone));
  g_assert_false (gcal_event_removal_commit (undone));
  g_autoptr (GcalEventRemoval) removal = gcal_event_removal_new (f->calendar_manager, f->manager, f->event, GCAL_RECURRENCE_MOD_ALL);
  g_assert_true (gcal_event_removal_commit (removal));
  g_assert_false (gcal_event_removal_commit (removal));
  g_assert_false (gcal_event_removal_undo (removal));
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  gcal_test_calendar_complete_remove (TRUE);
  drain ();
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
}

typedef struct
{
  Fixture *fixture;
  GcalEventRemoval *removal;
  gboolean completed;
} QuitRemoval;

static gboolean
complete_quitting_removal (gpointer data)
{
  QuitRemoval *run = data;
  Fixture *f = run->fixture;
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_remove (TRUE);
  drain ();
  run->completed = TRUE;
  return G_SOURCE_REMOVE;
}

static void
quit_with_removal (GApplication *application, QuitRemoval *run)
{
  g_assert_true (gcal_event_removal_commit (run->removal));
  gcal_event_removal_quit_application (application);
}

static void
explicit_quit_waits_for_removal (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seeded = seed_owned (f);
  g_autoptr (GcalEventRemoval) removal = gcal_event_removal_new (f->calendar_manager, f->manager, f->event, GCAL_RECURRENCE_MOD_ALL);
  g_autoptr (GApplication) application = g_application_new (NULL, G_APPLICATION_NON_UNIQUE);
  QuitRemoval run = { f, removal, FALSE };
  g_signal_connect (application, "activate", G_CALLBACK (quit_with_removal), &run);
  guint source = g_timeout_add (10, complete_quitting_removal, &run);
  g_application_run (application, 0, NULL);
  if (!run.completed)
    g_source_remove (source);
  g_assert_true (run.completed);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_assert_false (gcal_event_removal_get_cleanup_pending (removal));
  g_application_set_default (NULL);
}

static void
quit_with_staged_removal (GApplication *application, QuitRemoval *run)
{
  gcal_application_quit_when_idle (application);
}

static gboolean
commit_staged_removal (gpointer data)
{
  QuitRemoval *run = data;
  g_assert_true (gcal_event_removal_commit (run->removal));
  return complete_quitting_removal (run);
}

static gboolean
undo_staged_removal (gpointer data)
{
  QuitRemoval *run = data;
  g_assert_true (gcal_event_removal_undo (run->removal));
  run->completed = TRUE;
  return G_SOURCE_REMOVE;
}

static gboolean
discard_staged_removal (gpointer data)
{
  QuitRemoval *run = data;
  g_clear_object (&run->removal);
  run->completed = TRUE;
  return G_SOURCE_REMOVE;
}

static void
explicit_quit_waits_for_staged_removal (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) seeded = seed_owned (f);
  g_autoptr (GApplication) application = g_application_new (NULL, G_APPLICATION_NON_UNIQUE);
  QuitRemoval run = { f, gcal_event_removal_new (f->calendar_manager, f->manager, f->event, GCAL_RECURRENCE_MOD_ALL), FALSE };
  g_signal_connect (application, "activate", G_CALLBACK (quit_with_staged_removal), &run);
  guint source = g_timeout_add (10, mode == 1 ? undo_staged_removal : mode == 2 ? discard_staged_removal : commit_staged_removal, &run);
  g_application_run (application, 0, NULL);
  if (!run.completed) g_source_remove (source);
  g_assert_true (run.completed);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, mode ? 0 : 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, mode ? 0 : 1);
  g_clear_object (&run.removal);
  g_application_set_default (NULL);
}

typedef struct
{
  QuitRemoval removal;
  GApplication *application;
  gboolean other_completed;
  guint other_source;
} MixedRemoval;

static gboolean
complete_other_operation (gpointer data)
{
  MixedRemoval *run = data;
  g_assert_true (run->removal.completed);
  run->other_completed = TRUE;
  gcal_application_operation_release (run->application);
  return G_SOURCE_REMOVE;
}

static gboolean
complete_first_operation (gpointer data)
{
  MixedRemoval *run = data;
  complete_quitting_removal (&run->removal);
  run->other_source = g_idle_add (complete_other_operation, run);
  return G_SOURCE_REMOVE;
}

static void
quit_with_mixed_operations (GApplication *application, MixedRemoval *run)
{
  /* Reminder services must not keep an explicit Quit alive after writes end. */
  g_application_hold (application);
  gcal_application_operation_hold (application);
  g_assert_true (gcal_event_removal_commit (run->removal.removal));
  gcal_application_quit_when_idle (application);
}

static void
explicit_quit_waits_for_mixed_operations (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seeded = seed_owned (f);
  g_autoptr (GcalEventRemoval) removal = gcal_event_removal_new (f->calendar_manager, f->manager, f->event, GCAL_RECURRENCE_MOD_ALL);
  g_autoptr (GApplication) application = g_application_new (NULL, G_APPLICATION_NON_UNIQUE);
  MixedRemoval run = { { f, removal, FALSE }, application, FALSE, 0 };
  g_signal_connect (application, "activate", G_CALLBACK (quit_with_mixed_operations), &run);
  guint source = g_timeout_add (10, complete_first_operation, &run);
  g_application_run (application, 0, NULL);
  if (!run.removal.completed) g_source_remove (source);
  if (!run.other_completed && run.other_source) g_source_remove (run.other_source);
  g_assert_true (run.removal.completed);
  g_assert_true (run.other_completed);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_application_release (application);
  g_application_set_default (NULL);
}

static void
removal_reports_pending_cleanup (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seeded = seed_owned (f);
  g_autoptr (GcalEventRemoval) removal = gcal_event_removal_new (f->calendar_manager, f->manager, f->event, GCAL_RECURRENCE_MOD_ALL);
  g_assert_true (gcal_event_removal_commit (removal));
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  /* Losing authorization after EDS starts must keep the exact cleanup pending. */
  g_assert_true (gcal_conference_store_disconnect (f->store, gcal_conference_connection_get_uuid (f->connection), NULL));
  gcal_test_calendar_complete_remove (TRUE);
  drain ();
  g_assert_true (gcal_event_removal_get_cleanup_pending (removal));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  GListModel *pending = gcal_conference_manager_get_pending_operations (f->manager);
  g_assert_cmpuint (g_list_model_get_n_items (pending), ==, 1);
  g_autoptr (GcalConferenceOperation) operation = g_list_model_get_item (pending, 0);
  g_assert_true (operation->calendar_committed);
  g_assert_nonnull (operation->previous_resource);
  g_assert_cmpstr (operation->previous_resource->remote_id, ==, seeded->resource->remote_id);
}

static void
ready_resource_is_reused_or_cancelled (Fixture *f, gconstpointer data)
{
  gboolean cancel = GPOINTER_TO_INT (data);
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->source_uid = g_strdup ("source");
  seed->target_uid = g_strdup ("source");
  seed->event_uid = g_strdup ("requested-event@example.org");
  seed->recurrence_id = g_strdup ("");
  seed->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  seed->intent_ics = g_strdup (seed->desired_ics);
  seed->connection_uuid = g_strdup (gcal_conference_connection_get_uuid (f->connection));
  seed->account_key = g_strdup ("source:source");
  seed->choice_kind = GCAL_CONFERENCE_CHOICE_CONNECTION;
  seed->write_kind = GCAL_CALENDAR_WRITE_CREATE;
  seed->mod = GCAL_RECURRENCE_MOD_THIS_ONLY;
  seed->state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  seed->resource = gcal_conference_resource_new ("zoom", seed->connection_uuid, "host", "issuer", "original-remote-id", "https://zoom.us/j/123", NULL);
  seed->resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  g_autoptr (GAsyncResult) recovered = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_true (op->has_resume_state);
  g_assert_cmpint (op->resume_state, ==, GCAL_CONFERENCE_OPERATION_REMOTE_READY);
  g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 0);
  g_assert_true (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  if (cancel)
    gcal_conference_manager_cancel_operation_async (f->manager, op->uuid, NULL, completed, &pending);
  else
    {
      gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
      drain ();
      g_assert_cmpuint (gcal_test_calendar_transport.creates, ==, 1);
      gcal_test_calendar_complete_create ("saved-recovered@example.org");
    }
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, cancel ? 1 : 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, cancel ? 1 : 0);
  if (!cancel)
    {
      g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "saved-recovered@example.org", "", NULL, NULL);
      g_assert_cmpstr (owned->remote_id, ==, "original-remote-id");
    }
}
static void
removal_failure_never_deletes_remote (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_remove (FALSE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, &error));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  g_autoptr (GAsyncResult) retried = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, retried, NULL));
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}

/* #29 R6: a whole-series removal whose outcome is unknown, then a lookup that
 * finds nothing. EDS meta backends answer a cache miss with OBJECT_NOT_FOUND
 * when the server cannot be reached, so the miss is proof of removal only if
 * the calendar was online both when asked and when it answered. Mode 0:
 * offline throughout; 1: offline by the time it answers. Until then nothing
 * is committed and the room is kept; online, the same miss commits the
 * removal and the room is deleted. */
static void
removal_unknown_offline_miss_keeps_room (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  /* A local calendar: its miss is its own store's, so online it is proof
   * (#33; a server calendar's is not, see removal_unprovable). */
  g_autoptr (GcalCalendar) source_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source_calendar), E_SOURCE_EXTENSION_CALENDAR), "local");
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_remove (FALSE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  calendar_online = mode == 1;
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  drain ();
  calendar_online = FALSE;
  gcal_test_calendar_complete_lookup (NULL); /* OBJECT_NOT_FOUND */
  g_autoptr (GAsyncResult) offline = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, offline, NULL));
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_false (op->calendar_committed);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) kept = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (kept);
  /* Online when asked and when answered: the removal is known. */
  calendar_online = TRUE;
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  drain ();
  gcal_test_calendar_complete_lookup (NULL);
  g_autoptr (GAsyncResult) online = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, online, NULL));
  g_assert_true (op->calendar_committed);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
}

/* #33: a whole-series removal whose receipt was lost, then a lookup that
 * finds nothing while the CalDAV calendar stays online when asked and when
 * it answers. EDS's meta backend (e-cal-meta-backend.c, ecmb_get_object_sync)
 * answers a cache miss with OBJECT_NOT_FOUND after a failed server read too,
 * so the miss is no proof: nothing is committed and the room is kept, until
 * the user says what happened (#34). Mode 0: no choice, Retry changes
 * nothing. 1: "it's removed": the removal is committed and the room deleted.
 * 2: the same choice, but the event is found: it lapses, nothing commits.
 * 3: "the event still exists": the removal ends as not made, the room stays
 * recorded, nothing is looked up or deleted. */
static void
removal_unprovable (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalCalendar) source_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source_calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  calendar_online = TRUE;
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_remove (FALSE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  for (guint attempt = 0; attempt < (mode ? 1u : 2u); attempt++)
    {
      gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
      drain ();
      gcal_test_calendar_complete_lookup (NULL); /* OBJECT_NOT_FOUND, online throughout */
      g_autoptr (GAsyncResult) retried = await_result (&pending);
      g_assert_true (gcal_conference_manager_retry_finish (f->manager, retried, NULL));
      g_test_message ("Server miss (attempt %u): state=%d committed=%d", attempt, op->state, op->calendar_committed);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      g_assert_false (op->calendar_committed);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_autoptr (GcalConferenceResource) kept = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
      g_assert_nonnull (kept);
      g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, op->uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
    }
  if (!mode)
    return;
  guint lookups = gcal_test_calendar_transport.lookups;
  guint removes = gcal_test_calendar_transport.removes;
  gcal_conference_manager_resolve_outcome_async (f->manager, op->uuid,
    mode == 3 ? GCAL_CONFERENCE_OUTCOME_NOT_APPLIED : GCAL_CONFERENCE_OUTCOME_APPLIED, NULL, completed, &pending);
  if (mode != 3)
    {
      g_autoptr (GcalConferenceOperation) journaled = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_cmpuint (journaled->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
      drain ();
      gcal_test_calendar_complete_lookup (mode == 2 ? before : NULL);
    }
  g_autoptr (GAsyncResult) chosen = await_result (&pending);
  g_assert_true (gcal_conference_manager_resolve_outcome_finish (f->manager, chosen, NULL));
  g_autoptr (GcalConferenceOperation) now = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, removes);
  switch (mode)
    {
    case 1:
      g_assert_true (now->calendar_committed);
      g_assert_cmpint (now->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (now->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
      g_assert_null (owned);
      break;
    case 2:
      g_assert_false (now->calendar_committed);
      g_assert_cmpint (now->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (now->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_cmpuint (now->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
      /* Found: only keeping its meeting is offered now (#35). */
      g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, op->uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      g_assert_nonnull (owned);
      break;
    default:
      g_assert_false (now->calendar_committed);
      g_assert_cmpint (now->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (now->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
      g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      g_assert_nonnull (owned);
      g_assert_cmpstr (owned->remote_id, ==, "owned-resource");
      g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
      break;
    }
}

/* #32: a move whose receipt was lost; the destination holds the event as
 * moved, and the source lookup then finds nothing. An EDS server calendar
 * (e-cal-meta-backend.c, ecmb_get_object_sync) answers a cache miss with
 * OBJECT_NOT_FOUND after trying its server and ignoring any error doing so:
 * offline, or online with a failed GET (an HTTP 5xx), it is the same answer.
 * So from a CalDAV source the miss never proves the source copy is gone,
 * and the move stays uncommitted with the room owned by the source event.
 * Mode 0: offline throughout; 1: offline by the time it answers; 2: online
 * throughout (the failed GET), Retry online too. Mode 3: a local calendar,
 * whose miss is its own store's, online: the move is committed and the
 * ownership moves to the destination. */
static void
move_unknown_offline_source_miss (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalCalendar) source_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source_calendar), E_SOURCE_EXTENSION_CALENDAR),
                                     mode == 3 ? "local" : "caldav");
  g_autoptr (GcalConferenceOperation) owned = seed_owned (f);
  g_autofree char *moved = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->account_key = g_strdup ("source:source");
  seed->source_uid = g_strdup ("source");
  seed->target_uid = g_strdup ("destination");
  seed->event_uid = g_strdup ("requested-event@example.org");
  seed->recurrence_id = g_strdup ("");
  seed->before_ics = g_strdup (moved);
  seed->desired_ics = g_strdup (moved);
  seed->intent_ics = g_strdup (moved);
  seed->choice_kind = GCAL_CONFERENCE_CHOICE_KEEP;
  seed->write_kind = GCAL_CALENDAR_WRITE_MOVE;
  seed->mod = GCAL_RECURRENCE_MOD_ALL;
  seed->resource = gcal_conference_resource_copy (owned->resource);
  seed->previous_resource = gcal_conference_resource_copy (owned->resource);
  seed->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  seed->state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);

  GAsyncResult *pending = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  drain ();
  /* The destination holds the moved event. */
  g_assert_cmpstr (gcal_test_calendar_transport.last_lookup_uid, ==, "requested-event@example.org");
  calendar_online = mode != 0;
  gcal_test_calendar_complete_lookup (moved);
  drain ();
  calendar_online = mode >= 2;
  gcal_test_calendar_complete_lookup (NULL); /* the source: OBJECT_NOT_FOUND */
  g_autoptr (GAsyncResult) recovered = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
  g_autoptr (GcalConferenceOperation) op = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
  g_assert_nonnull (op);
  g_test_message ("Source miss (mode %u): state=%d committed=%d", mode, op->state, op->calendar_committed);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  calendar_online = TRUE;
  if (mode == 3)
    {
      g_assert_true (op->calendar_committed);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_autoptr (GcalConferenceResource) moved_owner = gcal_conference_store_lookup_owned (f->store, "destination", "requested-event@example.org", "", NULL, NULL);
      g_autoptr (GcalConferenceResource) left = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
      g_assert_nonnull (moved_owner);
      g_assert_cmpstr (moved_owner->remote_id, ==, "owned-resource");
      g_assert_null (left);
      return;
    }
  for (guint attempt = 0; attempt < 2; attempt++)
    {
      g_autoptr (GcalConferenceOperation) now = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
      g_assert_cmpint (now->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (now->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_false (now->calendar_committed);
      g_autoptr (GcalConferenceResource) at_source = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
      g_autoptr (GcalConferenceResource) at_destination = gcal_conference_store_lookup_owned (f->store, "destination", "requested-event@example.org", "", NULL, NULL);
      g_assert_nonnull (at_source);
      g_assert_null (at_destination);
      if (attempt)
        break;
      /* Retry online: the same miss is still no proof. */
      gcal_conference_manager_retry_async (f->manager, seed->uuid, NULL, completed, &pending);
      drain ();
      gcal_test_calendar_complete_lookup (moved);
      drain ();
      gcal_test_calendar_complete_lookup (NULL);
      g_autoptr (GAsyncResult) retried = await_result (&pending);
      g_assert_true (gcal_conference_manager_retry_finish (f->manager, retried, NULL));
    }
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}

/* #34: the move of #32 that a server calendar cannot prove waits for the
 * user's word in Settings. Online throughout, the destination holds the
 * moved event and the CalDAV source reports it missing. Mode 0: no choice
 * (and an UNDECIDED one) changes nothing. 1: "the original is gone": the
 * move is committed, the room recorded for the moved event. 2: the same
 * choice, but the source now finds the event: it lapses, nothing commits.
 * 3: "keep it with the original": the move ends as not made, the room stays
 * with the source event, nothing is looked up or deleted. A move that also
 * changed its room: move_unprovable_room_choice (#36). */
static void
move_unprovable_choice (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalCalendar) source_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source_calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (GcalConferenceOperation) owned = seed_owned (f);
  g_autofree char *moved = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->account_key = g_strdup ("source:source");
  seed->source_uid = g_strdup ("source");
  seed->target_uid = g_strdup ("destination");
  seed->event_uid = g_strdup ("requested-event@example.org");
  seed->recurrence_id = g_strdup ("");
  seed->before_ics = g_strdup (moved);
  seed->desired_ics = g_strdup (moved);
  seed->intent_ics = g_strdup (moved);
  seed->choice_kind = GCAL_CONFERENCE_CHOICE_KEEP;
  seed->write_kind = GCAL_CALENDAR_WRITE_MOVE;
  seed->mod = GCAL_RECURRENCE_MOD_ALL;
  seed->resource = gcal_conference_resource_copy (owned->resource);
  seed->previous_resource = gcal_conference_resource_copy (owned->resource);
  seed->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  seed->state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  calendar_online = TRUE;

  GAsyncResult *pending = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  drain ();
  gcal_test_calendar_complete_lookup (moved);
  drain ();
  gcal_test_calendar_complete_lookup (NULL);
  g_autoptr (GAsyncResult) recovered = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (waiting->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_false (waiting->calendar_committed);
  g_assert_cmpuint (waiting->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
  g_assert_cmpuint (waiting->outcome_offers, ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, seed->uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, seed->uuid));
  guint lookups = gcal_test_calendar_transport.lookups;
  guint writes = gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes;

  g_autoptr (GError) error = NULL;
  if (mode == 0)
    {
      gcal_conference_manager_resolve_outcome_async (f->manager, seed->uuid, GCAL_CONFERENCE_OUTCOME_UNDECIDED, NULL, completed, &pending);
      g_autoptr (GAsyncResult) none = await_result (&pending);
      g_assert_true (gcal_conference_manager_resolve_outcome_finish (f->manager, none, &error));
      g_assert_no_error (error);
    }
  else
    {
      GcalConferenceOutcomeChoice choice = mode == 3 ? GCAL_CONFERENCE_OUTCOME_NOT_APPLIED : GCAL_CONFERENCE_OUTCOME_APPLIED;
      gcal_conference_manager_resolve_outcome_async (f->manager, seed->uuid, choice, NULL, completed, &pending);
      if (mode != 3)
        {
          /* Journaled as the user's before anything is checked again. */
          g_autoptr (GcalConferenceOperation) journaled = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
          g_assert_cmpuint (journaled->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
          drain ();
          gcal_test_calendar_complete_lookup (moved);
          drain ();
          gcal_test_calendar_complete_lookup (mode == 2 ? moved : NULL);
        }
      g_autoptr (GAsyncResult) chosen = await_result (&pending);
      g_assert_true (gcal_conference_manager_resolve_outcome_finish (f->manager, chosen, &error));
      g_assert_no_error (error);
    }

  g_autoptr (GcalConferenceOperation) op = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
  g_autoptr (GcalConferenceResource) at_source = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) at_destination = gcal_conference_store_lookup_owned (f->store, "destination", "requested-event@example.org", "", NULL, NULL);
  g_test_message ("Choice (mode %u): state=%d committed=%d choice=%u", mode, op->state, op->calendar_committed, op->outcome_choice);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes, ==, writes);
  guint n_pending = g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager));
  switch (mode)
    {
    case 1:
      g_assert_true (op->calendar_committed);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (op->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
      g_assert_null (at_source);
      g_assert_nonnull (at_destination);
      g_assert_cmpstr (at_destination->remote_id, ==, "owned-resource");
      g_assert_cmpuint (n_pending, ==, 0);
      break;
    case 3:
      /* Ended as not made: nothing else was asked of the calendars. */
      g_assert_false (op->calendar_committed);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
      g_assert_cmpuint (op->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
      g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
      g_assert_nonnull (at_source);
      g_assert_cmpstr (at_source->remote_id, ==, "owned-resource");
      g_assert_null (at_destination);
      g_assert_cmpuint (n_pending, ==, 0);
      break;
    default:
      /* 0: nothing changed; 2: the choice lapsed over the found source,
       * which now offers keeping the meeting with it only (#35). */
      g_assert_false (op->calendar_committed);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, mode == 2 ? GCAL_CONFERENCE_ERROR_CONFLICT : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_cmpuint (op->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
      g_assert_cmpuint (op->outcome_offers, ==, mode == 0 ? GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH : GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, seed->uuid), ==, op->outcome_offers);
      if (mode != 2)
        g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
      g_assert_nonnull (at_source);
      g_assert_null (at_destination);
      g_assert_cmpuint (n_pending, ==, 1);
      break;
    }
}

/* #36: the move of #34 that also changed its room. Online throughout, the
 * destination holds the moved event and the CalDAV source reports it
 * missing. Replaced: the move swapped the original's room P for a new one
 * N; Dropped: it removed P; Added: the original had none, the move added N.
 * Mode 0: Replaced stops offering both answers. 1: "the original is gone"
 * commits the move with N and deletes P once. 2: the same choice, but the
 * source now finds the event: it lapses, nothing is deleted. 3: "keep both"
 * ends the move as not made: P stays with the original, and N is recorded
 * for the copy in one journal write, with nothing looked up, written or
 * sent. 4: the same, while another room is already recorded for the copy:
 * refused, nothing journaled. 5, 6: Dropped, either answer. 7, 8: Added,
 * either answer. 9: Replaced, the choice journaled and its lookup failing
 * before it was carried out; after a restart the next recovery commits and
 * deletes P exactly once. */
typedef enum { ROOM_REPLACED, ROOM_DROPPED, ROOM_ADDED } RoomChange;
typedef struct { Fixture *fixture; guint calls; } OwnershipChanged;
static void
ownership_changed_after_pending_removed (GcalConferenceStore *store, OwnershipChanged *observed)
{
  observed->calls++;
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (observed->fixture->manager)), ==, 0);
  g_autoptr (GcalConferenceResource) room = gcal_conference_store_lookup_owned (store, "destination", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (room);
  g_assert_cmpstr (room->remote_id, ==, "new-resource");
}
static void
move_unprovable_room_choice (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  RoomChange change = mode == 5 || mode == 6 ? ROOM_DROPPED : mode == 7 || mode == 8 ? ROOM_ADDED : ROOM_REPLACED;
  gboolean applied = mode == 1 || mode == 2 || mode == 5 || mode == 7 || mode == 9 || mode == 11;
  g_autoptr (GcalCalendar) source_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source_calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  /* Added: the original had no room, so nothing is recorded for it. */
  g_autoptr (GcalConferenceOperation) owned = change == ROOM_ADDED ? NULL :
    seed_owned_with_capabilities (f, mode == 11 ? GCAL_CONFERENCE_CAPABILITY_CREATE :
                                 GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE);
  g_autofree char *moved = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_autoptr (GcalConferenceResource) room = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer", "new-resource", "https://zoom.us/j/456", NULL);
  room->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE;
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->account_key = g_strdup ("source:source");
  seed->source_uid = g_strdup ("source");
  seed->target_uid = g_strdup ("destination");
  seed->event_uid = g_strdup ("requested-event@example.org");
  seed->recurrence_id = g_strdup ("");
  seed->before_ics = g_strdup (moved);
  seed->desired_ics = g_strdup (moved);
  seed->intent_ics = g_strdup (moved);
  seed->choice_kind = change == ROOM_DROPPED ? GCAL_CONFERENCE_CHOICE_NONE : GCAL_CONFERENCE_CHOICE_CONNECTION;
  seed->write_kind = GCAL_CALENDAR_WRITE_MOVE;
  seed->mod = GCAL_RECURRENCE_MOD_ALL;
  seed->resource = change == ROOM_DROPPED ? NULL : gcal_conference_resource_copy (room);
  seed->previous_resource = change == ROOM_ADDED ? NULL : gcal_conference_resource_copy (owned->resource);
  seed->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  seed->state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_autoptr (GcalConferenceOperation) other = NULL;
  if (mode == 4 || mode == 10)
    {
      /* Another row already records the copy: a different room conflicts;
       * the identical payload keeps its original UUID and revision. */
      other = gcal_conference_operation_new ();
      other->account_key = g_strdup ("source:source");
      other->source_uid = g_strdup ("destination");
      other->event_uid = g_strdup ("requested-event@example.org");
      other->recurrence_id = g_strdup ("");
      other->desired_ics = mode == 10
        ? g_strdup ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTART:20261130T150000Z\r\nDTEND:20261130T160000Z\r\nSUMMARY:Earlier target revision\r\nEND:VEVENT\r\n")
        : g_strdup (moved);
      other->resource = gcal_conference_resource_copy (room);
      if (mode == 4)
        {
          g_free (other->resource->remote_id);
          other->resource->remote_id = g_strdup ("other-resource");
        }
      g_assert_true (gcal_conference_store_save_operation (f->store, other, NULL));
      g_assert_true (gcal_conference_store_commit_saved (f->store, other, NULL));
      other->state = GCAL_CONFERENCE_OPERATION_DONE;
      g_assert_true (gcal_conference_store_save_operation (f->store, other, NULL));
    }
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  calendar_online = TRUE;

  GAsyncResult *pending = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  drain ();
  gcal_test_calendar_complete_lookup (moved);
  drain ();
  gcal_test_calendar_complete_lookup (NULL);
  g_autoptr (GAsyncResult) recovered = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
  g_test_message ("Changed room (mode %u): state=%d reason=%d offers=%u", mode, waiting->state, waiting->reason, waiting->outcome_offers);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (waiting->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_false (waiting->calendar_committed);
  g_assert_cmpuint (waiting->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
  g_assert_cmpuint (waiting->outcome_offers, ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, seed->uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, seed->uuid));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  if (mode == 0)
    return;
  guint lookups = gcal_test_calendar_transport.lookups;
  guint writes = gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes;
  /* Every provider call but a delete: creates, updates, reconciles. */
  guint provider_calls = gcal_test_conference_provider_get_calls (f->provider) - gcal_test_conference_provider_get_deletes (f->provider);
  OwnershipChanged observed = { f, 0 };
  if (!applied)
    g_signal_connect (f->store, "changed", G_CALLBACK (ownership_changed_after_pending_removed), &observed);
  g_autoptr (GError) error = NULL;
  gcal_conference_manager_resolve_outcome_async (f->manager, seed->uuid,
    applied ? GCAL_CONFERENCE_OUTCOME_APPLIED : GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, NULL, completed, &pending);
  if (applied)
    {
      g_autoptr (GcalConferenceOperation) journaled = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
      g_assert_cmpuint (journaled->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
      /* Nothing is deleted before the commit. */
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      drain ();
      if (mode == 9)
        {
          /* The destination cannot be read: the choice stands, untried. */
          gcal_test_calendar_fail_lookup (G_IO_ERROR, G_IO_ERROR_FAILED);
          g_autoptr (GAsyncResult) chosen = await_result (&pending);
          gcal_conference_manager_resolve_outcome_finish (f->manager, chosen, NULL);
          g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
          g_assert_cmpuint (kept->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
          g_assert_false (kept->calendar_committed);
          g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
          g_clear_object (&f->manager);
          f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
          gcal_conference_manager_add_provider (f->manager, f->provider);
          gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
          drain ();
        }
      gcal_test_calendar_complete_lookup (moved);
      drain ();
      gcal_test_calendar_complete_lookup (mode == 2 ? moved : NULL);
    }
  g_autoptr (GAsyncResult) chosen = await_result (&pending);
  gboolean resolved = mode == 9 ? gcal_conference_manager_recover_finish (f->manager, chosen, &error)
                                : gcal_conference_manager_resolve_outcome_finish (f->manager, chosen, &error);
  if (!applied)
    {
      g_signal_handlers_disconnect_by_data (f->store, &observed);
      g_assert_cmpuint (observed.calls, ==, mode == 3 || mode == 8 ? 1 : 0);
    }
  g_autoptr (GcalConferenceOperation) op = gcal_conference_store_load_operation (f->store, seed->uuid, NULL);
  g_autoptr (GcalConferenceResource) at_source = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_autofree char *revision = NULL;
  g_autoptr (GcalConferenceResource) at_destination = gcal_conference_store_lookup_owned (f->store, "destination", "requested-event@example.org", "", &revision, NULL);
  guint deletes = gcal_test_conference_provider_get_deletes (f->provider);
  g_autoptr (GcalConferenceResource) deleted = deletes ? gcal_test_conference_provider_dup_deleted_resource (f->provider) : NULL;
  guint n_pending = g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager));
  g_test_message ("Chosen (mode %u): state=%d reason=%d committed=%d deletes=%u", mode, op->state, op->reason, op->calendar_committed, deletes);
  /* No answer writes to a calendar or makes or changes a room. */
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes, ==, writes);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider) - deletes, ==, provider_calls);
  if (mode == 4)
    {
      g_assert_false (resolved);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
      g_assert_cmpuint (op->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
      g_assert_cmpuint (op->version, ==, waiting->version);
      g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, seed->uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
      g_assert_cmpuint (deletes, ==, 0);
      g_assert_nonnull (at_source);
      g_assert_cmpstr (at_source->remote_id, ==, "owned-resource");
      g_assert_nonnull (at_destination);
      g_assert_cmpstr (at_destination->remote_id, ==, "other-resource");
      g_assert_cmpuint (n_pending, ==, 1);
      return;
    }
  g_assert_no_error (error);
  g_assert_true (resolved);
  if (mode == 2)
    {
      /* Found: the choice lapsed, only keeping is offered, nothing deleted. */
      g_assert_false (op->calendar_committed);
      g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_cmpint (op->reason, ==, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_cmpuint (op->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
      g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, seed->uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      g_assert_cmpuint (deletes, ==, 0);
      g_assert_nonnull (at_source);
      g_assert_cmpstr (at_source->remote_id, ==, "owned-resource");
      g_assert_null (at_destination);
      return;
    }
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (n_pending, ==, 0);
  g_assert_cmpuint (op->outcome_choice, ==, applied ? GCAL_CONFERENCE_OUTCOME_APPLIED : GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
  g_assert_true (op->calendar_committed == applied);
  if (applied)
    {
      /* Committed with the new room; the old one, if any, deleted once. */
      g_assert_null (at_source);
      if (change == ROOM_DROPPED)
        g_assert_null (at_destination);
      else
        {
          g_assert_nonnull (at_destination);
          g_assert_cmpstr (at_destination->remote_id, ==, "new-resource");
        }
      g_assert_cmpuint (deletes, ==, change == ROOM_ADDED || mode == 11 ? 0 : 1);
      g_assert_true (op->retained_space == (mode == 11));
      if (change != ROOM_ADDED && mode != 11)
        g_assert_cmpstr (deleted->remote_id, ==, "owned-resource");
      return;
    }
  /* Kept: nothing looked up or deleted; P stays with the original, N is
   * recorded for the copy, as a commit would have recorded it. */
  g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
  g_assert_cmpuint (deletes, ==, 0);
  if (change == ROOM_ADDED)
    g_assert_null (at_source);
  else
    {
      g_assert_nonnull (at_source);
      g_assert_cmpstr (at_source->remote_id, ==, "owned-resource");
    }
  if (change == ROOM_DROPPED)
    g_assert_null (at_destination);
  else
    {
      g_assert_nonnull (at_destination);
      g_assert_cmpstr (at_destination->remote_id, ==, "new-resource");
      g_assert_cmpstr (revision, ==, mode == 10 ? other->desired_ics : seed->desired_ics);
      g_autoptr (GPtrArray) all = gcal_conference_store_list_owned (f->store, NULL);
      const char *recorded_by = NULL;
      for (guint i = 0; all && i < all->len; i++)
        {
          GcalConferenceOwned *record = g_ptr_array_index (all, i);
          if (!g_strcmp0 (record->source_uid, "destination"))
            recorded_by = record->operation_uuid;
        }
      g_assert_cmpstr (recorded_by, ==, mode == 10 ? other->uuid : seed->uuid);
    }
}

/* #35: a found copy, so the change was not (or not wholly) made, offers
 * keeping the meeting with the original only, never "it took effect".
 * Mode 0: a move whose receipt was lost, found as moved in its new calendar
 * and still found in its old one (in both calendars). 1: the same move,
 * which also changed its room (#36): keeping it keeps both rooms, the new
 * one recorded for the copy. 2: a whole-series
 * removal whose receipt was lost, its series still there. "It took effect"
 * is refused; keeping it ends the change as not made, with the ownership
 * record and the room kept, and nothing else looked up, written or
 * deleted. Then (0) the copy in the new calendar is deleted as an ordinary
 * event, which deletes no room. */
static void
found_copy_keep_choice (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr (GcalCalendar) source_calendar = g_list_model_get_item (G_LIST_MODEL (f->calendars), 0);
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (source_calendar), E_SOURCE_EXTENSION_CALENDAR), "caldav");
  g_autoptr (GcalConferenceOperation) owned = seed_owned (f);
  g_autofree char *event_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  calendar_online = TRUE;
  GAsyncResult *pending = NULL;
  g_autofree char *uuid = NULL;
  if (mode < 2)
    {
      g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
      seed->account_key = g_strdup ("source:source");
      seed->source_uid = g_strdup ("source");
      seed->target_uid = g_strdup ("destination");
      seed->event_uid = g_strdup ("requested-event@example.org");
      seed->recurrence_id = g_strdup ("");
      seed->before_ics = g_strdup (event_ics);
      seed->desired_ics = g_strdup (event_ics);
      seed->intent_ics = g_strdup (event_ics);
      seed->choice_kind = GCAL_CONFERENCE_CHOICE_KEEP;
      seed->write_kind = GCAL_CALENDAR_WRITE_MOVE;
      seed->mod = GCAL_RECURRENCE_MOD_ALL;
      seed->resource = gcal_conference_resource_copy (owned->resource);
      seed->previous_resource = gcal_conference_resource_copy (owned->resource);
      if (mode == 1)
        {
          g_free (seed->resource->remote_id);
          seed->resource->remote_id = g_strdup ("new-resource");
        }
      seed->reason = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
      seed->state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
      g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
      uuid = g_strdup (seed->uuid);
      g_clear_object (&f->manager);
      f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
      gcal_conference_manager_add_provider (f->manager, f->provider);
      gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
      drain ();
      gcal_test_calendar_complete_lookup (event_ics); /* the destination, as moved */
      drain ();
      gcal_test_calendar_complete_lookup (event_ics); /* the source: still there */
      g_autoptr (GAsyncResult) recovered = await_result (&pending);
      g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
    }
  else
    {
      gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
      gcal_test_calendar_complete_lookup (event_ics);
      drain ();
      gcal_test_calendar_complete_lookup (event_ics);
      drain ();
      gcal_test_calendar_complete_remove (FALSE);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, NULL));
      g_autoptr (GcalConferenceOperation) lost = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
      uuid = g_strdup (lost->uuid);
      gcal_conference_manager_retry_async (f->manager, uuid, NULL, completed, &pending);
      drain ();
      gcal_test_calendar_complete_lookup (event_ics); /* the series is still there */
      g_autoptr (GAsyncResult) retried = await_result (&pending);
      g_assert_true (gcal_conference_manager_retry_finish (f->manager, retried, NULL));
    }
  g_autoptr (GcalConferenceOperation) waiting = gcal_conference_store_load_operation (f->store, uuid, NULL);
  g_test_message ("Found copy (mode %u): state=%d reason=%d offers=%u", mode, waiting->state, waiting->reason, waiting->outcome_offers);
  g_assert_cmpint (waiting->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (waiting->reason, ==, mode < 2 ? GCAL_CONFERENCE_ERROR_CONFLICT : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME);
  g_assert_false (waiting->calendar_committed);
  g_assert_cmpuint (waiting->outcome_offers, ==, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, uuid), ==, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, uuid));
  guint lookups = gcal_test_calendar_transport.lookups;
  guint writes = gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes;
  g_autoptr (GError) error = NULL;

  /* "It took effect" is never accepted for a found copy. */
  gcal_conference_manager_resolve_outcome_async (f->manager, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, NULL, completed, &pending);
  g_autoptr (GAsyncResult) refused = await_result (&pending);
  g_assert_false (gcal_conference_manager_resolve_outcome_finish (f->manager, refused, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_clear_error (&error);
  g_autoptr (GcalConferenceOperation) unchanged = gcal_conference_store_load_operation (f->store, uuid, NULL);
  g_assert_cmpint (unchanged->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpuint (unchanged->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
  g_assert_cmpuint (unchanged->version, ==, waiting->version);

  gcal_conference_manager_resolve_outcome_async (f->manager, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, NULL, completed, &pending);
  g_autoptr (GAsyncResult) kept = await_result (&pending);
  gboolean resolved = gcal_conference_manager_resolve_outcome_finish (f->manager, kept, &error);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_store_load_operation (f->store, uuid, NULL);
  g_autoptr (GcalConferenceResource) at_source = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) at_destination = gcal_conference_store_lookup_owned (f->store, "destination", "requested-event@example.org", "", NULL, NULL);
  g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
  g_assert_cmpuint (gcal_test_calendar_transport.creates + gcal_test_calendar_transport.updates + gcal_test_calendar_transport.removes, ==, writes);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_nonnull (at_source);
  g_assert_cmpstr (at_source->remote_id, ==, "owned-resource");
  if (mode == 1)
    {
      /* The copy keeps its new room, recorded for it (#36). */
      g_assert_nonnull (at_destination);
      g_assert_cmpstr (at_destination->remote_id, ==, "new-resource");
    }
  else
    g_assert_null (at_destination);
  g_assert_false (op->calendar_committed);
  g_assert_no_error (error);
  g_assert_true (resolved);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (op->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  if (mode != 0)
    return;

  /* The copy in the new calendar is an ordinary event now: it can be
   * deleted, and deleting it deletes no room. */
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (event_ics);
  g_autoptr (GcalEvent) copy = gcal_event_new (destination, component, NULL);
  g_assert_nonnull (copy);
  gcal_conference_manager_remove_async (f->manager, copy, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  drain ();
  while (gcal_test_calendar_transport.lookup_task)
    {
      gcal_test_calendar_complete_lookup (event_ics);
      drain ();
    }
  gcal_test_calendar_complete_remove (TRUE);
  g_autoptr (GAsyncResult) removed = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, removed, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) still = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (still);
}

static void
whole_series_removal_from_instance_loads_master (Fixture *f, gconstpointer unused)
{
  const char *master_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nSUMMARY:Series\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) master = e_cal_component_new_from_string (master_ics);
  g_clear_object (&f->event);
  f->event = gcal_event_new (f->target, master, NULL);
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T150000Z\r\nDTEND:20261112T160000Z\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) instance = gcal_event_new (f->target, component, NULL);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, instance, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_assert_null (gcal_test_calendar_transport.last_lookup_rid);
  gcal_test_calendar_complete_lookup (master_ics);
  drain ();
  gcal_test_calendar_complete_lookup (master_ics);
  drain ();
  gcal_test_calendar_complete_lookup (master_ics);
  drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  g_assert_null (gcal_test_calendar_transport.last_remove_rid);
  gcal_test_calendar_complete_remove (TRUE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
}

static void
all_future_from_first_instance_removes_series (Fixture *f, gconstpointer unused)
{
  const char *master_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nSUMMARY:Series\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) master = e_cal_component_new_from_string (master_ics);
  g_clear_object (&f->event);
  f->event = gcal_event_new (f->target, master, NULL);
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  const char *instance_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nRECURRENCE-ID:20261105T150000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nSUMMARY:Series\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (instance_ics);
  g_autoptr (GcalEvent) instance = gcal_event_new (f->target, component, NULL);
  g_autofree char *series_ics = g_strdup_printf ("BEGIN:VCALENDAR\r\nVERSION:2.0\r\n%s%sEND:VCALENDAR\r\n", master_ics, instance_ics);
  GAsyncResult *pending = NULL;

  /* Deleting "all future events" from the first occurrence removes the series;
   * nothing earlier survives, so the series room must be revoked too. */
  gcal_conference_manager_remove_async (f->manager, instance, GCAL_RECURRENCE_MOD_THIS_AND_FUTURE, NULL, completed, &pending);
  drain ();
  /* The manager must load the master (get_object, no RID) to decide that no
   * earlier occurrence survives. The old path looked up the occurrence's whole
   * series (get_objects_for_uid) and removed only that instance. */
  g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
  g_assert_true (g_task_get_source_tag (gcal_test_calendar_transport.lookup_task) != (gpointer) e_cal_client_get_objects_for_uid);
  for (guint i = 0; i < 4 && gcal_test_calendar_transport.lookup_task; i++)
    {
      gboolean series = g_task_get_source_tag (gcal_test_calendar_transport.lookup_task) == (gpointer) e_cal_client_get_objects_for_uid;
      gcal_test_calendar_complete_lookup (series ? series_ics : master_ics);
      drain ();
    }
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  g_assert_null (gcal_test_calendar_transport.last_remove_rid);
  gcal_test_calendar_complete_remove (TRUE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
}

static void
removal_blocks_unresolved_destination_alias (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_assert_true (gcal_conference_event_apply (f->event, seed->resource, NULL));
  g_autoptr (GcalCalendar) destination = g_list_model_get_item (G_LIST_MODEL (f->calendars), 1);
  g_autoptr (GcalConferenceConnection) replacement = gcal_conference_connection_new ("a9e385ba-118a-477a-a2ac-3af877c93bfb", "zoom", "new-host", "issuer", "new@example.org", "New Host", NULL);
  g_assert_true (gcal_conference_store_put_connection (f->store, replacement, NULL));
  g_assert_true (gcal_conference_store_assign (f->store, "source:destination", gcal_conference_connection_get_uuid (replacement), TRUE, NULL));
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (replacement), FALSE };
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->event, f->event, destination, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_lookup (before);
  drain ();
  gcal_test_calendar_complete_create ("server-destination@example.org");
  drain ();
  gcal_test_calendar_complete_remove (FALSE);
  g_autoptr (GAsyncResult) saved = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, saved, NULL);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (i_cal_component_clone (gcal_test_calendar_transport.created_component));
  e_cal_component_set_uid (component, "server-destination@example.org");
  g_autoptr (GcalEvent) destination_event = gcal_event_new (destination, component, NULL);
  gcal_conference_manager_remove_async (f->manager, destination_event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_autoptr (GAsyncResult) removed = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, removed, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
}
static void
removal_blocks_related_series_operation (Fixture *f, gconstpointer data)
{
  gboolean pending_master = GPOINTER_TO_INT (data);
  g_autoptr (GcalConferenceOperation) seed = gcal_conference_operation_new ();
  seed->source_uid = g_strdup ("source");
  seed->target_uid = g_strdup ("source");
  seed->event_uid = g_strdup ("requested-event@example.org");
  seed->recurrence_id = g_strdup (pending_master ? "" : "20261112T150000Z");
  seed->state = GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN;
  seed->mod = GCAL_RECURRENCE_MOD_THIS_ONLY;
  seed->write_kind = GCAL_CALENDAR_WRITE_UPDATE;
  seed->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTART:20261112T150000Z\r\nDTEND:20261112T160000Z\r\nRECURRENCE-ID:20261112T150000Z\r\nSUMMARY:Instance\r\nEND:VEVENT\r\n");
  g_autoptr (GcalEvent) instance = gcal_event_new (f->target, component, NULL);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, pending_master ? instance : f->event,
                                        pending_master ? GCAL_RECURRENCE_MOD_THIS_ONLY : GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
}

static void
owned_cleanup_requires_exact_confirmation (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (records->len, ==, 1);
  GcalConferenceOwned *owned = g_ptr_array_index (records, 0);
  g_assert_cmpstr (owned->resource->remote_id, ==, seed->resource->remote_id);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  GAsyncResult *pending = NULL, *duplicate = NULL;
  gcal_conference_manager_cleanup_owned_async (f->manager, owned, NULL, completed, &pending);
  gcal_conference_manager_cleanup_owned_async (f->manager, owned, NULL, completed, &duplicate);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_cleanup_owned_finish (f->manager, result, NULL);
  g_assert_nonnull (op);
  g_assert_true (op->cleanup_only);
  g_assert_false (op->calendar_committed);
  g_autoptr (GcalConferenceResource) deleted = gcal_test_conference_provider_dup_deleted_resource (f->provider);
  g_assert_cmpstr (deleted->remote_id, ==, owned->resource->remote_id);
  g_assert_cmpstr (deleted->owner_subject, ==, owned->resource->owner_subject);
  g_assert_cmpstr (deleted->owner_issuer, ==, owned->resource->owner_issuer);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_clear_object (&result);
  result = await_result (&duplicate);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_manager_cleanup_owned_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_null (gcal_conference_store_lookup_owned (f->store, owned->source_uid, owned->event_uid, owned->recurrence_id, NULL, NULL));
}

static void
owned_series_cleanup_uses_exact_master (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (ECalComponent) snapshot = e_cal_component_new_from_string (seed->desired_ics);
  guint mode = GPOINTER_TO_UINT (unused);
  ICalRecurrence *rule = i_cal_recurrence_new_from_string ("FREQ=DAILY;COUNT=2");
  ICalProperty *property = i_cal_property_new_rrule (rule);
  if (mode != 2) i_cal_component_add_property (e_cal_component_get_icalcomponent (snapshot), property);
  if (mode == 3)
    {
      ICalProperty *rid = i_cal_property_new_from_string ("RECURRENCE-ID:20261109T150000Z");
      i_cal_component_add_property (e_cal_component_get_icalcomponent (snapshot), rid);
      g_object_unref (rid);
    }
  g_object_unref (property); g_object_unref (rule);
  g_free (seed->desired_ics);
  seed->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (snapshot));
  if (mode != 1) seed->resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  g_assert_true (gcal_conference_store_commit_saved (f->store, seed, NULL));
  seed->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, seed, NULL));
  g_clear_object (&f->provider);
  f->provider = gcal_test_conference_provider_new (GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  GcalConferenceOwned *owned = g_ptr_array_index (records, 0);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_cleanup_owned_async (f->manager, owned, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_cleanup_owned_finish (f->manager, result, &error);
  if (mode)
    {
      g_assert_null (op);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      g_autoptr (GcalConferenceResource) still_owned = gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL);
      g_assert_nonnull (still_owned);
      g_assert_null (gcal_test_calendar_transport.lookup_task);
      return;
    }
  g_assert_no_error (error);
  g_assert_nonnull (op);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_false (op->calendar_committed);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_autoptr (GcalConferenceResource) deleted = gcal_test_conference_provider_dup_deleted_resource (f->provider);
  g_assert_cmpstr (deleted->remote_id, ==, seed->resource->remote_id);
  g_assert_true ((deleted->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != 0);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_null (gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL));
}

static void
owned_cleanup_rejects_changed_snapshot (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  GcalConferenceOwned *owned = g_ptr_array_index (records, 0);
  switch (GPOINTER_TO_INT (data))
    {
    case 0: g_free (owned->revision); owned->revision = g_strconcat (seed->desired_ics, "\r\n", NULL); break;
    case 1: g_free (owned->resource->owner_subject); owned->resource->owner_subject = g_strdup ("other-host"); break;
    case 2: g_free (owned->account_key); owned->account_key = g_strdup ("source:other"); break;
    case 3: g_free (owned->resource->provider_id); owned->resource->provider_id = g_strdup ("meet"); break;
    case 4: g_free (owned->recurrence_id); owned->recurrence_id = g_strdup ("20261109T120000Z"); break;
    case 5:
      {
        g_autoptr (ECalComponent) component = e_cal_component_new_from_string (owned->revision);
        i_cal_component_add_property (e_cal_component_get_icalcomponent (component), i_cal_property_new_rrule (i_cal_recurrence_new_from_string ("FREQ=DAILY;COUNT=2")));
        g_free (owned->revision);
        owned->revision = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (component));
        break;
      }
    }
  GAsyncResult *pending = NULL;
  gcal_conference_manager_cleanup_owned_async (f->manager, owned, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_manager_cleanup_owned_finish (f->manager, result, &error));
  g_assert_nonnull (error);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
  g_autoptr (GcalConferenceResource) still_owned = gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL);
  g_assert_nonnull (still_owned);
}
static void
owned_cleanup_recovers_confirmed_intent (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  GcalConferenceOwned *owned = g_ptr_array_index (records, 0);
  gboolean unknown = GPOINTER_TO_INT (unused);
  g_autoptr (GcalConferenceProvider) disabled = gcal_test_conference_provider_new (unknown ? GCAL_CONFERENCE_CAPABILITY_DELETE : 0);
  if (unknown) gcal_test_conference_provider_fail_delete_once (disabled);
  gcal_conference_manager_add_provider (f->manager, disabled);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_cleanup_owned_async (f->manager, owned, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_cleanup_owned_finish (f->manager, result, NULL);
  g_assert_true (op->cleanup_only);
  g_assert_false (op->calendar_committed);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING);
  g_autoptr (GcalConferenceResource) still_owned = gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL);
  g_assert_nonnull (still_owned);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (disabled), ==, unknown ? 1 : 0);
  g_clear_object (&f->manager);
  g_clear_object (&f->store);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  g_clear_object (&result);
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_null (gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL));
  g_autoptr (GcalConferenceOperation) persisted = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_true (persisted->cleanup_only);
  g_assert_false (persisted->calendar_committed);
  g_assert_cmpint (persisted->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
}

static void
cleanup_journal_backward_compatible (void)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source"); op->event_uid = g_strdup ("event"); op->recurrence_id = g_strdup ("");
  g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
  GVariantDict dict;
  g_variant_dict_init (&dict, value);
  g_variant_dict_remove (&dict, "cleanup_only");
  g_autoptr (GVariant) old = g_variant_ref_sink (g_variant_dict_end (&dict));
  g_autoptr (GcalConferenceOperation) loaded = gcal_conference_operation_deserialize (old, NULL);
  g_assert_nonnull (loaded);
  g_assert_false (loaded->cleanup_only);
  g_variant_dict_init (&dict, old);
  g_variant_dict_insert (&dict, "cleanup_only", "b", TRUE);
  g_autoptr (GVariant) invalid = g_variant_ref_sink (g_variant_dict_end (&dict));
  g_autoptr (GError) error = NULL;
  g_assert_null (gcal_conference_operation_deserialize (invalid, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
}

/* #34: the user's word on an unprovable change survives a reload, and a
 * journal that claims one where it cannot be (not a move or removal, a
 * choice without the stop, an unknown choice) is a storage error. */
static void
journal_outcome_choice (void)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source"); op->event_uid = g_strdup ("event"); op->recurrence_id = g_strdup ("");
  op->write_kind = GCAL_CALENDAR_WRITE_MOVE;
  op->outcome_offers = GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
  op->outcome_choice = GCAL_CONFERENCE_OUTCOME_NOT_APPLIED;
  g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
  g_autoptr (GcalConferenceOperation) loaded = gcal_conference_operation_deserialize (value, NULL);
  g_assert_nonnull (loaded);
  g_assert_cmpuint (loaded->outcome_offers, ==, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
  g_assert_cmpuint (loaded->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED);
  const struct { gint kind; guint offers; guint choice; } invalid[] = {
    { GCAL_CALENDAR_WRITE_UPDATE, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH, GCAL_CONFERENCE_OUTCOME_UNDECIDED },
    { GCAL_CALENDAR_WRITE_MOVE, 0, GCAL_CONFERENCE_OUTCOME_APPLIED },
    { GCAL_CALENDAR_WRITE_MOVE, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH, 3 },
    /* #35: a found copy never journals "it took effect". */
    { GCAL_CALENDAR_WRITE_MOVE, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED), GCAL_CONFERENCE_OUTCOME_APPLIED },
    { GCAL_CALENDAR_WRITE_MOVE, 1u << 5, GCAL_CONFERENCE_OUTCOME_UNDECIDED },
  };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      GVariantDict dict;
      g_autoptr (GError) error = NULL;
      g_variant_dict_init (&dict, value);
      g_variant_dict_insert (&dict, "write_kind", "u", invalid[i].kind);
      g_variant_dict_insert (&dict, "outcome_offers", "u", invalid[i].offers);
      g_variant_dict_insert (&dict, "outcome_choice", "u", invalid[i].choice);
      g_autoptr (GVariant) bad = g_variant_ref_sink (g_variant_dict_end (&dict));
      g_assert_null (gcal_conference_operation_deserialize (bad, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
    }
  /* A journal from before #35 (#34, #33) says outcome_unprovable: both. */
  GVariantDict legacy;
  g_variant_dict_init (&legacy, value);
  g_variant_dict_remove (&legacy, "outcome_offers");
  g_variant_dict_insert (&legacy, "outcome_unprovable", "b", TRUE);
  g_variant_dict_insert (&legacy, "outcome_choice", "u", GCAL_CONFERENCE_OUTCOME_APPLIED);
  g_autoptr (GVariant) old = g_variant_ref_sink (g_variant_dict_end (&legacy));
  g_autoptr (GcalConferenceOperation) migrated = gcal_conference_operation_deserialize (old, NULL);
  g_assert_nonnull (migrated);
  g_assert_cmpuint (migrated->outcome_offers, ==, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
  g_assert_cmpuint (migrated->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
  g_autoptr (GVariant) rewritten = gcal_conference_operation_serialize (migrated);
  g_autoptr (GVariant) legacy_field = g_variant_lookup_value (rewritten, "outcome_unprovable", NULL);
  g_assert_null (legacy_field);
}

static void
journal_rejects_out_of_range_enums (void)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  g_autoptr (GVariant) value = NULL;
  g_autoptr (GVariant) invalid = NULL;
  g_autoptr (GError) error = NULL;
  GVariantDict dict;

  op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup ("event");
  op->recurrence_id = g_strdup ("");
  value = gcal_conference_operation_serialize (op);

  g_variant_dict_init (&dict, value);
  g_variant_dict_insert (&dict, "mod", "u", 99);
  g_variant_dict_insert (&dict, "write_kind", "u", 7);
  invalid = g_variant_ref_sink (g_variant_dict_end (&dict));

  /* Corrupt enums must be a storage error, not reach the calendar backend. */
  g_assert_null (gcal_conference_operation_deserialize (invalid, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
}
static void
owned_cleanup_commit_is_atomic (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GPtrArray) records = gcal_conference_store_list_owned (f->store, NULL);
  GcalConferenceOwned *owned = g_ptr_array_index (records, 0);
  sqlite3 *database = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &database), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (database, "CREATE TRIGGER reject_cleanup_commit BEFORE UPDATE ON operations WHEN NEW.state=8 BEGIN SELECT RAISE(FAIL,'test failure'); END", NULL, NULL, NULL), ==, SQLITE_OK);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_cleanup_owned_async (f->manager, owned, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_cleanup_owned_finish (f->manager, result, NULL);
  g_assert_nonnull (op);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_false (op->calendar_committed);
  g_autoptr (GcalConferenceResource) still_owned = gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL);
  g_assert_nonnull (still_owned);
  g_autoptr (GcalConferenceOperation) persisted = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpint (persisted->state, !=, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpint (sqlite3_exec (database, "DROP TRIGGER reject_cleanup_commit", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (database);
  g_clear_object (&result);
  gcal_conference_manager_retry_async (f->manager, op->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
  g_assert_null (gcal_conference_store_lookup_owned (f->store, "source", seed->event_uid, "", NULL, NULL));
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
}

static void
notes_save_migrates_exact_owned_legacy_block (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *legacy = "Agenda & notes https://meet.google.com/abc-defg-hij\n\n[Calendar video conference]\nZoom\nhttps://zoom.us/j/123\n[/Calendar video conference]";
  gcal_event_set_description (f->event, legacy);
#ifdef HAVE_ICAL_CONFERENCE
  icalcomponent *native = i_cal_object_get_native (I_CAL_OBJECT (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event))));
  icalcomponent_add_property (native, icalproperty_new_conference (mode == 1 ? "https://zoom.us/j/999" : "https://zoom.us/j/123"));
#endif
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GcalEvent) edited = gcal_event_new_from_event (f->event);
  g_autofree char *edited_notes = g_strconcat (legacy, "\n\nNew notes.", NULL);
  gcal_event_set_description (edited, mode == 2 ? "[Calendar video conference]\nEdited content" : edited_notes);
  g_autofree char *original_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  GcalConferenceChoice choice = { GCAL_CONFERENCE_CHOICE_KEEP, NULL, FALSE };
  GAsyncResult *pending = NULL;
  gcal_conference_manager_save_async (f->manager, f->event, edited, f->target, &choice, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  GListModel *operations = gcal_conference_manager_get_pending_operations (f->manager);
  if (mode)
    {
      g_assert_cmpuint (g_list_model_get_n_items (operations), ==, 0);
      g_assert_null (gcal_test_calendar_transport.lookup_task);
      g_autoptr (GAsyncResult) result = await_result (&pending);
      g_autoptr (GError) error = NULL;
      g_assert_null (gcal_conference_manager_save_finish (f->manager, result, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
      return;
    }
  g_assert_cmpuint (g_list_model_get_n_items (operations), ==, 1);
  g_autoptr (GcalConferenceOperation) staged = g_list_model_get_item (operations, 0);
  g_autoptr (ECalComponent) desired = e_cal_component_new_from_string (staged->desired_ics);
  GSList *texts = e_cal_component_get_descriptions (desired);
  const char *description = e_cal_component_text_get_value (texts->data);
  g_assert_null (strstr (description, "[Calendar video conference]"));
  g_assert_nonnull (strstr (description, "Join Zoom meeting\nhttps://zoom.us/j/123"));
  g_assert_nonnull (strstr (description, "Agenda & notes https://meet.google.com/abc-defg-hij"));
  g_assert_nonnull (strstr (description, "New notes."));
  g_slist_free_full (texts, (GDestroyNotify) e_cal_component_text_free);
  g_autoptr (ECalComponent) before_component = e_cal_component_new_from_string (staged->before_ics);
  g_autoptr (GcalEvent) before_event = gcal_event_new (f->target, before_component, NULL);
  g_assert_true (gcal_event_strings_equal (f->event, before_event));
  g_assert_true (gcal_event_schedule_equal (f->event, before_event));
  g_autofree char *before_uri = gcal_conference_event_dup_join_uri (before_event);
  g_assert_cmpstr (before_uri, ==, seed->resource->join_uri);
  g_assert_cmpstr (gcal_event_get_description (f->event), ==, legacy);
  g_assert_cmpstr (gcal_event_get_description (edited), ==, edited_notes);
  gcal_test_calendar_complete_lookup (original_ics); drain ();
  gcal_test_calendar_complete_lookup (original_ics); drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 1);
  gcal_test_calendar_complete_update (TRUE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GcalConferenceOperation) saved = gcal_conference_manager_save_finish (f->manager, result, NULL);
  g_assert_nonnull (saved);
  g_assert_cmpint (saved->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
}

static void
failed_future_edit_requires_explicit_cancel_before_delete (Fixture *f, gconstpointer data)
{
  guint unsafe = GPOINTER_TO_UINT (data);
  const char *master_ics = "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=3\r\nSUMMARY:Series\r\nEND:VEVENT\r\n";
  g_autoptr (ECalComponent) master = e_cal_component_new_from_string (master_ics);
  g_clear_object (&f->event);
  f->event = gcal_event_new (f->target, master, NULL);
  g_autoptr (GcalConferenceOperation) owner = seed_owned (f);
  g_autoptr (GcalConferenceOperation) failed = gcal_conference_operation_new ();
  failed->source_uid = g_strdup ("source"); failed->target_uid = g_strdup ("source");
  failed->event_uid = g_strdup (owner->event_uid); failed->recurrence_id = g_strdup ("20261112T150000Z");
  failed->account_key = g_strdup ("source:source");
  failed->before_ics = g_strdup ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T150000Z\r\nDTEND:20261112T160000Z\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  failed->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T160000Z\r\nDTEND:20261112T170000Z\r\nSUMMARY:Series\r\nEND:VEVENT\r\n");
  failed->mod = GCAL_RECURRENCE_MOD_THIS_AND_FUTURE;
  failed->write_kind = GCAL_CALENDAR_WRITE_UPDATE;
  failed->preserve_ownership = TRUE;
  failed->state = GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION;
  failed->reason = GCAL_CONFERENCE_ERROR_CONFLICT;
  failed->has_resume_state = TRUE;
  failed->resume_state = unsafe == 2 ? GCAL_CONFERENCE_OPERATION_SAVING : GCAL_CONFERENCE_OPERATION_PREPARED;
  failed->remote_update_attempted = unsafe == 1;
  g_assert_true (gcal_conference_store_save_operation (f->store, failed, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_null (gcal_test_calendar_transport.lookup_task);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_autoptr (GcalConferenceOperation) unchanged = gcal_conference_store_load_operation (f->store, failed->uuid, NULL);
  g_assert_cmpint (unchanged->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_false (unchanged->cancel_requested); /* Delete never discards a failed edit. */
  g_assert_cmpint (gcal_conference_manager_can_cancel_operation (f->manager, failed->uuid), ==, !unsafe);
  g_clear_object (&result); g_clear_error (&error);
  gcal_conference_manager_cancel_operation_async (f->manager, failed->uuid, NULL, completed, &pending);
  result = await_result (&pending);
  gboolean cancelled = gcal_conference_manager_retry_finish (f->manager, result, &error);
  if (unsafe)
    {
      g_assert_false (cancelled);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_null (gcal_test_calendar_transport.lookup_task);
      g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      g_autoptr (GcalConferenceOperation) protected = gcal_conference_store_load_operation (f->store, failed->uuid, NULL);
      g_assert_cmpint (protected->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
      g_assert_false (protected->cancel_requested);
      return;
    }
  g_assert_true (cancelled); g_assert_no_error (error);
  g_autoptr (GcalConferenceOperation) discarded = gcal_conference_store_load_operation (f->store, failed->uuid, NULL);
  g_assert_cmpint (discarded->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_false (discarded->calendar_committed);
  g_assert_true (discarded->preserve_ownership);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.updates, ==, 0);
  g_assert_cmpuint (gcal_test_conference_provider_get_calls (f->provider), ==, 0);
  g_autoptr (GcalConferenceResource) still_owned = gcal_conference_store_lookup_owned (f->store, "source", owner->event_uid, "", NULL, NULL);
  g_assert_nonnull (still_owned);
  g_assert_cmpstr (still_owned->remote_id, ==, owner->resource->remote_id);
  g_clear_object (&result);
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (master_ics); drain ();
  gcal_test_calendar_complete_lookup (master_ics); drain ();
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  gcal_test_calendar_complete_remove (TRUE);
  result = await_result (&pending);
  g_assert_true (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
}

/* #38: a weekly series of four from Nov 5, 15:00 UTC; its meeting is the
 * one seed_owned records for the series (RECURRENCE-ID ""). */
#define SERIES_MASTER(rule) \
  "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART:20261105T150000Z\r\n" \
  "DTEND:20261105T160000Z\r\n" rule "SUMMARY:Series\r\nEND:VEVENT\r\n"
#define SERIES_WEEKLY SERIES_MASTER ("RRULE:FREQ=WEEKLY;COUNT=4\r\n")
static void
use_backend (Fixture *f, const char *name)
{
  e_source_backend_set_backend_name (e_source_get_extension (gcal_calendar_get_source (f->target), E_SOURCE_EXTENSION_CALENDAR), name);
  calendar_online = calendar_connected = TRUE;
}
/* The occurrence at @rid, as Calendar opens it from the series. */
static GcalEvent *
series_occurrence (Fixture *f, const char *rid)
{
  GcalCalendarWriteBackend *backend = gcal_manager_get_write_backend (f->calendar_manager);
  GAsyncResult *pending = NULL;
  gcal_calendar_write_backend_lookup_async (backend, f->target, "requested-event@example.org", rid, NULL, completed, &pending);
  gcal_test_calendar_complete_lookup (SERIES_WEEKLY);
  g_autoptr (GAsyncResult) lookup = await_result (&pending);
  ICalComponent *instance = gcal_calendar_write_backend_lookup_finish (backend, lookup, NULL);
  g_assert_nonnull (instance);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_icalcomponent (instance);
  return gcal_event_new (f->target, component, NULL);
}
/* Removes @event with @mod, the calendar holding @stored, and loses the
 * receipt: the removal waits, not committed (SAVE_UNKNOWN). */
static GcalConferenceOperation *
lose_removal (Fixture *f, GcalEvent *event, GcalRecurrenceModType mod, const char *stored)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, event, mod, NULL, completed, &pending);
  drain ();
  while (gcal_test_calendar_transport.lookup_task)
    {
      gcal_test_calendar_complete_lookup (stored);
      drain ();
    }
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  gcal_test_calendar_complete_remove (FALSE);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, result, NULL));
  GcalConferenceOperation *op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_assert_false (op->calendar_committed);
  return op;
}
/* Answers the read recovery asks for: the whole series (@series; NULL: the
 * calendar has none), or a read that fails. */
static void
answer_series_read (const char *series, gboolean fails)
{
  drain ();
  g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
  g_assert_true (g_task_get_source_tag (gcal_test_calendar_transport.lookup_task) == (gpointer) e_cal_client_get_objects_for_uid);
  if (fails)
    gcal_test_calendar_fail_lookup (G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
  else
    gcal_test_calendar_complete_lookup (series);
}
static void
retry_reading (Fixture *f, const char *uuid, const char *series, gboolean fails)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_retry_async (f->manager, uuid, NULL, completed, &pending);
  answer_series_read (series, fails);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, result, NULL));
}
/* The user's answer. "It's gone" is journaled before the series is read
 * again (@reads), so a restart carries it out. */
static gboolean
choose_outcome (Fixture *f, const char *uuid, GcalConferenceOutcomeChoice choice, gboolean reads,
                const char *series, gboolean fails, GError **error)
{
  GAsyncResult *pending = NULL;
  gcal_conference_manager_resolve_outcome_async (f->manager, uuid, choice, NULL, completed, &pending);
  if (reads)
    {
      g_autoptr (GcalConferenceOperation) journaled = gcal_conference_store_load_operation (f->store, uuid, NULL);
      g_assert_cmpuint (journaled->outcome_choice, ==, choice);
      answer_series_read (series, fails);
    }
  g_autoptr (GAsyncResult) result = await_result (&pending);
  return gcal_conference_manager_resolve_outcome_finish (f->manager, result, error);
}
static void
assert_waiting (Fixture *f, GcalConferenceOperation *op, GcalConferenceError reason, guint offers)
{
  g_autoptr (GcalConferenceOperation) journaled = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_test_message ("Waiting: state=%d reason=%d offers=%u", journaled->state, journaled->reason, journaled->outcome_offers);
  g_assert_cmpint (journaled->state, ==, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION);
  g_assert_cmpint (journaled->reason, ==, reason);
  g_assert_false (journaled->calendar_committed);
  g_assert_cmpuint (journaled->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_UNDECIDED);
  g_assert_cmpuint (gcal_conference_manager_get_outcome_choices (f->manager, op->uuid), ==, offers);
  /* Cancel stays refused for removals: the user's answer is the way out. */
  g_assert_false (gcal_conference_manager_can_cancel_operation (f->manager, op->uuid));
}
/* Ended: nothing waits for the event or its account any more. */
static void
assert_ended (Fixture *f, const char *uuid, gboolean committed)
{
  g_autoptr (GcalConferenceOperation) journaled = gcal_conference_store_load_operation (f->store, uuid, NULL);
  g_test_message ("Ended: state=%d committed=%d", journaled->state, journaled->calendar_committed);
  g_assert_cmpint (journaled->state, ==, GCAL_CONFERENCE_OPERATION_DONE);
  g_assert_true (!!journaled->calendar_committed == !!committed);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}
/* An occurrence removal's recovery deletes no room, writes nothing more to the
 * calendar, and leaves the series' meeting recorded as it was. */
static void
assert_series_meeting_kept (Fixture *f, guint removes)
{
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, removes);
  g_assert_cmpuint (gcal_test_calendar_transport.updates + gcal_test_calendar_transport.creates, ==, 0);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_nonnull (owned);
  g_assert_cmpstr (owned->remote_id, ==, "owned-resource");
}

typedef enum
{
  OCCURRENCE_GONE_LOCAL,
  OCCURRENCE_GONE_CALDAV,
  OCCURRENCE_FUTURE_GONE,
  OCCURRENCE_STILL_THERE,
  OCCURRENCE_FUTURE_STILL_THERE,
  OCCURRENCE_SERIES_MISS_LOCAL,
  OCCURRENCE_SERIES_MISS_CALDAV,
  OCCURRENCE_APPLIED,
  OCCURRENCE_APPLIED_LAPSES,
  OCCURRENCE_NOT_APPLIED,
  OCCURRENCE_UNVERIFIABLE,
  OCCURRENCE_READ_FAILS_KEEPS_CHOICE,
  OCCURRENCE_CHOICE_AFTER_RESTART,
  OCCURRENCE_UNLOCKED_AFTER,
  OCCURRENCE_SINGLETON_LEFT,
  OCCURRENCE_SINGLETON_ELSEWHERE,
  OCCURRENCE_LEGACY_RECORD,
} OccurrenceRecovery;
static const char *const occurrence_recovery_names[] = {
  "gone-local", "gone-caldav", "future-gone", "still-there", "future-still-there", "series-miss-local",
  "series-miss-caldav", "applied", "applied-lapses", "not-applied", "unverifiable", "read-fails-keeps-choice",
  "journaled-choice-after-restart", "unlocked-after", "singleton-left", "singleton-elsewhere", "legacy-occurrence-record",
};
/* An ownership record of the occurrence at @rid itself, as Calendar kept
 * some before the series' own record (#38 Q3). */
static void
seed_occurrence_record (Fixture *f, const char *rid)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->account_key = g_strdup ("source:source");
  op->source_uid = g_strdup ("source");
  op->event_uid = g_strdup ("requested-event@example.org");
  op->recurrence_id = g_strdup (rid);
  op->desired_ics = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  op->resource = gcal_conference_resource_new ("zoom", gcal_conference_connection_get_uuid (f->connection), "host", "issuer",
                                               "occurrence-resource", "https://zoom.us/j/456", NULL);
  op->resource->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, op, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
}
/* #38: a removal of one occurrence (THIS_ONLY, Nov 12), or of it and the
 * later ones (THIS_AND_FUTURE, from Nov 19), whose receipt was lost. Recovery
 * reads the whole series. Gone from it (an EXDATE, a lower COUNT), on any
 * calendar, the removal is committed. Still there, only keeping it is
 * offered. A local calendar's miss of the whole series commits; a server's,
 * or a series that cannot be judged, offers both answers; a failed read
 * answers nothing and keeps a choice made. Whatever the path, no room is
 * deleted, the series' ownership record stays, nothing more is written, and
 * once done the event is no longer locked. */
static void
occurrence_removal_recovery (Fixture *f, gconstpointer data)
{
  OccurrenceRecovery mode = GPOINTER_TO_UINT (data);
  gboolean future = mode == OCCURRENCE_FUTURE_GONE || mode == OCCURRENCE_FUTURE_STILL_THERE;
  /* The first occurrence (Nov 5) for the series that became that one event. */
  const char *rid = future ? "20261119T150000Z" : mode == OCCURRENCE_SINGLETON_LEFT ? "20261105T150000Z" : "20261112T150000Z";
  use_backend (f, mode == OCCURRENCE_GONE_LOCAL || mode == OCCURRENCE_SERIES_MISS_LOCAL ? "local" : "caldav");
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  if (mode == OCCURRENCE_LEGACY_RECORD)
    seed_occurrence_record (f, rid);
  g_autoptr (GcalEvent) occurrence = series_occurrence (f, rid);
  g_autoptr (GcalConferenceOperation) op = lose_removal (f, occurrence, future ? GCAL_RECURRENCE_MOD_THIS_AND_FUTURE : GCAL_RECURRENCE_MOD_THIS_ONLY, SERIES_WEEKLY);
  g_autofree char *uuid = g_strdup (op->uuid);
  g_assert_cmpstr (op->recurrence_id, ==, rid);
  g_assert_true (op->preserve_ownership);
  g_assert_null (op->previous_resource);
  /* The series after the removal, as EDS leaves it. */
  const char *gone = future ? SERIES_MASTER ("RRULE:FREQ=WEEKLY;COUNT=2\r\n")
                            : SERIES_MASTER ("RRULE:FREQ=WEEKLY;COUNT=4\r\nEXDATE:20261112T150000Z\r\n");
  const char *unjudgeable = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n" SERIES_WEEKLY
    "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nRECURRENCE-ID;RANGE=THISANDFUTURE:20261126T150000Z\r\n"
    "DTSTART:20261126T170000Z\r\nDTEND:20261126T180000Z\r\nSUMMARY:Series\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
  guint removes = 1;
  g_autoptr (GError) error = NULL;
  switch (mode)
    {
    case OCCURRENCE_GONE_LOCAL:
    case OCCURRENCE_GONE_CALDAV:
    case OCCURRENCE_FUTURE_GONE:
      /* Read from the series itself, on a server calendar too. */
      retry_reading (f, uuid, gone, FALSE);
      assert_ended (f, uuid, TRUE);
      break;
    case OCCURRENCE_STILL_THERE:
    case OCCURRENCE_FUTURE_STILL_THERE:
      retry_reading (f, uuid, SERIES_WEEKLY, FALSE);
      assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      /* "It's gone" is never accepted while it is found. */
      g_assert_false (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, FALSE, NULL, FALSE, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
      g_clear_error (&error);
      g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
      assert_ended (f, uuid, FALSE);
      break;
    case OCCURRENCE_SERIES_MISS_LOCAL:
      /* EDS removed the whole series, nothing being left: a local miss. */
      retry_reading (f, uuid, NULL, FALSE);
      assert_ended (f, uuid, TRUE);
      break;
    case OCCURRENCE_SERIES_MISS_CALDAV:
      for (guint attempt = 0; attempt < 2; attempt++)
        {
          retry_reading (f, uuid, NULL, FALSE);
          assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
        }
      break;
    case OCCURRENCE_UNVERIFIABLE:
      retry_reading (f, uuid, unjudgeable, FALSE);
      assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, TRUE, unjudgeable, FALSE, NULL));
      assert_ended (f, uuid, TRUE);
      break;
    case OCCURRENCE_APPLIED:
    case OCCURRENCE_APPLIED_LAPSES:
    case OCCURRENCE_NOT_APPLIED:
    case OCCURRENCE_READ_FAILS_KEEPS_CHOICE:
    case OCCURRENCE_CHOICE_AFTER_RESTART:
      retry_reading (f, uuid, NULL, FALSE);
      assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH);
      if (mode == OCCURRENCE_NOT_APPLIED)
        {
          guint lookups = gcal_test_calendar_transport.lookups;
          g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
          g_assert_cmpuint (gcal_test_calendar_transport.lookups, ==, lookups);
          assert_ended (f, uuid, FALSE);
          break;
        }
      if (mode == OCCURRENCE_APPLIED)
        {
          g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, TRUE, NULL, FALSE, NULL));
          assert_ended (f, uuid, TRUE);
          break;
        }
      if (mode == OCCURRENCE_APPLIED_LAPSES)
        {
          /* Found after all: the choice lapses, only keeping it is offered. */
          g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, TRUE, SERIES_WEEKLY, FALSE, NULL));
          assert_waiting (f, op, GCAL_CONFERENCE_ERROR_CONFLICT, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
          g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
          assert_ended (f, uuid, FALSE);
          break;
        }
      /* The read fails: nothing is answered, and the choice is kept. */
      g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, TRUE, NULL, TRUE, NULL));
      {
        g_autoptr (GcalConferenceOperation) kept = gcal_conference_store_load_operation (f->store, uuid, NULL);
        g_assert_cmpint (kept->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
        g_assert_cmpuint (kept->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
        g_assert_false (kept->calendar_committed);
      }
      if (mode == OCCURRENCE_READ_FAILS_KEEPS_CHOICE)
        retry_reading (f, uuid, NULL, FALSE);
      else
        {
          /* A restart carries the journaled choice out under the same checks. */
          g_clear_object (&f->manager);
          f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
          gcal_conference_manager_add_provider (f->manager, f->provider);
          GAsyncResult *pending = NULL;
          gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
          answer_series_read (NULL, FALSE);
          g_autoptr (GAsyncResult) recovered = await_result (&pending);
          g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
        }
      assert_ended (f, uuid, TRUE);
      {
        g_autoptr (GcalConferenceOperation) done = gcal_conference_store_load_operation (f->store, uuid, NULL);
        g_assert_cmpuint (done->outcome_choice, ==, GCAL_CONFERENCE_OUTCOME_APPLIED);
      }
      break;
    case OCCURRENCE_UNLOCKED_AFTER:
      {
        retry_reading (f, uuid, SERIES_WEEKLY, FALSE);
        g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
        assert_ended (f, uuid, FALSE);
        /* The occurrence can be deleted again, and this time it is. */
        GAsyncResult *pending = NULL;
        gcal_conference_manager_remove_async (f->manager, occurrence, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending);
        drain ();
        g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
        while (gcal_test_calendar_transport.lookup_task)
          {
            gcal_test_calendar_complete_lookup (SERIES_WEEKLY);
            drain ();
          }
        g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 2);
        gcal_test_calendar_complete_remove (TRUE);
        g_autoptr (GAsyncResult) removed = await_result (&pending);
        g_assert_true (gcal_conference_manager_remove_finish (f->manager, removed, &error));
        g_assert_no_error (error);
        removes = 2;
        break;
      }
    case OCCURRENCE_SINGLETON_LEFT:
      /* Review M1: the series is now only its first event, the one removed,
       * which no rule makes: it is still there, so only keeping it is offered. */
      retry_reading (f, uuid, SERIES_MASTER (""), FALSE);
      assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
      g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
      assert_ended (f, uuid, FALSE);
      break;
    case OCCURRENCE_SINGLETON_ELSEWHERE:
      /* ... and when it is another event, the occurrence removed is gone. */
      retry_reading (f, uuid, SERIES_MASTER (""), FALSE);
      assert_ended (f, uuid, TRUE);
      break;
    case OCCURRENCE_LEGACY_RECORD:
      {
        /* Q3: a journal from before #38 did not keep ownership for a stored
         * occurrence, and would have dropped the occurrence's own record at
         * the commit, its room left unrecorded. Recovery keeps every record. */
        op->preserve_ownership = FALSE;
        g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
        g_clear_object (&f->manager);
        f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
        gcal_conference_manager_add_provider (f->manager, f->provider);
        GAsyncResult *pending = NULL;
        gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
        answer_series_read (SERIES_MASTER ("RRULE:FREQ=WEEKLY;COUNT=4\r\nEXDATE:20261112T150000Z\r\n"), FALSE);
        g_autoptr (GAsyncResult) recovered = await_result (&pending);
        g_assert_true (gcal_conference_manager_recover_finish (f->manager, recovered, NULL));
        assert_ended (f, uuid, TRUE);
        g_autoptr (GcalConferenceResource) record = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", rid, NULL, NULL);
        g_assert_nonnull (record);
        g_assert_cmpstr (record->remote_id, ==, "occurrence-resource");
        break;
      }
    }
  assert_series_meeting_kept (f, removes);
}

/* #38 review M2: a stored occurrence of a series in Paris, Nov 12 at 15:00
 * (14:00 UTC) moved an hour later. Its removal is journaled as EDS's string
 * of its RECURRENCE-ID, which drops the TZID. Before recovery another client
 * writes the same series again in New York (Nov 12, 09:00 is 14:00 UTC). The
 * occurrence is still there: recovery compares the instant the removal named,
 * never the journaled wall time read in the zone the calendar shows now.
 * Mode 0: THIS_ONLY, the series' master not in the calendar. 1:
 * THIS_AND_FUTURE, from the second and last occurrence of a weekly pair. */
#define PARIS_OCCURRENCE \
  "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nRECURRENCE-ID;TZID=Europe/Paris:20261112T150000\r\n" \
  "DTSTART;TZID=Europe/Paris:20261112T160000\r\nDTEND;TZID=Europe/Paris:20261112T170000\r\nSUMMARY:Series\r\nEND:VEVENT\r\n"
#define NEW_YORK_OCCURRENCE \
  "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nRECURRENCE-ID;TZID=America/New_York:20261112T090000\r\n" \
  "DTSTART;TZID=America/New_York:20261112T100000\r\nDTEND;TZID=America/New_York:20261112T110000\r\nSUMMARY:Series\r\nEND:VEVENT\r\n"
#define PARIS_MASTER \
  "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART;TZID=Europe/Paris:20261105T150000\r\n" \
  "DTEND;TZID=Europe/Paris:20261105T160000\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nSUMMARY:Series\r\nEND:VEVENT\r\n"
#define NEW_YORK_MASTER \
  "BEGIN:VEVENT\r\nUID:requested-event@example.org\r\nDTSTAMP:20261105T000000Z\r\nDTSTART;TZID=America/New_York:20261105T090000\r\n" \
  "DTEND;TZID=America/New_York:20261105T100000\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nSUMMARY:Series\r\nEND:VEVENT\r\n"
#define SERIES_SET(events) "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n" events "END:VCALENDAR\r\n"
static void
reencoded_occurrence_removal (Fixture *f, gconstpointer data)
{
  gboolean future = GPOINTER_TO_UINT (data) == 1;
  GcalRecurrenceModType mod = future ? GCAL_RECURRENCE_MOD_THIS_AND_FUTURE : GCAL_RECURRENCE_MOD_THIS_ONLY;
  const char *before = future ? SERIES_SET (PARIS_MASTER PARIS_OCCURRENCE) : PARIS_OCCURRENCE;
  const char *after = future ? SERIES_SET (NEW_YORK_MASTER NEW_YORK_OCCURRENCE) : NEW_YORK_OCCURRENCE;
  use_backend (f, "caldav");
  /* Calendar runs in Paris, so the removal finds the occurrence it names. */
  e_cal_client_set_default_timezone (gcal_calendar_get_client (f->target), i_cal_timezone_get_builtin_timezone ("Europe/Paris"));
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (ECalComponent) component = e_cal_component_new_from_string (PARIS_OCCURRENCE);
  g_autoptr (GcalEvent) occurrence = gcal_event_new (f->target, component, NULL);
  g_assert_nonnull (occurrence);
  /* Removed, the receipt lost. All future loads the master first. */
  GAsyncResult *pending = NULL;
  gcal_conference_manager_remove_async (f->manager, occurrence, mod, NULL, completed, &pending);
  drain ();
  while (gcal_test_calendar_transport.lookup_task)
    {
      gboolean set = g_task_get_source_tag (gcal_test_calendar_transport.lookup_task) == (gpointer) e_cal_client_get_objects_for_uid;
      gcal_test_calendar_complete_lookup (set || !future ? before : PARIS_MASTER);
      drain ();
    }
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  gcal_test_calendar_complete_remove (FALSE);
  g_autoptr (GAsyncResult) removed = await_result (&pending);
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, removed, NULL));
  g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (gcal_conference_manager_get_pending_operations (f->manager), 0);
  g_assert_cmpint (op->state, ==, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN);
  g_autofree char *uuid = g_strdup (op->uuid);
  /* The journal's RECURRENCE-ID names no zone. */
  g_assert_cmpstr (op->recurrence_id, ==, "20261112T150000");
  g_assert_cmpint (op->mod, ==, mod);
  retry_reading (f, uuid, after, FALSE);
  assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
  g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
  assert_ended (f, uuid, FALSE);
  assert_series_meeting_kept (f, 1);
}

/* #38 F1: a single event removed with THIS_ONLY, as the editor and the views
 * remove one, whose receipt was lost. EDS removes it whole, and it is
 * recovered as a whole removal (#33, #35): its room is deleted only after a
 * commit. Mode 0: a local calendar's miss commits. 1: a CalDAV miss offers
 * both answers; "it's gone" commits. 2: found, only keeping it is offered. */
static void
single_event_removal (Fixture *f, gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  use_backend (f, mode == 0 ? "local" : "caldav");
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autofree char *before = i_cal_component_as_ical_string (e_cal_component_get_icalcomponent (gcal_event_get_component (f->event)));
  g_autoptr (GcalConferenceOperation) op = lose_removal (f, f->event, GCAL_RECURRENCE_MOD_THIS_ONLY, before);
  g_autofree char *uuid = g_strdup (op->uuid);
  g_assert_nonnull (op->previous_resource);
  g_assert_false (op->preserve_ownership);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_retry_async (f->manager, uuid, NULL, completed, &pending);
  drain ();
  /* The event itself is looked up, as for a whole series. */
  g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
  g_assert_true (g_task_get_source_tag (gcal_test_calendar_transport.lookup_task) != (gpointer) e_cal_client_get_objects_for_uid);
  gcal_test_calendar_complete_lookup (mode == 2 ? before : NULL);
  g_autoptr (GAsyncResult) retried = await_result (&pending);
  g_assert_true (gcal_conference_manager_retry_finish (f->manager, retried, NULL));
  g_assert_cmpuint (gcal_test_calendar_transport.removes, ==, 1);
  if (mode == 0)
    {
      assert_ended (f, uuid, TRUE);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
      g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
      g_assert_null (owned);
      return;
    }
  assert_waiting (f, op, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                  mode == 1 ? GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH : GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED));
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  {
    g_autoptr (GcalConferenceResource) kept = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
    g_assert_nonnull (kept);
  }
  if (mode == 2)
    {
      g_assert_true (choose_outcome (f, uuid, GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, FALSE, NULL, FALSE, NULL));
      assert_ended (f, uuid, FALSE);
      g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
      g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
      g_assert_nonnull (owned);
      return;
    }
  gcal_conference_manager_resolve_outcome_async (f->manager, uuid, GCAL_CONFERENCE_OUTCOME_APPLIED, NULL, completed, &pending);
  drain ();
  g_assert_nonnull (gcal_test_calendar_transport.lookup_task);
  gcal_test_calendar_complete_lookup (NULL);
  g_autoptr (GAsyncResult) chosen = await_result (&pending);
  g_assert_true (gcal_conference_manager_resolve_outcome_finish (f->manager, chosen, NULL));
  assert_ended (f, uuid, TRUE);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 1);
  g_autoptr (GcalConferenceResource) owned = gcal_conference_store_lookup_owned (f->store, "source", "requested-event@example.org", "", NULL, NULL);
  g_assert_null (owned);
}

static void
cancel_ready_keep_preserves_active_meeting (Fixture *f, gconstpointer unused)
{
  g_autoptr (GcalConferenceOperation) seed = seed_owned (f);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("source");
  op->target_uid = g_strdup ("source");
  op->event_uid = g_strdup ("requested-event@example.org");
  op->recurrence_id = g_strdup ("");
  op->account_key = g_strdup ("goa:work");
  op->connection_uuid = g_strdup (gcal_conference_connection_get_uuid (f->connection));
  op->previous_resource = gcal_conference_resource_copy (seed->resource);
  op->resource = gcal_conference_resource_copy (seed->resource);
  op->state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  op->cancel_requested = TRUE;
  op->calendar_committed = FALSE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_clear_object (&f->manager);
  f->manager = gcal_conference_manager_new (f->store, f->calendar_manager, G_LIST_MODEL (f->sources), NULL);
  gcal_conference_manager_add_provider (f->manager, f->provider);
  GAsyncResult *pending = NULL;
  gcal_conference_manager_recover_async (f->manager, NULL, completed, &pending);
  g_autoptr (GAsyncResult) result = await_result (&pending);
  g_autoptr (GError) error = NULL;
  g_assert_true (gcal_conference_manager_recover_finish (f->manager, result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (gcal_test_conference_provider_get_deletes (f->provider), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (gcal_conference_manager_get_pending_operations (f->manager)), ==, 0);
}

static void
save_conflict_on_replace_external_and_running_overlap (Fixture *f, gconstpointer unused)
{
  GcalConferenceChoice first = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), FALSE };
  GcalConferenceChoice different_replace = { GCAL_CONFERENCE_CHOICE_CONNECTION, (char *) gcal_conference_connection_get_uuid (f->connection), TRUE };
  GAsyncResult *pending1 = NULL, *pending2 = NULL, *pending_rm = NULL;
  g_autoptr (GError) error = NULL;
  gcal_test_conference_provider_delay_create (f->provider);
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &first, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending1);
  drain ();
  gcal_conference_manager_save_async (f->manager, NULL, f->event, f->target, &different_replace, GCAL_RECURRENCE_MOD_THIS_ONLY, NULL, completed, &pending2);
  g_autoptr (GAsyncResult) res2 = await_result (&pending2);
  g_assert_null (gcal_conference_manager_save_finish (f->manager, res2, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  gcal_conference_manager_remove_async (f->manager, f->event, GCAL_RECURRENCE_MOD_ALL, NULL, completed, &pending_rm);
  g_autoptr (GAsyncResult) res_rm = await_result (&pending_rm);
  g_assert_false (gcal_conference_manager_remove_finish (f->manager, res_rm, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  gcal_test_conference_provider_complete_create (f->provider, TRUE);
  drain ();
  gcal_test_calendar_complete_create ("requested-event@example.org");
  g_autoptr (GAsyncResult) res1 = await_result (&pending1);
  g_autoptr (GcalConferenceOperation) op = gcal_conference_manager_save_finish (f->manager, res1, &error);
  g_assert_no_error (error);
  g_assert_nonnull (op);
}

static void
cancelled_resolve_calls_fail_before_mutation (Fixture *f, gconstpointer unused)
{
  g_autoptr (GCancellable) cancel = g_cancellable_new ();
  g_cancellable_cancel (cancel);
  GAsyncResult *pending = NULL;
  g_autoptr (GError) error = NULL;
  gcal_conference_manager_resolve_split_async (f->manager, "nonexistent", GCAL_CONFERENCE_SPLIT_UNDO, cancel, completed, &pending);
  g_autoptr (GAsyncResult) res1 = await_result (&pending);
  g_assert_false (gcal_conference_manager_resolve_split_finish (f->manager, res1, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  gcal_conference_manager_resolve_outcome_async (f->manager, "nonexistent", GCAL_CONFERENCE_OUTCOME_NOT_APPLIED, cancel, completed, &pending);
  g_autoptr (GAsyncResult) res2 = await_result (&pending);
  g_assert_false (gcal_conference_manager_resolve_outcome_finish (f->manager, res2, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static GVariant *
split_action_fixture (const char *skip, gboolean string_kind)
{
  GVariantBuilder action;
  g_variant_builder_init (&action, G_VARIANT_TYPE_VARDICT);
  if (g_strcmp0 (skip, "branch")) g_variant_builder_add (&action, "{sv}", "branch", g_variant_new_string ("future"));
  if (g_strcmp0 (skip, "kind"))
    g_variant_builder_add (&action, "{sv}", "kind",
                           string_kind ? g_variant_new_string ("create") : g_variant_new_uint32 (GCAL_CALENDAR_WRITE_CREATE));
  if (g_strcmp0 (skip, "mod")) g_variant_builder_add (&action, "{sv}", "mod", g_variant_new_uint32 (GCAL_RECURRENCE_MOD_THIS_ONLY));
  if (g_strcmp0 (skip, "uid")) g_variant_builder_add (&action, "{sv}", "uid", g_variant_new_string ("future-plan@example.org"));
  if (g_strcmp0 (skip, "rid")) g_variant_builder_add (&action, "{sv}", "rid", g_variant_new_string ("20261126T150000Z"));
  if (g_strcmp0 (skip, "before_ics"))
    g_variant_builder_add (&action, "{sv}", "before_ics", g_variant_new_string ("BEGIN:VEVENT\r\nUID:event@example.org\r\nEND:VEVENT\r\n"));
  if (g_strcmp0 (skip, "desired_ics"))
    g_variant_builder_add (&action, "{sv}", "desired_ics", g_variant_new_string ("BEGIN:VEVENT\r\nUID:future-plan@example.org\r\nEND:VEVENT\r\n"));
  if (g_strcmp0 (skip, "calendar_bound")) g_variant_builder_add (&action, "{sv}", "calendar_bound", g_variant_new_boolean (TRUE));
  return g_variant_ref_sink (g_variant_builder_end (&action));
}

static void
split_action_parses_valid (void)
{
  g_autoptr (GVariant) action = split_action_fixture (NULL, FALSE);
  g_autoptr (GError) error = NULL;
  GcalConferenceSplitAction parsed;
  g_assert_true (gcal_conference_split_action_parse (action, &parsed, &error));
  g_assert_no_error (error);
  g_assert_cmpstr (parsed.branch, ==, "future");
  g_assert_cmpuint (parsed.kind, ==, GCAL_CALENDAR_WRITE_CREATE);
  g_assert_cmpuint (parsed.mod, ==, GCAL_RECURRENCE_MOD_THIS_ONLY);
  g_assert_cmpstr (parsed.uid, ==, "future-plan@example.org");
  g_assert_cmpstr (parsed.rid, ==, "20261126T150000Z");
  g_assert_cmpstr (parsed.before_ics, ==, "BEGIN:VEVENT\r\nUID:event@example.org\r\nEND:VEVENT\r\n");
  g_assert_cmpstr (parsed.desired_ics, ==, "BEGIN:VEVENT\r\nUID:future-plan@example.org\r\nEND:VEVENT\r\n");
  g_assert_true (parsed.calendar_bound);
}

static void
split_action_rejects_missing_key (void)
{
  const char *keys[] = { "branch", "kind", "mod", "uid", "rid", "before_ics", "desired_ics", "calendar_bound" };
  for (guint i = 0; i < G_N_ELEMENTS (keys); i++)
    {
      g_autoptr (GVariant) action = split_action_fixture (keys[i], FALSE);
      g_autoptr (GError) error = NULL;
      GcalConferenceSplitAction parsed;
      g_assert_false (gcal_conference_split_action_parse (action, &parsed, &error));
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
      g_assert_null (parsed.branch);
      g_assert_null (parsed.rid);
    }
}

static void
split_action_rejects_wrong_type (void)
{
  g_autoptr (GVariant) action = split_action_fixture (NULL, TRUE);
  g_autoptr (GError) error = NULL;
  GcalConferenceSplitAction parsed;
  g_assert_false (gcal_conference_split_action_parse (action, &parsed, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_null (parsed.rid);
}

/* A dictionary of exactly eight keys, with @kind as the "kind" value and
 * @uid_key spelled in place of "uid" (to build an unknown-key case). */
static GVariant *
split_action_eight_keys (GVariant   *kind,
                         const char *uid_key)
{
  GVariantBuilder action;
  g_variant_builder_init (&action, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&action, "{sv}", "branch", g_variant_new_string ("future"));
  g_variant_builder_add (&action, "{sv}", "kind", kind);
  g_variant_builder_add (&action, "{sv}", "mod", g_variant_new_uint32 (GCAL_RECURRENCE_MOD_THIS_ONLY));
  g_variant_builder_add (&action, "{sv}", uid_key, g_variant_new_string ("future-plan@example.org"));
  g_variant_builder_add (&action, "{sv}", "rid", g_variant_new_string ("20261126T150000Z"));
  g_variant_builder_add (&action, "{sv}", "before_ics", g_variant_new_string ("BEGIN:VEVENT\r\nUID:event@example.org\r\nEND:VEVENT\r\n"));
  g_variant_builder_add (&action, "{sv}", "desired_ics", g_variant_new_string ("BEGIN:VEVENT\r\nUID:future-plan@example.org\r\nEND:VEVENT\r\n"));
  g_variant_builder_add (&action, "{sv}", "calendar_bound", g_variant_new_boolean (TRUE));
  return g_variant_ref_sink (g_variant_builder_end (&action));
}

static void
assert_split_action_zeroed (const GcalConferenceSplitAction *parsed)
{
  g_assert_null (parsed->branch);
  g_assert_null (parsed->uid);
  g_assert_null (parsed->rid);
  g_assert_null (parsed->before_ics);
  g_assert_null (parsed->desired_ics);
  g_assert_cmpuint (parsed->kind, ==, 0);
  g_assert_cmpuint (parsed->mod, ==, 0);
  g_assert_false (parsed->calendar_bound);
}

/* All eight keys, but "kind" carries a string instead of a uint32. "branch"
 * was filled before that lookup failed; a caller must still see zeros. */
static void
split_action_rejects_partial_fill_on_wrong_type (void)
{
  g_autoptr (GVariant) action = split_action_eight_keys (g_variant_new_string ("create"), "uid");
  GcalConferenceSplitAction parsed = { 0 };
  g_autoptr (GError) error = NULL;

  g_assert_false (gcal_conference_split_action_parse (action, &parsed, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  assert_split_action_zeroed (&parsed);
}

/* Eight children, but "uid" is misspelled: "branch", "kind" and "mod" are
 * filled before the missing lookup fails, and must be zeroed again. */
static void
split_action_rejects_partial_fill_on_unknown_key (void)
{
  g_autoptr (GVariant) action = split_action_eight_keys (g_variant_new_uint32 (GCAL_CALENDAR_WRITE_CREATE), "not-uid");
  GcalConferenceSplitAction parsed = { 0 };
  g_autoptr (GError) error = NULL;

  g_assert_false (gcal_conference_split_action_parse (action, &parsed, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  assert_split_action_zeroed (&parsed);
}

/* All eight keys parse, then the kind range check fails: every field was
 * filled and must be zeroed again. */
static void
split_action_rejects_partial_fill_on_kind_range (void)
{
  g_autoptr (GVariant) action = split_action_eight_keys (g_variant_new_uint32 (GCAL_CALENDAR_WRITE_REMOVE + 1), "uid");
  GcalConferenceSplitAction parsed = { 0 };
  g_autoptr (GError) error = NULL;

  g_assert_false (gcal_conference_split_action_parse (action, &parsed, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  assert_split_action_zeroed (&parsed);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conference-operation/split-action/parse-valid", split_action_parses_valid);
  g_test_add_func ("/conference-operation/split-action/parse-missing-key", split_action_rejects_missing_key);
  g_test_add_func ("/conference-operation/split-action/parse-wrong-type", split_action_rejects_wrong_type);
  g_test_add_func ("/conference-operation/split-action/parse-partial-fill-wrong-type",
                   split_action_rejects_partial_fill_on_wrong_type);
  g_test_add_func ("/conference-operation/split-action/parse-partial-fill-unknown-key",
                   split_action_rejects_partial_fill_on_unknown_key);
  g_test_add_func ("/conference-operation/split-action/parse-partial-fill-kind-range",
                   split_action_rejects_partial_fill_on_kind_range);
  g_test_add ("/conference-operation/cancel-ready-keep-preserves-active", Fixture, NULL, setup, cancel_ready_keep_preserves_active_meeting, teardown);
  g_test_add ("/conference-operation/save-conflict-replace-external-and-overlap", Fixture, NULL, setup, save_conflict_on_replace_external_and_running_overlap, teardown);
  g_test_add ("/conference-operation/cancelled-resolve-before-mutation", Fixture, NULL, setup, cancelled_resolve_calls_fail_before_mutation, teardown);
  g_test_add ("/conference-operation/generated-occurrence-native-rechecks", Fixture, NULL, setup, generated_occurrence_edit_checks_authoritative_master, teardown);
  g_test_add ("/conference-operation/generated-occurrence-concurrent-master", Fixture, GINT_TO_POINTER (TRUE), setup, generated_occurrence_edit_checks_authoritative_master, teardown);
  g_test_add_func ("/conference-journal/reopen-every-transition", journal_survives_each_transition);
  g_test_add_func ("/conference-journal/stale-writer", stale_journal_writer_is_rejected);
  g_test_add ("/conference-operation/staged-save-and-duplicate", Fixture, NULL, setup, save_is_staged_and_confirmed, teardown);
  g_test_add ("/conference-operation/single-meeting-not-series-linked", Fixture, GINT_TO_POINTER (1), setup, single_meeting_is_not_series_linked_after_save, teardown);
  g_test_add ("/conference-operation/ineligible-account", Fixture, NULL, setup, ineligible_account_does_not_create, teardown);
  g_test_add ("/conference-operation/remove-owned", Fixture, GINT_TO_POINTER (TRUE), setup, remove_waits_and_imports_are_not_owned, teardown);
  g_test_add ("/conference-operation/remove-imported", Fixture, GINT_TO_POINTER (FALSE), setup, remove_waits_and_imports_are_not_owned, teardown);
  g_test_add ("/conference-operation/late-cancel", Fixture, NULL, setup, late_create_after_cancel_is_cleaned, teardown);
  g_test_add ("/conference-operation/unknown-create", Fixture, NULL, setup, unknown_create_is_not_retried, teardown);
  g_test_add ("/conference-operation/unknown-create-cancel", Fixture, NULL, setup, unknown_create_can_be_cancelled, teardown);
  g_test_add ("/conference-operation/unknown-create-cancel-removes-found", Fixture, NULL, setup, unknown_create_cancel_removes_found_meeting, teardown);
  g_test_add ("/conference-operation/unknown-create-cancel-unresolved-lookup", Fixture, NULL, setup, unknown_create_cancel_keeps_unresolved_lookup, teardown);
  g_test_add ("/conference-operation/journal-barrier", Fixture, NULL, setup, journal_failure_prevents_next_side_effect, teardown);
  g_test_add ("/conference-operation/invited-join-only", Fixture, NULL, setup, invited_event_cannot_host, teardown);
  g_test_add ("/conference-operation/recover-lost-save", Fixture, NULL, setup, lost_save_reply_reconciles_exact_uid, teardown);
  g_test_add ("/conference-operation/partial-update", Fixture, NULL, setup, remote_update_with_calendar_failure_stays_pending, teardown);
  g_test_add ("/conference-operation/room-schedule-offline-not-sent", Fixture, GUINT_TO_POINTER (0), setup, room_schedule_waits_for_connection, teardown);
  g_test_add ("/conference-operation/room-schedule-not-connected-not-sent", Fixture, GUINT_TO_POINTER (1), setup, room_schedule_waits_for_connection, teardown);
  g_test_add ("/conference-operation/room-schedule-connected-sent", Fixture, GUINT_TO_POINTER (2), setup, room_schedule_waits_for_connection, teardown);
  g_test_add ("/conference-operation/room-schedule-local-sent", Fixture, GUINT_TO_POINTER (3), setup, room_schedule_waits_for_connection, teardown);
  g_test_add ("/conference-operation/room-schedule-offline-event-save", Fixture, GUINT_TO_POINTER (4), setup, room_schedule_waits_for_connection, teardown);
  g_test_add ("/conference-operation/exact-cleanup-owner", Fixture, NULL, setup, cleanup_checks_exact_owner, teardown);
  g_test_add ("/conference-operation/retained-space", Fixture, NULL, setup, non_revocable_resource_is_explicit, teardown);
  g_test_add ("/conference-operation/occurrence-removal", Fixture, NULL, setup, occurrence_removal_preserves_series_resource, teardown);
  g_test_add ("/conference-operation/replace-save-before-delete", Fixture, NULL, setup, replacement_saves_before_old_cleanup, teardown);
  g_test_add ("/conference-operation/ordinary-occurrence-edit", Fixture, NULL, setup, ordinary_occurrence_edit_keeps_series_conference, teardown);
  g_test_add ("/conference-operation/ownership-transaction-failure", Fixture, NULL, setup, ownership_commit_failure_keeps_server_uid, teardown);
  g_test_add ("/conference-operation/disabled-provider-cleanup", Fixture, NULL, setup, disabled_provider_retains_retryable_cleanup, teardown);
  g_test_add ("/conference-operation/known-rejected-create", Fixture, NULL, setup, known_auth_rejection_can_be_retried, teardown);
  g_test_add ("/conference-operation/refusal/named", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE), setup, confirmed_refusal_names_its_check, teardown);
  g_test_add ("/conference-operation/refusal/unnamed", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_REFUSAL_NONE), setup, confirmed_refusal_names_its_check, teardown);
  g_test_add ("/conference-operation/refusal/unknown", Fixture, GUINT_TO_POINTER (4000), setup, confirmed_refusal_names_its_check, teardown);
  g_test_add ("/conference-operation/refusal/auth-class", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_ERROR_AUTH_REQUIRED), setup, refusal_names_only_its_own_class, teardown);
  g_test_add ("/conference-operation/refusal/remote-class", Fixture, GUINT_TO_POINTER (GCAL_CONFERENCE_ERROR_REMOTE_FAILURE), setup, refusal_names_only_its_own_class, teardown);
  g_test_add ("/conference-operation/refusal/waiter", Fixture, NULL, setup, waiting_save_gets_the_same_check, teardown);
  g_test_add ("/conference-operation/refusal/stale-writer", Fixture, GINT_TO_POINTER (TRUE), setup, unjournaled_refusal_names_nothing, teardown);
  g_test_add ("/conference-operation/refusal/failed-write", Fixture, GINT_TO_POINTER (FALSE), setup, unjournaled_refusal_names_nothing, teardown);
  g_test_add ("/conference-operation/reconcile-original-times", Fixture, NULL, setup, reconciliation_keeps_original_timed_intent, teardown);
  g_test_add ("/conference-operation/external-replacement", Fixture, NULL, setup, external_replacement_requires_consent_and_never_deletes, teardown);
  g_test_add ("/conference-operation/explicit-quit-staged-removal", Fixture, NULL, setup, explicit_quit_waits_for_staged_removal, teardown);
  g_test_add ("/conference-operation/explicit-quit-staged-undo", Fixture, GINT_TO_POINTER (TRUE), setup, explicit_quit_waits_for_staged_removal, teardown);
  g_test_add ("/conference-operation/explicit-quit-staged-finalize", Fixture, GUINT_TO_POINTER (2), setup, explicit_quit_waits_for_staged_removal, teardown);
  g_test_add ("/conference-operation/explicit-quit-mixed-operations", Fixture, NULL, setup, explicit_quit_waits_for_mixed_operations, teardown);
  g_test_add ("/conference-operation/explicit-quit-removal", Fixture, NULL, setup, explicit_quit_waits_for_removal, teardown);
  g_test_add ("/conference-operation/removal-pending-cleanup", Fixture, NULL, setup, removal_reports_pending_cleanup, teardown);
  g_test_add ("/conference-operation/undo-window", Fixture, NULL, setup, staged_removal_only_commits_after_undo_window, teardown);
  g_test_add ("/conference-operation/retry-recorded-resource", Fixture, GINT_TO_POINTER (FALSE), setup, ready_resource_is_reused_or_cancelled, teardown);
  g_test_add ("/conference-operation/cancel-recorded-resource", Fixture, GINT_TO_POINTER (TRUE), setup, ready_resource_is_reused_or_cancelled, teardown);
  g_test_add ("/conference-operation/remove-failure", Fixture, NULL, setup, removal_failure_never_deletes_remote, teardown);
  g_test_add ("/conference-operation/remove-unknown-offline-miss", Fixture, GUINT_TO_POINTER (0), setup, removal_unknown_offline_miss_keeps_room, teardown);
  g_test_add ("/conference-operation/remove-unknown-offline-by-answer", Fixture, GUINT_TO_POINTER (1), setup, removal_unknown_offline_miss_keeps_room, teardown);
  g_test_add ("/conference-operation/move-unknown-offline-source-miss", Fixture, GUINT_TO_POINTER (0), setup, move_unknown_offline_source_miss, teardown);
  g_test_add ("/conference-operation/move-unknown-offline-source-by-answer", Fixture, GUINT_TO_POINTER (1), setup, move_unknown_offline_source_miss, teardown);
  g_test_add ("/conference-operation/move-unknown-online-failed-source-read", Fixture, GUINT_TO_POINTER (2), setup, move_unknown_offline_source_miss, teardown);
  g_test_add ("/conference-operation/move-unknown-local-source-miss-commits", Fixture, GUINT_TO_POINTER (3), setup, move_unknown_offline_source_miss, teardown);
  g_test_add ("/conference-operation/removal-unprovable/server-miss-no-choice", Fixture, GUINT_TO_POINTER (0), setup, removal_unprovable, teardown);
  g_test_add ("/conference-operation/removal-unprovable/removed", Fixture, GUINT_TO_POINTER (1), setup, removal_unprovable, teardown);
  g_test_add ("/conference-operation/removal-unprovable/removed-lapses", Fixture, GUINT_TO_POINTER (2), setup, removal_unprovable, teardown);
  g_test_add ("/conference-operation/removal-unprovable/still-exists", Fixture, GUINT_TO_POINTER (3), setup, removal_unprovable, teardown);
  g_test_add ("/conference-operation/found-copy/move-in-both-calendars", Fixture, GUINT_TO_POINTER (0), setup, found_copy_keep_choice, teardown);
  g_test_add ("/conference-operation/found-copy/move-changed-room-keep-both", Fixture, GUINT_TO_POINTER (1), setup, found_copy_keep_choice, teardown);
  g_test_add ("/conference-operation/found-copy/removal-series-still-there", Fixture, GUINT_TO_POINTER (2), setup, found_copy_keep_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable/no-choice", Fixture, GUINT_TO_POINTER (0), setup, move_unprovable_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable/original-gone", Fixture, GUINT_TO_POINTER (1), setup, move_unprovable_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable/original-gone-lapses", Fixture, GUINT_TO_POINTER (2), setup, move_unprovable_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable/keep-original", Fixture, GUINT_TO_POINTER (3), setup, move_unprovable_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/offered", Fixture, GUINT_TO_POINTER (0), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/replaced-original-gone", Fixture, GUINT_TO_POINTER (1), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/replaced-original-gone-lapses", Fixture, GUINT_TO_POINTER (2), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/replaced-keep-both", Fixture, GUINT_TO_POINTER (3), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/replaced-keep-both-target-taken", Fixture, GUINT_TO_POINTER (4), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/dropped-original-gone", Fixture, GUINT_TO_POINTER (5), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/dropped-keep-original", Fixture, GUINT_TO_POINTER (6), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/added-original-gone", Fixture, GUINT_TO_POINTER (7), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/added-keep-copy", Fixture, GUINT_TO_POINTER (8), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/applied-resumes-after-restart", Fixture, GUINT_TO_POINTER (9), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/replaced-keep-both-identical", Fixture, GUINT_TO_POINTER (10), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/move-unprovable-room/replaced-without-delete", Fixture, GUINT_TO_POINTER (11), setup, move_unprovable_room_choice, teardown);
  g_test_add ("/conference-operation/remove-series-from-instance", Fixture, NULL, setup, whole_series_removal_from_instance_loads_master, teardown);
  g_test_add ("/conference-operation/remove-all-future-from-first", Fixture, NULL, setup, all_future_from_first_instance_removes_series, teardown);
  g_test_add ("/conference-operation/remove-pending-destination", Fixture, NULL, setup, removal_blocks_unresolved_destination_alias, teardown);
  g_test_add ("/conference-operation/remove-pending-master", Fixture, GINT_TO_POINTER (TRUE), setup, removal_blocks_related_series_operation, teardown);
  g_test_add ("/conference-operation/remove-pending-instance", Fixture, GINT_TO_POINTER (FALSE), setup, removal_blocks_related_series_operation, teardown);
  g_test_add ("/conference-operation/owned-cleanup-confirm", Fixture, NULL, setup, owned_cleanup_requires_exact_confirmation, teardown);
  g_test_add ("/conference-operation/owned-cleanup-unknown", Fixture, GINT_TO_POINTER (TRUE), setup, owned_cleanup_recovers_confirmed_intent, teardown);
  g_test_add ("/conference-operation/owned-cleanup-recover", Fixture, NULL, setup, owned_cleanup_recovers_confirmed_intent, teardown);
  for (guint i = 0; i < 6; i++)
    {
      g_autofree char *path = g_strdup_printf ("/conference-operation/owned-cleanup-reject/%u", i);
      g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, owned_cleanup_rejects_changed_snapshot, teardown);
    }
  g_test_add_func ("/conference-journal/cleanup-backward-compatible", cleanup_journal_backward_compatible);
  g_test_add_func ("/conference-journal/rejects-out-of-range-enums", journal_rejects_out_of_range_enums);
  g_test_add_func ("/conference-journal/outcome-choice", journal_outcome_choice);
  g_test_add ("/conference-operation/owned-cleanup-atomic", Fixture, NULL, setup, owned_cleanup_commit_is_atomic, teardown);
  g_test_add ("/conference-operation/owned-series-cleanup", Fixture, NULL, setup, owned_series_cleanup_uses_exact_master, teardown);
  for (guint i = 1; i <= 3; i++)
    {
      g_autofree char *path = g_strdup_printf ("/conference-operation/owned-series-scope-reject/%u", i);
      g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, owned_series_cleanup_uses_exact_master, teardown);
    }
  g_test_add ("/conference-operation/notes-only-legacy-migration", Fixture, NULL, setup, notes_save_migrates_exact_owned_legacy_block, teardown);
  g_test_add ("/conference-operation/legacy-migration-native-conflict", Fixture, GUINT_TO_POINTER (1), setup, notes_save_migrates_exact_owned_legacy_block, teardown);
  g_test_add ("/conference-operation/legacy-migration-edited-conflict", Fixture, GUINT_TO_POINTER (2), setup, notes_save_migrates_exact_owned_legacy_block, teardown);
  g_test_add ("/conference-operation/cancel-failed-future-edit-then-delete", Fixture, NULL, setup, failed_future_edit_requires_explicit_cancel_before_delete, teardown);
  g_test_add ("/conference-operation/cannot-discard-future-edit-remote-unknown", Fixture, GUINT_TO_POINTER (1), setup, failed_future_edit_requires_explicit_cancel_before_delete, teardown);
  g_test_add ("/conference-operation/cannot-discard-future-edit-save-unknown", Fixture, GUINT_TO_POINTER (2), setup, failed_future_edit_requires_explicit_cancel_before_delete, teardown);
  for (guint i = 0; i < G_N_ELEMENTS (occurrence_recovery_names); i++)
    {
      g_autofree char *path = g_strdup_printf ("/conference-operation/occurrence-removal-recovery/%s", occurrence_recovery_names[i]);
      g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, occurrence_removal_recovery, teardown);
    }
  g_test_add ("/conference-operation/single-event-removal/local-miss-commits", Fixture, GUINT_TO_POINTER (0), setup, single_event_removal, teardown);
  g_test_add ("/conference-operation/single-event-removal/server-miss-both", Fixture, GUINT_TO_POINTER (1), setup, single_event_removal, teardown);
  g_test_add ("/conference-operation/single-event-removal/found-keep-only", Fixture, GUINT_TO_POINTER (2), setup, single_event_removal, teardown);
  g_test_add ("/conference-operation/occurrence-removal-recovery/reencoded-zone", Fixture, GUINT_TO_POINTER (0), setup, reencoded_occurrence_removal, teardown);
  g_test_add ("/conference-operation/occurrence-removal-recovery/reencoded-zone-future", Fixture, GUINT_TO_POINTER (1), setup, reencoded_occurrence_removal, teardown);
  return g_test_run ();
}
