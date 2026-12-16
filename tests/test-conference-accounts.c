/* SPDX-License-Identifier: GPL-3.0-or-later */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

#include "gcal-conference-accounts.h"
#include "gcal-conference-store.h"

/* The store must harden every handle it opens. The link wraps
 * sqlite3_open_v2 so a test can inspect the handle it kept. sqlite3_close is
 * interposed directly (no --wrap flag needed for a symbol defined by the
 * executable) so the schema-4 backup handle can be inspected while it is
 * still alive, right before the store closes it. */
static sqlite3 *last_opened;
static sqlite3 *backup_opened;
static int backup_defensive = -1;
static int backup_trusted_schema = -1;

int __real_sqlite3_open_v2 (const char *filename, sqlite3 **ppDb, int flags, const char *zVfs);

int
__wrap_sqlite3_open_v2 (const char *filename,
                        sqlite3   **ppDb,
                        int         flags,
                        const char *zVfs)
{
  int result = __real_sqlite3_open_v2 (filename, ppDb, flags, zVfs);

  if (result == SQLITE_OK)
    {
      last_opened = *ppDb;
      if (filename && strstr (filename, ".schema4-backup"))
        backup_opened = *ppDb;
    }
  return result;
}

typedef int (*sqlite3_close_fn) (sqlite3 *);
static sqlite3_close_fn real_sqlite3_close;

int
sqlite3_close (sqlite3 *db)
{
  if (!real_sqlite3_close)
    real_sqlite3_close = (sqlite3_close_fn) dlsym (RTLD_NEXT, "sqlite3_close");

  if (db && db == backup_opened)
    {
      int enabled = -1;
      sqlite3_stmt *stmt = NULL;

      backup_defensive = sqlite3_db_config (db, SQLITE_DBCONFIG_DEFENSIVE, -1, &enabled) == SQLITE_OK
        ? enabled : -1;
      if (sqlite3_prepare_v2 (db, "PRAGMA trusted_schema", -1, &stmt, NULL) == SQLITE_OK &&
          sqlite3_step (stmt) == SQLITE_ROW)
        backup_trusted_schema = sqlite3_column_int (stmt, 0);
      sqlite3_finalize (stmt);
      backup_opened = NULL;
    }

  if (real_sqlite3_close)
    return real_sqlite3_close (db);
  return sqlite3_close_v2 (db);
}

static void
exec_sql (sqlite3    *db,
          const char *sql)
{
  char *message = NULL;

  g_assert_cmpint (sqlite3_exec (db, sql, NULL, NULL, &message), ==, SQLITE_OK);
  g_assert_null (message);
  sqlite3_free (message);
}

/* Stamp a database with @version and exactly that version's tables. */
static void
stamp_database (const char *path,
                int         version)
{
  g_autofree char *stamp = g_strdup_printf ("PRAGMA user_version=%d", version);
  sqlite3 *db = NULL;

  g_assert_cmpint (sqlite3_open (path, &db), ==, SQLITE_OK);
  exec_sql (db,
    "CREATE TABLE connections(uuid TEXT PRIMARY KEY,provider TEXT NOT NULL,"
    "subject TEXT NOT NULL,issuer TEXT NOT NULL,email TEXT NOT NULL,name TEXT NOT NULL);"
    "CREATE TABLE assignments(account TEXT NOT NULL,connection TEXT NOT NULL "
    "REFERENCES connections(uuid) ON DELETE CASCADE,PRIMARY KEY(account,connection));"
    "CREATE TABLE defaults(account TEXT PRIMARY KEY,connection TEXT NOT NULL,"
    "FOREIGN KEY(account,connection) REFERENCES assignments(account,connection) ON DELETE CASCADE);");
  if (version >= 2)
    exec_sql (db,
      "CREATE TABLE operations(uuid TEXT PRIMARY KEY,source_uid TEXT NOT NULL,event_uid TEXT NOT NULL,"
      "rid TEXT NOT NULL,state INTEGER NOT NULL,version INTEGER NOT NULL,payload TEXT NOT NULL);"
      "CREATE UNIQUE INDEX active_event_operation ON operations(source_uid,event_uid,rid) WHERE state<>8;"
      "CREATE TABLE ownership(source_uid TEXT NOT NULL,event_uid TEXT NOT NULL,rid TEXT NOT NULL,"
      "operation_uuid TEXT NOT NULL,revision TEXT NOT NULL,payload TEXT NOT NULL,PRIMARY KEY(source_uid,event_uid,rid));");
  if (version >= 3)
    exec_sql (db, "CREATE TABLE disconnected(connection TEXT PRIMARY KEY REFERENCES connections(uuid));");
  if (version >= 4)
    exec_sql (db, "CREATE TABLE workstation_bindings(connection TEXT PRIMARY KEY REFERENCES connections(uuid),account TEXT NOT NULL);");
  exec_sql (db, stamp);
  g_assert_cmpint (sqlite3_close (db), ==, SQLITE_OK);
}

