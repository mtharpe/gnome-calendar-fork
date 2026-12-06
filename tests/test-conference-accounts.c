/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <glib/gstdio.h>
#include <sqlite3.h>

#include "gcal-conference-accounts.h"
#include "gcal-conference-store.h"

static const char *work_id = "887a2fba-60a5-4f88-91ce-c1a113f2732b";
static const char *personal_id = "a9e385ba-118a-477a-a2ac-3af877c93bfb";

static ESource *
source_new (const char *uid,
            const char *parent,
            const char *goa_id,
            gboolean    collection)
{
  ESource *source = e_source_new_with_uid (uid, NULL, NULL);

  e_source_set_display_name (source, "same@example.com");
  e_source_set_parent (source, parent);
  if (collection)
    e_source_get_extension (source, E_SOURCE_EXTENSION_COLLECTION);
  if (goa_id)
    e_source_goa_set_account_id (e_source_get_extension (source, E_SOURCE_EXTENSION_GOA), goa_id);
  return source;
}

static void
account_ancestry (void)
{
  g_autoptr (GListStore) sources = g_list_store_new (E_TYPE_SOURCE);
  g_autoptr (ESource) a = source_new ("a", NULL, "work", TRUE);
  g_autoptr (ESource) b = source_new ("b", NULL, "personal", TRUE);
  g_autoptr (ESource) nested = source_new ("nested", "a", NULL, TRUE);
  g_autoptr (ESource) calendar = source_new ("calendar", "nested", NULL, FALSE);
  g_autofree char *key = NULL;

  g_list_store_append (sources, a);
  g_list_store_append (sources, b);
  g_list_store_append (sources, nested);
  key = gcal_conference_accounts_resolve_sources (G_LIST_MODEL (sources), calendar, NULL);
  g_assert_cmpstr (key, ==, "goa:work");
}

static void
account_broken_ancestry (void)
{
  g_autoptr (GListStore) sources = g_list_store_new (E_TYPE_SOURCE);
  g_autoptr (ESource) a = source_new ("a", "b", "work", TRUE);
  g_autoptr (ESource) b = source_new ("b", "a", NULL, TRUE);
  g_autoptr (GError) error = NULL;
  g_autofree char *key = NULL;

  g_list_store_append (sources, a);
  g_list_store_append (sources, b);
  key = gcal_conference_accounts_resolve_sources (G_LIST_MODEL (sources), a, &error);
  g_assert_null (key);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_clear_error (&error);
  e_source_set_parent (a, "removed");
  key = gcal_conference_accounts_resolve_sources (G_LIST_MODEL (sources), a, &error);
  g_assert_null (key);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
}

static void
account_standalone_and_collection (void)
{
  g_autoptr (GListStore) sources = g_list_store_new (E_TYPE_SOURCE);
  g_autoptr (ESource) local = source_new ("local", NULL, NULL, FALSE);
  g_autoptr (ESource) parent = source_new ("caldav", NULL, NULL, TRUE);
  g_autoptr (ESource) child = source_new ("child", "caldav", NULL, FALSE);
  g_autofree char *key = NULL;

  key = gcal_conference_accounts_resolve_sources (G_LIST_MODEL (sources), local, NULL);
  g_assert_cmpstr (key, ==, "source:local");
  g_clear_pointer (&key, g_free);
  g_list_store_append (sources, parent);
  key = gcal_conference_accounts_resolve_sources (G_LIST_MODEL (sources), child, NULL);
  g_assert_cmpstr (key, ==, "collection:caldav");
}

static void
account_conflicting_owners (void)
{
  g_autoptr (GListStore) sources = g_list_store_new (E_TYPE_SOURCE);
  g_autoptr (ESource) parent = source_new ("parent", NULL, "other", TRUE);
  g_autoptr (ESource) child = source_new ("child", "parent", "work", TRUE);
  g_autoptr (GError) error = NULL;
  g_autofree char *key = NULL;

  g_list_store_append (sources, parent);
  key = gcal_conference_accounts_resolve_sources (G_LIST_MODEL (sources), child, &error);
  g_assert_null (key);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
}