static int
read_user_version (const char *path)
{
  sqlite3_stmt *stmt = NULL;
  sqlite3 *db = NULL;
  int version = -1;

  if (sqlite3_open (path, &db) != SQLITE_OK)
    {
      sqlite3_close (db);
      return -1;
    }
  if (sqlite3_prepare_v2 (db, "PRAGMA user_version", -1, &stmt, NULL) == SQLITE_OK &&
      sqlite3_step (stmt) == SQLITE_ROW)
    version = sqlite3_column_int (stmt, 0);
  sqlite3_finalize (stmt);
  sqlite3_close (db);
  return version;
}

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
store_is_defensive (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-defensive-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = NULL;
  g_autoptr (GError) error = NULL;
  sqlite3_stmt *stmt = NULL;
  int enabled = 0;

  last_opened = NULL;
  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  g_assert_nonnull (store);
  g_assert_nonnull (last_opened);
  g_assert_cmpint (sqlite3_db_config (last_opened, SQLITE_DBCONFIG_DEFENSIVE, -1, &enabled), ==, SQLITE_OK);
  g_assert_cmpint (enabled, ==, 1);
  g_assert_cmpint (sqlite3_prepare_v2 (last_opened, "PRAGMA trusted_schema", -1, &stmt, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  g_assert_cmpint (sqlite3_column_int (stmt, 0), ==, 0);
  sqlite3_finalize (stmt);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (dir);
}

/* Opening a schema-4 store writes a backup through a second sqlite3 handle.
 * That handle must be hardened too; the interposed sqlite3_close samples it
 * just before it is closed. Deleting harden_handle (backup_db) would leave
 * the default (trusted_schema on) and fail this test. */
static void
store_hardens_schema4_backup_handle (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-backup-harden-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autofree char *backup = g_strconcat (path, ".schema4-backup", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = NULL;
  g_autoptr (GError) error = NULL;

  backup_opened = NULL;
  backup_defensive = -1;
  backup_trusted_schema = -1;

  stamp_database (path, 4);
  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  g_assert_nonnull (store);

  g_assert_cmpint (backup_defensive, ==, 1);
  g_assert_cmpint (backup_trusted_schema, ==, 0);

  g_clear_object (&store);
  g_unlink (backup);
  g_unlink (path);
  g_rmdir (dir);
}

static void
store_opens_every_schema_version (void)
{
  for (int version = 1; version <= 5; version++)
    {
      g_autofree char *dir = g_dir_make_tmp ("gcal-schema-XXXXXX", NULL);
      g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
      g_autofree char *backup = g_strconcat (path, ".schema4-backup", NULL);
      g_autoptr (GFile) file = g_file_new_for_path (path);
      g_autoptr (GcalConferenceStore) store = NULL;
      g_autoptr (GError) error = NULL;

      stamp_database (path, version);
      store = gcal_conference_store_new (file, &error);
      g_assert_no_error (error);
      g_assert_nonnull (store);
      g_clear_object (&store);
      g_assert_cmpint (read_user_version (path), ==, 5);
      g_unlink (backup);
      g_unlink (path);
      g_rmdir (dir);
    }
}

static void
store_rejects_shared_parent (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-shared-parent-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = NULL;
  g_autoptr (GError) error = NULL;

  g_assert_cmpint (g_chmod (dir, 0777), ==, 0);
  store = gcal_conference_store_new (file, &error);
  g_assert_null (store);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
  g_chmod (dir, 0700);
  g_rmdir (dir);
}

static void
store_accepts_private_parent (void)
{
  g_autofree char *dir = g_dir_make_tmp ("gcal-private-parent-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (dir, "connections.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GcalConferenceStore) store = NULL;
  g_autoptr (GError) error = NULL;

  g_assert_cmpint (g_chmod (dir, 0700), ==, 0);
  store = gcal_conference_store_new (file, &error);
  g_assert_no_error (error);
  g_assert_nonnull (store);
  g_clear_object (&store);
  g_unlink (path);
  g_rmdir (dir);
}

typedef struct
{
  GcalConferenceStore *store;
  guint calls;
} AccountChangeCtx;

static void
open_another_account (GListModel *model, guint position, guint removed, guint added, gpointer data)
{
  AccountChangeCtx *ctx = data;
  ctx->calls++;
  g_autoptr (GListModel) other = gcal_conference_store_list_connections (ctx->store, "goa:another", NULL);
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
  AccountChangeCtx ctx = { store, 0 };

  connection = gcal_conference_connection_new (work_id, "zoom", "host", "zoom.us", "a@example.com", "A", NULL);
  g_assert_true (gcal_conference_store_put_connection (store, connection, NULL));
  model = gcal_conference_store_list_connections (store, "goa:work", NULL);
  g_signal_connect (model, "items-changed", G_CALLBACK (open_another_account), &ctx);
  g_assert_true (gcal_conference_store_assign (store, "goa:work", work_id, TRUE, NULL));
  g_assert_cmpuint (ctx.calls, ==, 1);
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
  g_test_add_func ("/conference-accounts/store/defensive", store_is_defensive);
  g_test_add_func ("/conference-accounts/store/hardens-schema4-backup", store_hardens_schema4_backup_handle);
  g_test_add_func ("/conference-accounts/store/opens-every-schema-version", store_opens_every_schema_version);
  g_test_add_func ("/conference-accounts/store/rejects-shared-parent", store_rejects_shared_parent);
  g_test_add_func ("/conference-accounts/store/accepts-private-parent", store_accepts_private_parent);
  g_test_add_func ("/conferencing/store/reentrant-model-notification", model_change_can_open_another_account);
  g_test_add_func ("/conferencing/store/workstation-binding", workstation_binding_is_immutable);
  g_test_add_func ("/conferencing/store/symlinked-parent", store_with_symlinked_parent);
  return g_test_run ();
}