static void
assignments_are_explicit (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-conferences-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, &error);
  g_autoptr (GcalConferenceConnection) work = NULL;
  g_autoptr (GcalConferenceConnection) personal = NULL;
  g_autoptr (GListModel) a = NULL;
  g_autoptr (GListModel) b = NULL;
  g_autofree char *default_id = NULL;
  GStatBuf statbuf;

  g_assert_no_error (error);
  work = gcal_conference_connection_new (work_id, "zoom", "host-work", "zoom.us", "different@example.com", "Work Zoom", &error);
  g_assert_no_error (error);
  personal = gcal_conference_connection_new (personal_id, "zoom", "host-personal", "zoom.us", "different@example.com", "Personal Zoom", &error);
  g_assert_no_error (error);
  g_assert_true (gcal_conference_store_put_connection (store, work, &error));
  g_assert_true (gcal_conference_store_put_connection (store, personal, &error));
  a = gcal_conference_store_list_connections (store, "goa:work", &error);
  b = gcal_conference_store_list_connections (store, "goa:personal", &error);
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 0);
  g_assert_cmpuint (g_list_model_get_n_items (b), ==, 0);

  g_assert_true (gcal_conference_store_assign (store, "goa:work", work_id, TRUE, &error));
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 1);
  g_assert_cmpuint (g_list_model_get_n_items (b), ==, 0);
  g_assert_true (gcal_conference_store_assign (store, "goa:work", personal_id, TRUE, &error));
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 2);
  g_assert_true (gcal_conference_store_set_default (store, "goa:work", work_id, &error));
  g_assert_false (gcal_conference_store_set_default (store, "goa:personal", work_id, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE);
  g_clear_error (&error);

  g_clear_object (&store);
  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  default_id = gcal_conference_store_dup_default (store, "goa:work", &error);
  g_assert_cmpstr (default_id, ==, work_id);
  g_assert_cmpint (g_stat (path, &statbuf), ==, 0);
  g_assert_cmpuint (statbuf.st_mode & 0777, ==, 0600);
  g_clear_object (&a);
  a = gcal_conference_store_list_connections (store, "goa:work", &error);
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 2);
  g_assert_true (gcal_conference_store_assign (store, "goa:work", work_id, FALSE, &error));
  g_assert_cmpuint (g_list_model_get_n_items (a), ==, 1);
  g_clear_pointer (&default_id, g_free);
  default_id = gcal_conference_store_dup_default (store, "goa:work", &error);
  g_assert_null (default_id);
  g_assert_no_error (error);
  g_clear_object (&b);
  b = gcal_conference_store_list_connections (store, "goa:work-recreated", &error);
  g_assert_cmpuint (g_list_model_get_n_items (b), ==, 0);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (dir);
}

static void
identity_cannot_be_reassigned (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-conferences-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceConnection) first = NULL;
  g_autoptr (GcalConferenceConnection) impostor = NULL;
  g_autoptr (GError) error = NULL;

  first = gcal_conference_connection_new (work_id, "zoom", "host-work", "zoom.us", "a@example.com", "A", NULL);
  impostor = gcal_conference_connection_new (work_id, "zoom", "someone-else", "zoom.us", "a@example.com", "A", NULL);
  g_assert_true (gcal_conference_store_put_connection (store, first, NULL));
  g_assert_false (gcal_conference_store_put_connection (store, impostor, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (dir);
}

static void
store_rejects_invalid_database (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-conferences-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceStore) store = NULL;
  sqlite3 *db;

  g_assert_cmpint (sqlite3_open (path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "PRAGMA user_version=99", NULL, NULL, NULL), ==, SQLITE_OK);
  sqlite3_close (db);
  store = gcal_conference_store_new (file, &error);
  g_assert_null (store);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_clear_error (&error);
  g_assert_true (g_file_set_contents (path, "not a database", -1, NULL));
  store = gcal_conference_store_new (file, &error);
  g_assert_null (store);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_unlink (path);
  g_rmdir (dir);
}

static void
open_another_account (GListModel *model, guint position, guint removed, guint added, gpointer data)
{
  g_autoptr (GListModel) other = gcal_conference_store_list_connections (data, "goa:another", NULL);
  g_assert_cmpuint (g_list_model_get_n_items (other), ==, 0);
}

static void
model_change_can_open_another_account (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-conferences-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceConnection) connection = NULL;
  g_autoptr (GListModel) model = NULL;

  connection = gcal_conference_connection_new (work_id, "zoom", "host", "zoom.us", "a@example.com", "A", NULL);
  g_assert_true (gcal_conference_store_put_connection (store, connection, NULL));
  model = gcal_conference_store_list_connections (store, "goa:work", NULL);
  g_signal_connect (model, "items-changed", G_CALLBACK (open_another_account), store);
  g_assert_true (gcal_conference_store_assign (store, "goa:work", work_id, TRUE, NULL));
  g_assert_cmpuint (g_list_model_get_n_items (model), ==, 1);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (dir);
}

static void
workstation_binding_is_immutable (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-workstation-binding-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (work_id, "meet", "111111", "https://accounts.google.com", "person@example.org", "Person", NULL);
  g_autoptr (GError) error = NULL;
  g_assert_true (gcal_conference_store_put_workstation_connection (store, connection, "goa:work", &error));
  g_assert_no_error (error);
  g_assert_false (gcal_conference_store_assign (store, "goa:other", work_id, TRUE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_clear_error (&error);
  g_assert_true (gcal_conference_store_assign (store, "goa:work", work_id, TRUE, &error));
  g_assert_false (gcal_conference_store_put_workstation_connection (store, connection, "goa:other", &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH);
  g_clear_error (&error);
  g_clear_object (&store);
  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  g_autofree char *binding = gcal_conference_store_dup_workstation_account (store, work_id, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (binding, ==, "goa:work");
  g_autoptr (GListModel) assigned = gcal_conference_store_list_connections (store, "goa:work", &error);
  g_assert_cmpuint (g_list_model_get_n_items (assigned), ==, 1);
  g_clear_object (&store);
  g_unlink (path); g_rmdir (dir);
}
static void
store_with_symlinked_parent (void)
{
  g_autofree char *directory = g_dir_make_tmp ("gcal-store-alias-XXXXXX", NULL);
  g_autofree char *physical = g_build_filename (directory, "physical", NULL);
  g_autofree char *alias = g_build_filename (directory, "home", NULL);
  g_assert_cmpint (g_mkdir (physical, 0700), ==, 0);
  g_assert_cmpint (symlink (physical, alias), ==, 0);
  g_autofree char *path = g_build_filename (alias, "conferencing.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceStore) store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  g_assert_nonnull (store);
  g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (work_id, "zoom", "host", "issuer", "person@example.org", "Person", NULL);
  g_assert_true (gcal_conference_store_put_connection (store, connection, &error));
  g_assert_no_error (error);
  g_clear_object (&store);
  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  g_autoptr (GListModel) identities = gcal_conference_store_list_all_connections (store, &error);
  g_assert_cmpuint (g_list_model_get_n_items (identities), ==, 1);
  g_clear_object (&store);
  /* Resolving a legitimate parent must not permit a symlinked database file. */
  g_autofree char *leaf = g_build_filename (alias, "linked.db", NULL);
  g_assert_cmpint (symlink (path, leaf), ==, 0);
  g_autoptr (GFile) linked = g_file_new_for_path (leaf);
  store = gcal_conference_store_new (linked, &error);
  g_assert_null (store);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_unlink (leaf); g_unlink (path); g_unlink (alias); g_rmdir (physical); g_rmdir (directory);
}
int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/conferencing/accounts/ancestry", account_ancestry);
  g_test_add_func ("/conferencing/accounts/broken-ancestry", account_broken_ancestry);
  g_test_add_func ("/conferencing/accounts/standalone-and-collection", account_standalone_and_collection);
  g_test_add_func ("/conferencing/accounts/conflicting-owners", account_conflicting_owners);
  g_test_add_func ("/conferencing/store/explicit-assignments", assignments_are_explicit);
  g_test_add_func ("/conferencing/store/immutable-identity", identity_cannot_be_reassigned);
  g_test_add_func ("/conferencing/store/invalid-database", store_rejects_invalid_database);
  g_test_add_func ("/conferencing/store/reentrant-model-notification", model_change_can_open_another_account);
  g_test_add_func ("/conferencing/store/workstation-binding", workstation_binding_is_immutable);
  g_test_add_func ("/conferencing/store/symlinked-parent", store_with_symlinked_parent);
  return g_test_run ();
}
