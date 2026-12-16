/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-conference-store.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

struct _GcalConferenceStore
{
  GObject parent_instance;

  sqlite3 *db;
  GHashTable *models;
};

G_DEFINE_FINAL_TYPE (GcalConferenceStore, gcal_conference_store, G_TYPE_OBJECT)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (sqlite3_stmt, sqlite3_finalize)
static guint changed_signal;

static void
storage_error (GError **error)
{
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                       "Unable to read or write the conferencing database");
}

static sqlite3_stmt *
prepare (GcalConferenceStore  *self,
         const char           *sql,
         GError              **error)
{
  sqlite3_stmt *stmt = NULL;

  if (sqlite3_prepare_v2 (self->db, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
      sqlite3_finalize (stmt);
      storage_error (error);
      return NULL;
    }
  return stmt;
}

static gboolean
valid_account (const char *account)
{
  const char *colon;

  if (!account || !g_utf8_validate (account, -1, NULL))
    return FALSE;
  colon = strchr (account, ':');
  return colon && colon[1] &&
         (g_str_has_prefix (account, "goa:") ||
          g_str_has_prefix (account, "collection:") ||
          g_str_has_prefix (account, "source:"));
}

static gboolean
execute (GcalConferenceStore  *self,
         const char           *sql,
         const char           *account,
         const char           *uuid,
         GError              **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, sql, error);

  if (!stmt)
    return FALSE;
  if (account)
    sqlite3_bind_text (stmt, 1, account, -1, SQLITE_TRANSIENT);
  if (uuid)
    sqlite3_bind_text (stmt, 2, uuid, -1, SQLITE_TRANSIENT);
  if (sqlite3_step (stmt) != SQLITE_DONE)
    {
      storage_error (error);
      return FALSE;
    }
  return TRUE;
}

static gboolean
refresh_model (GcalConferenceStore  *self,
               const char           *account,
               GListStore           *model,
               GError              **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self,
    *account ?
    "SELECT c.uuid,c.provider,c.subject,c.issuer,c.email,c.name FROM connections c "
    "JOIN assignments a ON a.connection=c.uuid WHERE a.account=?1 ORDER BY c.name,c.uuid" :
    "SELECT uuid,provider,subject,issuer,email,name FROM connections ORDER BY name,uuid", error);
  g_autoptr (GPtrArray) items = g_ptr_array_new_with_free_func (g_object_unref);
  int result;

  if (!stmt)
    return FALSE;
  if (*account)
    sqlite3_bind_text (stmt, 1, account, -1, SQLITE_TRANSIENT);
  while ((result = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      GcalConferenceConnection *connection;

      connection = gcal_conference_connection_new (
        (const char *) sqlite3_column_text (stmt, 0),
        (const char *) sqlite3_column_text (stmt, 1),
        (const char *) sqlite3_column_text (stmt, 2),
        (const char *) sqlite3_column_text (stmt, 3),
        (const char *) sqlite3_column_text (stmt, 4),
        (const char *) sqlite3_column_text (stmt, 5), error);
      if (!connection)
        return FALSE;
      g_ptr_array_add (items, connection);
    }
  if (result != SQLITE_DONE)
    {
      storage_error (error);
      return FALSE;
    }
  g_list_store_splice (model, 0, g_list_model_get_n_items (G_LIST_MODEL (model)), items->pdata, items->len);
  return TRUE;
}

static gboolean
refresh_models (GcalConferenceStore  *self,
                GError              **error)
{
  g_autoptr (GList) accounts = g_hash_table_get_keys (self->models);

  /* items-changed handlers may open another account and grow the model cache.
   * Snapshot the keys rather than invalidating a hash iterator in that signal. */
  for (GList *l = accounts; l; l = l->next)
    if (!refresh_model (self, l->data, g_hash_table_lookup (self->models, l->data), error))
      return FALSE;
  g_signal_emit (self, changed_signal, 0);
  return TRUE;
}

static void
gcal_conference_store_finalize (GObject *object)
{
  GcalConferenceStore *self = GCAL_CONFERENCE_STORE (object);

  if (self->db)
    sqlite3_close (self->db);
  g_hash_table_unref (self->models);
  G_OBJECT_CLASS (gcal_conference_store_parent_class)->finalize (object);
}

static void
gcal_conference_store_class_init (GcalConferenceStoreClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_conference_store_finalize;
  changed_signal = g_signal_new ("changed", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
gcal_conference_store_init (GcalConferenceStore *self)
{
  self->models = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
}

/* A database may hold triggers, views or virtual tables. Keep the schema
 * untrusted so opening one cannot run code that escapes the store, and turn
 * on defensive mode so ordinary SQL cannot rewrite the schema. */
static gboolean
harden_handle (sqlite3 *db)
{
  sqlite3_stmt *stmt = NULL;
  int enabled = 0;
  gboolean hardened = FALSE;

  if (sqlite3_db_config (db, SQLITE_DBCONFIG_DEFENSIVE, 1, &enabled) != SQLITE_OK || !enabled)
    return FALSE;
  if (sqlite3_exec (db, "PRAGMA trusted_schema=OFF", NULL, NULL, NULL) != SQLITE_OK)
    return FALSE;
  if (sqlite3_prepare_v2 (db, "PRAGMA trusted_schema", -1, &stmt, NULL) != SQLITE_OK)
    return FALSE;
  if (sqlite3_step (stmt) == SQLITE_ROW)
    hardened = sqlite3_column_int (stmt, 0) == 0;
  sqlite3_finalize (stmt);
  return hardened;
}

/* Preserve a coherent SQLite snapshot before older binaries are fenced out.
 * Never overwrite or follow a backup leaf. Restoring this snapshot after a
 * remote split has started would lose real future UIDs/rooms and is unsafe. */
static gboolean
backup_schema4 (GcalConferenceStore *self, const char *path, GError **error)
{
  g_autofree char *backup_path = g_strconcat (path, ".schema4-backup", NULL);
  int fd = g_open (backup_path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0 && errno == EEXIST)
    {
      g_autofree char *uuid = g_uuid_string_random ();
      g_free (backup_path);
      backup_path = g_strdup_printf ("%s.schema4-backup.%s", path, uuid);
      fd = g_open (backup_path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    }
  if (fd < 0) { storage_error (error); return FALSE; }
  struct stat statbuf;
  gboolean success = fstat (fd, &statbuf) == 0 && S_ISREG (statbuf.st_mode) &&
    statbuf.st_uid == geteuid () && fchmod (fd, 0600) == 0;
  sqlite3 *backup_db = NULL;
  if (success) success = sqlite3_open_v2 (backup_path, &backup_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) == SQLITE_OK;
  if (success) success = harden_handle (backup_db);
  if (success)
    {
      sqlite3_backup *backup = sqlite3_backup_init (backup_db, "main", self->db, "main");
      success = backup != NULL;
      if (backup)
        {
          int result = sqlite3_backup_step (backup, -1);
          int finished = sqlite3_backup_finish (backup);
          success = result == SQLITE_DONE && finished == SQLITE_OK;
        }
    }
  if (backup_db && sqlite3_close (backup_db) != SQLITE_OK) success = FALSE;
  if (success) success = fsync (fd) == 0;
  close (fd);
  if (success)
    {
      g_autofree char *parent = g_path_get_dirname (backup_path);
      int parent_fd = g_open (parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
      success = parent_fd >= 0 && fsync (parent_fd) == 0;
      if (parent_fd >= 0) close (parent_fd);
    }
  if (!success) { g_unlink (backup_path); storage_error (error); }
  return success;
}

GcalConferenceStore *
gcal_conference_store_new (GFile   *database,
                           GError **error)
{
  g_autoptr (GcalConferenceStore) self = NULL;
  g_autofree char *path = g_file_get_path (database);
  g_autofree char *parent = NULL;
  g_autofree char *physical_parent = NULL;
  g_autofree char *basename = NULL;
  g_autoptr (sqlite3_stmt) stmt = NULL;
  struct stat statbuf;
  int fd, version;

  if (!path)
    goto invalid;
  parent = g_path_get_dirname (path);
  if (g_mkdir_with_parents (parent, 0700) != 0)
    goto invalid;
  /* SQLite NOFOLLOW rejects symlinks in any path component, including the
   * desktop's legitimate /home -> /var/home alias. Resolve only the parent;
   * retain both no-follow checks for the database itself. */
  physical_parent = realpath (parent, NULL);
  if (!physical_parent)
    goto invalid;
  if (!gcal_conference_check_private_parent (physical_parent, error))
    return NULL;
  basename = g_path_get_basename (path);
  g_free (path);
  path = g_build_filename (physical_parent, basename, NULL);
  fd = g_open (path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0)
    goto invalid;
  if (fstat (fd, &statbuf) != 0 || !S_ISREG (statbuf.st_mode) ||
      statbuf.st_uid != geteuid () || fchmod (fd, 0600) != 0)
    {
      close (fd);
      goto invalid;
    }
  close (fd);
  self = g_object_new (GCAL_TYPE_CONFERENCE_STORE, NULL);
  if (sqlite3_open_v2 (path, &self->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK)
    goto invalid;
  if (!harden_handle (self->db))
    goto invalid;
  sqlite3_busy_timeout (self->db, 3000);
  stmt = prepare (self, "PRAGMA user_version", error);
  if (!stmt)
    return NULL;
  if (sqlite3_step (stmt) != SQLITE_ROW)
    goto invalid;
  version = sqlite3_column_int (stmt, 0);
  g_clear_pointer (&stmt, sqlite3_finalize);
  if (version > 5 || version < 0)
    goto invalid;
  if (sqlite3_exec (self->db, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL", NULL, NULL, NULL) != SQLITE_OK)
    goto invalid;
  if (version == 0)
    {
      const char *schema =
        "BEGIN IMMEDIATE;"
        "CREATE TABLE connections(uuid TEXT PRIMARY KEY,provider TEXT NOT NULL,"
        "subject TEXT NOT NULL,issuer TEXT NOT NULL,email TEXT NOT NULL,name TEXT NOT NULL);"
        "CREATE TABLE assignments(account TEXT NOT NULL,connection TEXT NOT NULL "
        "REFERENCES connections(uuid) ON DELETE CASCADE,PRIMARY KEY(account,connection));"
        "CREATE TABLE defaults(account TEXT PRIMARY KEY,connection TEXT NOT NULL,"
        "FOREIGN KEY(account,connection) REFERENCES assignments(account,connection) ON DELETE CASCADE);"
        "PRAGMA user_version=1; COMMIT;";

      if (sqlite3_exec (self->db, schema, NULL, NULL, NULL) != SQLITE_OK)
        goto invalid;
    }
  if (version < 2)
    {
      const char *schema =
        "BEGIN IMMEDIATE;"
        "CREATE TABLE operations(uuid TEXT PRIMARY KEY,source_uid TEXT NOT NULL,event_uid TEXT NOT NULL,"
        "rid TEXT NOT NULL,state INTEGER NOT NULL,version INTEGER NOT NULL,payload TEXT NOT NULL);"
        "CREATE UNIQUE INDEX active_event_operation ON operations(source_uid,event_uid,rid) WHERE state<>8;"
        "CREATE TABLE ownership(source_uid TEXT NOT NULL,event_uid TEXT NOT NULL,rid TEXT NOT NULL,"
        "operation_uuid TEXT NOT NULL,revision TEXT NOT NULL,payload TEXT NOT NULL,PRIMARY KEY(source_uid,event_uid,rid));"
        "PRAGMA user_version=2; COMMIT;";
      if (sqlite3_exec (self->db, schema, NULL, NULL, NULL) != SQLITE_OK) goto invalid;
    }
  if (version < 3)
    {
      if (sqlite3_exec (self->db, "BEGIN IMMEDIATE; CREATE TABLE disconnected(connection TEXT PRIMARY KEY REFERENCES connections(uuid)); PRAGMA user_version=3; COMMIT;", NULL, NULL, NULL) != SQLITE_OK) goto invalid;
    }
  if (version < 4)
    {
      if (sqlite3_exec (self->db, "BEGIN IMMEDIATE; CREATE TABLE workstation_bindings(connection TEXT PRIMARY KEY REFERENCES connections(uuid),account TEXT NOT NULL); PRAGMA user_version=4; COMMIT;", NULL, NULL, NULL) != SQLITE_OK) goto invalid;
    }
  if (version < 5)
    {
      if (version > 0 && !backup_schema4 (self, path, error)) return NULL;
      if (sqlite3_exec (self->db, "BEGIN IMMEDIATE; PRAGMA user_version=5; COMMIT;", NULL, NULL, NULL) != SQLITE_OK) goto invalid;
    }
  /* Reject an incomplete schema even if it claims the current version. */
  stmt = prepare (self,
    "SELECT c.uuid,a.account,d.connection,x.connection,b.account FROM connections c "
    "LEFT JOIN assignments a ON a.connection=c.uuid LEFT JOIN defaults d ON d.account=a.account LEFT JOIN disconnected x ON x.connection=c.uuid LEFT JOIN workstation_bindings b ON b.connection=c.uuid LIMIT 0", error);
  if (!stmt)
    return NULL;
  g_clear_pointer (&stmt, sqlite3_finalize);
  stmt = prepare (self, "SELECT o.uuid,o.version,o.payload,w.operation_uuid,w.revision,w.payload FROM operations o LEFT JOIN ownership w ON w.operation_uuid=o.uuid LIMIT 0", error);
  if (!stmt) return NULL;
  return g_steal_pointer (&self);

invalid:
  storage_error (error);
  return NULL;
}

static gboolean
put_connection (GcalConferenceStore       *self,
                                      GcalConferenceConnection  *connection,
                                      const char *account,
                                      GError                   **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self,
    "INSERT INTO connections(uuid,provider,subject,issuer,email,name) VALUES(?1,?2,?3,?4,?5,?6) "
    "ON CONFLICT(uuid) DO UPDATE SET email=excluded.email,name=excluded.name "
    "WHERE connections.provider=excluded.provider AND connections.subject=excluded.subject "
    "AND connections.issuer=excluded.issuer", error);
  const char *values[] = {
    gcal_conference_connection_get_uuid (connection),
    gcal_conference_connection_get_provider (connection),
    gcal_conference_connection_get_subject (connection),
    gcal_conference_connection_get_issuer (connection),
    gcal_conference_connection_get_email (connection),
    gcal_conference_connection_get_name (connection),
  };

  if (!stmt)
    return FALSE;
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    { storage_error (error); return FALSE; }
  for (guint i = 0; i < G_N_ELEMENTS (values); i++)
    sqlite3_bind_text (stmt, i + 1, values[i], -1, SQLITE_TRANSIENT);
  if (sqlite3_step (stmt) != SQLITE_DONE)
    {
      storage_error (error);
      goto rollback;
    }
  if (sqlite3_changes (self->db) != 1)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH,
                           "A conference connection cannot change its host identity");
      goto rollback;
    }
  if (account)
    {
      g_autoptr (sqlite3_stmt) bind = prepare (self, "INSERT INTO workstation_bindings(connection,account) VALUES(?1,?2) ON CONFLICT(connection) DO UPDATE SET account=excluded.account WHERE workstation_bindings.account=excluded.account", error);
      if (!bind) goto rollback;
      sqlite3_bind_text (bind, 1, values[0], -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (bind, 2, account, -1, SQLITE_TRANSIENT);
      if (sqlite3_step (bind) != SQLITE_DONE) { storage_error (error); goto rollback; }
      if (sqlite3_changes (self->db) != 1)
        {
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "A workstation connection cannot change its calendar account");
          goto rollback;
        }
      if (!execute (self, "DELETE FROM assignments WHERE connection=?1 AND account<>?2", values[0], account, error)) goto rollback;
    }
  if (!execute (self, "DELETE FROM disconnected WHERE connection=?1", values[0], NULL, error)) goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  return refresh_models (self, error);
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
  return FALSE;
}
gboolean gcal_conference_store_put_connection (GcalConferenceStore *s, GcalConferenceConnection *c, GError **e) { return put_connection (s, c, NULL, e); }
gboolean gcal_conference_store_put_workstation_connection (GcalConferenceStore *s, GcalConferenceConnection *c, const char *a, GError **e)
{
  if (!a || !g_str_has_prefix (a, "goa:") || !a[4])
    { g_set_error_literal (e, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "A workstation calendar account is required"); return FALSE; }
  return put_connection (s, c, a, e);
}
char *gcal_conference_store_dup_workstation_account (GcalConferenceStore *self, const char *uuid, GError **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT account FROM workstation_bindings WHERE connection=?1", error);
  if (!stmt) return NULL;
  sqlite3_bind_text (stmt, 1, uuid, -1, SQLITE_TRANSIENT);
  int result = sqlite3_step (stmt);
  if (result == SQLITE_ROW) return g_strdup ((const char *) sqlite3_column_text (stmt, 0));
  if (result != SQLITE_DONE) storage_error (error);
  return NULL;
}

gboolean
gcal_conference_store_assign (GcalConferenceStore  *self,
                              const char           *account,
                              const char           *uuid,
                              gboolean              enabled,
                              GError              **error)
{
  if (!valid_account (account) || !uuid || !g_uuid_string_is_valid (uuid))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                           "An explicit calendar account and connection are required");
      return FALSE;
    }
  if (enabled && gcal_conference_store_is_disconnected (self, uuid))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED, "Reconnect this identity before assigning it");
      return FALSE;
    }
  g_autoptr (GError) binding_error = NULL;
  g_autofree char *binding = gcal_conference_store_dup_workstation_account (self, uuid, &binding_error);
  if (binding_error) { g_propagate_error (error, g_steal_pointer (&binding_error)); return FALSE; }
  if (enabled && binding && g_strcmp0 (binding, account))
    { g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "This connection belongs to a different workstation calendar account"); return FALSE; }
  if (!execute (self, enabled ? "INSERT OR IGNORE INTO assignments(account,connection) VALUES(?1,?2)"
                             : "DELETE FROM assignments WHERE account=?1 AND connection=?2",
                account, uuid, error))
    return FALSE;
  return refresh_models (self, error);
}

GListModel *
gcal_conference_store_list_connections (GcalConferenceStore  *self,
                                        const char           *account,
                                        GError              **error)
{
  GListStore *model;

  if (!valid_account (account))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                           "Invalid calendar account key");
      return NULL;
    }
  model = g_hash_table_lookup (self->models, account);
  if (!model)
    {
      model = g_list_store_new (GCAL_TYPE_CONFERENCE_CONNECTION);
      if (!refresh_model (self, account, model, error))
        {
          g_object_unref (model);
          return NULL;
        }
      g_hash_table_insert (self->models, g_strdup (account), model);
    }
  return G_LIST_MODEL (g_object_ref (model));
}

gboolean
gcal_conference_store_set_default (GcalConferenceStore  *self,
                                   const char           *account,
                                   const char           *uuid,
                                   GError              **error)
{
  g_autoptr (sqlite3_stmt) stmt = NULL;
  int result;

  if (!valid_account (account))
    goto ineligible;
  if (!uuid)
    return execute (self, "DELETE FROM defaults WHERE account=?1", account, NULL, error) && refresh_models (self, error);
  stmt = prepare (self, "SELECT 1 FROM assignments WHERE account=?1 AND connection=?2", error);
  if (!stmt)
    return FALSE;
  sqlite3_bind_text (stmt, 1, account, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, uuid, -1, SQLITE_TRANSIENT);
  result = sqlite3_step (stmt);
  if (result == SQLITE_DONE)
    goto ineligible;
  if (result != SQLITE_ROW)
    {
      storage_error (error);
      return FALSE;
    }
  g_clear_pointer (&stmt, sqlite3_finalize);
  return execute (self, "INSERT INTO defaults(account,connection) VALUES(?1,?2) "
                        "ON CONFLICT(account) DO UPDATE SET connection=excluded.connection",
                  account, uuid, error) && refresh_models (self, error);

ineligible:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                       "The default connection must be assigned to this calendar account");
  return FALSE;
}

char *
gcal_conference_store_dup_default (GcalConferenceStore  *self,
                                   const char           *account,
                                   GError              **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT connection FROM defaults WHERE account=?1", error);
  int result;

  if (!stmt)
    return NULL;
  sqlite3_bind_text (stmt, 1, account, -1, SQLITE_TRANSIENT);
  result = sqlite3_step (stmt);
  if (result == SQLITE_ROW)
    return g_strdup ((const char *) sqlite3_column_text (stmt, 0));
  if (result != SQLITE_DONE)
    storage_error (error);
  return NULL;
}

/* Deliberately separate from account-filtered models: settings/reconnect must
 * also see unassigned identities, while an event editor must never use this. */
GListModel *
gcal_conference_store_list_all_connections (GcalConferenceStore *self, GError **error)
{
  GListStore *model = g_hash_table_lookup (self->models, "");
  if (!model)
    {
      model = g_list_store_new (GCAL_TYPE_CONFERENCE_CONNECTION);
      if (!refresh_model (self, "", model, error))
        {
          g_object_unref (model);
          return NULL;
        }
      g_hash_table_insert (self->models, g_strdup (""), model);
    }
  return G_LIST_MODEL (g_object_ref (model));
}

static gboolean
split_store_conflict (GError **error)
{
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Future-series split progress or ownership changed; reconcile the exact recorded actions");
  return FALSE;
}
static gboolean
split_same_resource (const GcalConferenceResource *a, const GcalConferenceResource *b)
{
  if (!a || !b) return a == b;
  g_autoptr (GVariant) left = gcal_conference_resource_serialize (a), right = gcal_conference_resource_serialize (b);
  return g_variant_equal (left, right);
}
static gboolean
split_plan_unchanged (GcalConferenceOperation *old, GcalConferenceOperation *op, GError **error)
{
  if (old->split_series != op->split_series) return split_store_conflict (error);
  if (!op->split_series) return TRUE;
  if (g_strcmp0 (old->source_uid, op->source_uid) || g_strcmp0 (old->target_uid, op->target_uid) ||
      g_strcmp0 (old->event_uid, op->event_uid) || g_strcmp0 (old->account_key, op->account_key) ||
      g_strcmp0 (old->connection_uuid, op->connection_uuid) || !split_same_resource (old->previous_resource, op->previous_resource) ||
      g_strcmp0 (old->split_before_set_ics, op->split_before_set_ics) || g_strcmp0 (old->split_past_set_ics, op->split_past_set_ics) ||
      old->split_source_removed != op->split_source_removed || old->split_action_index > op->split_action_index ||
      op->split_action_index > old->split_action_index + 1 ||
      (old->split_future_committed && (!op->split_future_committed || g_strcmp0 (old->saved_event_uid, op->saved_event_uid) ||
                                        !split_same_resource (old->resource, op->resource))) ||
      (old->split_source_committed && !op->split_source_committed) || (old->calendar_committed && !op->calendar_committed))
    return split_store_conflict (error);
  /* A choice, once journaled, stands: it may only lapse to none (the series
   * changed beyond what the user consented to), never become another one. */
  if (old->split_choice && op->split_choice && op->split_choice != old->split_choice) return split_store_conflict (error);
  if (old->split_actions && (!op->split_actions || !g_variant_equal (old->split_actions, op->split_actions) ||
      g_strcmp0 (old->split_future_set_ics, op->split_future_set_ics))) return split_store_conflict (error);
  /* Finalizing public conference details must not change the planned future UID. */
  g_autoptr (GObject) old_set = G_OBJECT (i_cal_component_new_from_string (old->split_future_set_ics));
  g_autoptr (GObject) new_set = G_OBJECT (i_cal_component_new_from_string (op->split_future_set_ics));
  ICalComponent *old_master = old_set ? (i_cal_component_isa (I_CAL_COMPONENT (old_set)) == I_CAL_VEVENT_COMPONENT
    ? g_object_ref (I_CAL_COMPONENT (old_set)) : i_cal_component_get_first_component (I_CAL_COMPONENT (old_set), I_CAL_VEVENT_COMPONENT)) : NULL;
  ICalComponent *new_master = new_set ? (i_cal_component_isa (I_CAL_COMPONENT (new_set)) == I_CAL_VEVENT_COMPONENT
    ? g_object_ref (I_CAL_COMPONENT (new_set)) : i_cal_component_get_first_component (I_CAL_COMPONENT (new_set), I_CAL_VEVENT_COMPONENT)) : NULL;
  gboolean same_uid = old_master && new_master && !g_strcmp0 (i_cal_component_get_uid (old_master), i_cal_component_get_uid (new_master));
  g_clear_object (&old_master); g_clear_object (&new_master);
  return same_uid || split_store_conflict (error);
}

static gboolean
save_operation_row (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  if (!gcal_conference_operation_validate_split (op, error)) return FALSE;
  if (op->version)
    {
      g_autoptr (GcalConferenceOperation) old = gcal_conference_store_load_operation (self, op->uuid, error);
      if (!old) { if (!error || !*error) split_store_conflict (error); return FALSE; }
      if (!split_plan_unchanged (old, op, error)) return FALSE;
    }
  g_autoptr (sqlite3_stmt) stmt = prepare (self,
    op->version == 0 ? "INSERT INTO operations(uuid,source_uid,event_uid,rid,state,version,payload) VALUES(?1,?2,?3,?4,?5,1,?6)" :
    "UPDATE operations SET source_uid=?2,event_uid=?3,rid=?4,state=?5,version=version+1,payload=?6 WHERE uuid=?1 AND version=?7", error);
  g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
  g_autofree char *payload = g_variant_print (value, TRUE);
  if (!stmt) return FALSE;
  sqlite3_bind_text (stmt, 1, op->uuid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, op->event_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 4, op->recurrence_id, -1, SQLITE_TRANSIENT);
  sqlite3_bind_int (stmt, 5, op->state);
  sqlite3_bind_text (stmt, 6, payload, -1, SQLITE_TRANSIENT);
  if (op->version) sqlite3_bind_int64 (stmt, 7, op->version);
  int result = sqlite3_step (stmt);
  if (result != SQLITE_DONE)
    {
      if (result == SQLITE_CONSTRAINT) g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "A conference operation already owns this event");
      else storage_error (error);
      return FALSE;
    }
  if (sqlite3_changes (self->db) != 1)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Conference journal was changed by another writer");
      return FALSE;
    }
  return TRUE;
}
gboolean
gcal_conference_store_save_operation (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  if (!save_operation_row (self, op, error)) return FALSE;
  op->version++;
  gcal_conference_operation_notify_state (op);
  return TRUE;
}
static GcalConferenceOperation *
operation_from_row (sqlite3_stmt *stmt, GError **error)
{
  g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE_VARDICT,
    (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, NULL);
  GcalConferenceOperation *op;
  if (!value)
    { storage_error (error); return NULL; }
  op = gcal_conference_operation_deserialize (value, error);
  if (op) op->version = sqlite3_column_int64 (stmt, 1);
  return op;
}
GcalConferenceOperation *
gcal_conference_store_load_operation (GcalConferenceStore *self, const char *uuid, GError **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT payload,version FROM operations WHERE uuid=?1", error);
  if (!stmt) return NULL;
  sqlite3_bind_text (stmt, 1, uuid, -1, SQLITE_TRANSIENT);
  int result = sqlite3_step (stmt);
  if (result == SQLITE_ROW) return operation_from_row (stmt, error);
  if (result != SQLITE_DONE) storage_error (error);
  return NULL;
}
GListModel *
gcal_conference_store_list_pending (GcalConferenceStore *self, GError **error)
{
  g_autoptr (GListStore) list = g_list_store_new (GCAL_TYPE_CONFERENCE_OPERATION);
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT payload,version FROM operations WHERE state<>8 ORDER BY rowid", error);
  int result;
  if (!stmt) return NULL;
  while ((result = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      g_autoptr (GcalConferenceOperation) op = operation_from_row (stmt, error);
      if (!op) return NULL;
      g_list_store_append (list, op);
    }
  if (result != SQLITE_DONE) { storage_error (error); return NULL; }
  return G_LIST_MODEL (g_steal_pointer (&list));
}
gboolean
gcal_conference_store_commit_saved (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  if (op->split_series) return split_store_conflict (error);
  g_autoptr (sqlite3_stmt) stmt = NULL;
  g_autoptr (GVariant) value = NULL;
  g_autofree char *payload = NULL;
  GcalConferenceOperationState previous = op->state;
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); return FALSE; }
  gboolean was_committed = op->calendar_committed;
  op->calendar_committed = TRUE;
  op->state = GCAL_CONFERENCE_OPERATION_COMMITTED;
  if (!save_operation_row (self, op, error)) goto rollback;
  if (op->preserve_ownership) goto commit;
  /* Remove old source ownership only after a confirmed calendar commit. */
  stmt = prepare (self, "DELETE FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=?3", error);
  if (!stmt) goto rollback;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->event_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, op->recurrence_id, -1, SQLITE_TRANSIENT);
  if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
  g_clear_pointer (&stmt, sqlite3_finalize);
  if (op->resource && !op->removing)
    {
      stmt = prepare (self, "INSERT INTO ownership(source_uid,event_uid,rid,operation_uuid,revision,payload) VALUES(?1,?2,?3,?4,?5,?6) "
        "ON CONFLICT(source_uid,event_uid,rid) DO UPDATE SET operation_uuid=excluded.operation_uuid,revision=excluded.revision,payload=excluded.payload", error);
      value = gcal_conference_resource_serialize (op->resource);
      payload = g_variant_print (value, TRUE);
    }
  else
    stmt = prepare (self, "DELETE FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=?3", error);
  if (!stmt) goto rollback;
  sqlite3_bind_text (stmt, 1, op->target_uid ? op->target_uid : op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->saved_event_uid ? op->saved_event_uid : op->event_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, op->recurrence_id, -1, SQLITE_TRANSIENT);
  if (payload)
    {
      sqlite3_bind_text (stmt, 4, op->uuid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 5, op->desired_ics ? op->desired_ics : "", -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 6, payload, -1, SQLITE_TRANSIENT);
    }
  if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
commit:
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  gcal_conference_operation_notify_state (op);
  if (!op->preserve_ownership)
    g_signal_emit (self, changed_signal, 0);
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
  op->state = previous;
  op->calendar_committed = was_committed;
  return FALSE;
}
gboolean
gcal_conference_store_finish_not_applied (GcalConferenceStore *self, GcalConferenceOperation *op,
                                          const GcalConferenceResource *record_resource, gboolean *ownership_inserted, GError **error)
{
  if (ownership_inserted) *ownership_inserted = FALSE;
  if (op->split_series || op->calendar_committed || (record_resource && op->removing)) return split_store_conflict (error);
  g_autoptr (sqlite3_stmt) stmt = NULL;
  g_autoptr (GVariant) value = record_resource ? gcal_conference_resource_serialize (record_resource) : NULL;
  g_autofree char *payload = value ? g_variant_print (value, TRUE) : NULL;
  const char *source_uid = op->target_uid ? op->target_uid : op->source_uid;
  const char *event_uid = op->saved_event_uid ? op->saved_event_uid : op->event_uid;
  GcalConferenceOperationState previous = op->state;
  guint previous_choice = op->outcome_choice;
  gboolean inserted = FALSE;
  op->outcome_choice = GCAL_CONFERENCE_OUTCOME_NOT_APPLIED;
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto restore; }
  if (!save_operation_row (self, op, error)) goto rollback;
  if (payload)
    {
      /* Never overwrite another room recorded for the copy; the same one
       * (an earlier write of this very record) is kept as it is. */
      stmt = prepare (self, "SELECT payload FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=?3", error);
      if (!stmt) goto rollback;
      sqlite3_bind_text (stmt, 1, source_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 2, event_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 3, op->recurrence_id, -1, SQLITE_TRANSIENT);
      int status = sqlite3_step (stmt);
      gboolean same = status == SQLITE_ROW && !g_strcmp0 ((const char *) sqlite3_column_text (stmt, 0), payload);
      g_clear_pointer (&stmt, sqlite3_finalize);
      if (status == SQLITE_ROW && !same)
        {
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT,
                               "Another meeting is already recorded for the moved copy of this event");
          goto rollback;
        }
      if (status != SQLITE_ROW && status != SQLITE_DONE) { storage_error (error); goto rollback; }
      if (same) goto commit;
      stmt = prepare (self, "INSERT INTO ownership(source_uid,event_uid,rid,operation_uuid,revision,payload) VALUES(?1,?2,?3,?4,?5,?6)", error);
      if (!stmt) goto rollback;
      sqlite3_bind_text (stmt, 1, source_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 2, event_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 3, op->recurrence_id, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 4, op->uuid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 5, op->desired_ics ? op->desired_ics : "", -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 6, payload, -1, SQLITE_TRANSIENT);
      if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
      inserted = TRUE;
    }
commit:
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  gcal_conference_operation_notify_state (op);
  if (ownership_inserted) *ownership_inserted = inserted;
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
restore:
  op->state = previous;
  op->outcome_choice = previous_choice;
  return FALSE;
}
void
gcal_conference_store_notify_ownership_changed (GcalConferenceStore *self)
{
  g_return_if_fail (GCAL_IS_CONFERENCE_STORE (self));
  g_signal_emit (self, changed_signal, 0);
}
GcalConferenceResource *
gcal_conference_store_lookup_owned (GcalConferenceStore *self, const char *source_uid, const char *event_uid,
                                    const char *rid, char **revision, GError **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT payload,revision FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=?3", error);
  g_autoptr (GVariant) value = NULL;
  if (!stmt) return NULL;
  sqlite3_bind_text (stmt, 1, source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, event_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, rid ? rid : "", -1, SQLITE_TRANSIENT);
  int result = sqlite3_step (stmt);
  if (result == SQLITE_DONE) return NULL;
  if (result != SQLITE_ROW) { storage_error (error); return NULL; }
  value = g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), (const char *) sqlite3_column_text (stmt, 0), NULL, NULL, NULL);
  if (!value) { storage_error (error); return NULL; }
  GcalConferenceResource *resource = gcal_conference_resource_deserialize (value, error);
  if (resource && revision) *revision = g_strdup ((const char *) sqlite3_column_text (stmt, 1));
  return resource;
}

gboolean
gcal_conference_store_is_disconnected (GcalConferenceStore *self, const char *uuid)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT 1 FROM disconnected WHERE connection=?1", NULL);
  if (!stmt) return TRUE;
  sqlite3_bind_text (stmt, 1, uuid, -1, SQLITE_TRANSIENT);
  return sqlite3_step (stmt) != SQLITE_DONE;
}
gboolean
gcal_conference_store_disconnect (GcalConferenceStore *self, const char *uuid, GError **error)
{
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); return FALSE; }
  if (!execute (self, "INSERT OR IGNORE INTO disconnected(connection) VALUES(?1)", uuid, NULL, error) ||
      !execute (self, "DELETE FROM assignments WHERE connection=?1", uuid, NULL, error) ||
      sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK)
    {
      sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
      if (error && !*error) storage_error (error);
      return FALSE;
    }
  return refresh_models (self, error);
}
/* The journal, keyed by the operations table's uuid. NULL on a storage error. */
static GHashTable *
load_operations (GcalConferenceStore *self)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT payload,version,uuid FROM operations", NULL);
  g_autoptr (GHashTable) operations = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  int status;

  if (!stmt)
    return NULL;

  while ((status = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      g_autoptr (GcalConferenceOperation) op = operation_from_row (stmt, NULL);
      const char *uuid = (const char *) sqlite3_column_text (stmt, 2);

      if (!op || !uuid)
        return NULL;

      g_hash_table_insert (operations, g_strdup (uuid), g_steal_pointer (&op));
    }

  if (status != SQLITE_DONE)
    return NULL;

  return g_steal_pointer (&operations);
}
/* The identity an ownership record belongs to: its payload's, or, when the payload can't
 * be read, the conference the operation that recorded it wrote for exactly this record's
 * key. A split writes two records: the original series' (its event, re-pointed to the
 * split, holding previous_resource) and the future's (saved_event_uid, holding resource).
 * NULL when the record can't be traced to one identity.
 * Columns: payload, operation_uuid, source_uid, event_uid, rid. */
static char *
dup_owned_identity (GcalConferenceStore *self, sqlite3_stmt *row, int first, GHashTable *operations)
{
  const char *payload = (const char *) sqlite3_column_text (row, first);
  const char *operation_uuid = (const char *) sqlite3_column_text (row, first + 1);
  const char *source_uid = (const char *) sqlite3_column_text (row, first + 2);
  const char *event_uid = (const char *) sqlite3_column_text (row, first + 3);
  const char *rid = (const char *) sqlite3_column_text (row, first + 4);
  g_autoptr (GVariant) value = payload ? g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), payload, NULL, NULL, NULL) : NULL;
  g_autoptr (GcalConferenceResource) resource = value ? gcal_conference_resource_deserialize (value, NULL) : NULL;
  if (resource)
    return g_strdup (resource->connection_uuid);
  GcalConferenceOperation *origin = NULL;
  g_autoptr (GcalConferenceOperation) loaded = NULL;
  if (operations)
    origin = operation_uuid ? g_hash_table_lookup (operations, operation_uuid) : NULL;
  else if (operation_uuid)
    {
      loaded = gcal_conference_store_load_operation (self, operation_uuid, NULL);
      origin = loaded;
    }
  if (!origin)
    return NULL;
  const GcalConferenceResource *written = NULL;
  if (origin->split_series)
    {
      if (!g_strcmp0 (rid, "") && !g_strcmp0 (source_uid, origin->source_uid))
        {
          if (origin->saved_event_uid && !g_strcmp0 (event_uid, origin->saved_event_uid))
            written = origin->resource;
          else if (!g_strcmp0 (event_uid, origin->event_uid))
            written = origin->previous_resource;
        }
    }
  else if (!g_strcmp0 (source_uid, origin->target_uid ? origin->target_uid : origin->source_uid) &&
           !g_strcmp0 (event_uid, origin->saved_event_uid ? origin->saved_event_uid : origin->event_uid) &&
           !g_strcmp0 (rid, origin->recurrence_id ? origin->recurrence_id : ""))
    written = origin->resource;
  return written ? g_strdup (written->connection_uuid) : NULL;
}
gboolean
gcal_conference_store_has_owned_meetings (GcalConferenceStore *self, const char *uuid)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT payload,operation_uuid,source_uid,event_uid,rid FROM ownership", NULL);
  g_autoptr (GHashTable) operations = load_operations (self);
  if (!stmt || !operations) return TRUE; /* A storage error must not suppress the warning. */
  int result;
  while ((result = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      g_autofree char *identity = dup_owned_identity (self, stmt, 0, operations);
      /* A record nobody can be traced to might be this identity's. */
      if (!identity || g_strcmp0 (identity, uuid) == 0) return TRUE;
    }
  return result != SQLITE_DONE;
}

static gboolean
operation_references (GcalConferenceOperation *op, const char *uuid)
{
  return !g_strcmp0 (op->connection_uuid, uuid) ||
         (op->resource && !g_strcmp0 (op->resource->connection_uuid, uuid)) ||
         (op->previous_resource && !g_strcmp0 (op->previous_resource->connection_uuid, uuid));
}
/* TRUE when an operation that is not DONE names this identity. An unreadable journal
 * also answers TRUE (with error set), so nothing is forgotten on a guess. */
static gboolean
has_unfinished_operations (GcalConferenceStore *self, const char *uuid, GError **error)
{
  g_autoptr (GListModel) pending = gcal_conference_store_list_pending (self, error);
  if (!pending)
    {
      if (error && !*error) storage_error (error);
      return TRUE;
    }
  for (guint i = 0; i < g_list_model_get_n_items (pending); i++)
    {
      g_autoptr (GcalConferenceOperation) op = g_list_model_get_item (pending, i);
      if (operation_references (op, uuid))
        return TRUE;
    }
  return FALSE;
}

/* The checks removal makes before deleting anything, collecting this identity's ownership
 * rows into forgotten (when non-NULL). Run inside the delete's transaction by
 * remove_connection, and on their own by check_remove_connection. */
static gboolean
check_removal (GcalConferenceStore *self, const char *uuid, gboolean forget_meetings, GArray *forgotten, GError **error)
{
  /* An operation that still needs this identity (Retry, Cancel) keeps it. */
  {
    g_autoptr (GError) local = NULL;
    if (has_unfinished_operations (self, uuid, &local))
      {
        if (local)
          g_propagate_error (error, g_steal_pointer (&local));
        else
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Calendar still has unfinished changes for this identity");
        return FALSE;
      }
  }
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT rowid,payload,operation_uuid,source_uid,event_uid,rid FROM ownership", error);
  g_autoptr (GHashTable) operations = NULL;
  int result;
  if (!stmt) return FALSE;
  operations = load_operations (self);
  if (!operations) { storage_error (error); return FALSE; }
  while ((result = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      /* A damaged record counts for the identity its key traces to. One that can't be
       * traced to any identity might be this one's: keep everything. */
      g_autofree char *identity = dup_owned_identity (self, stmt, 1, operations);
      if (!identity) { storage_error (error); return FALSE; }
      if (g_strcmp0 (identity, uuid))
        continue;
      if (!forget_meetings)
        {
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Calendar still records meetings created with this identity");
          return FALSE;
        }
      sqlite3_int64 rowid = sqlite3_column_int64 (stmt, 0);
      if (forgotten)
        g_array_append_val (forgotten, rowid);
    }
  if (result != SQLITE_DONE) { storage_error (error); return FALSE; }
  return TRUE;
}
gboolean
gcal_conference_store_check_remove_connection (GcalConferenceStore *self, const char *uuid, GError **error)
{
  return uuid && check_removal (self, uuid, TRUE, NULL, error);
}

/* Forgets one signed-out identity, like removing an account in GNOME Online Accounts:
 * its assignments and defaults go with it (cascade), and its workstation binding and
 * sign-out mark. Recorded meetings are only forgotten with forget_meetings; without it
 * any record for this identity keeps the account. Never touches the remote meetings. */
gboolean
gcal_conference_store_remove_connection (GcalConferenceStore *self, const char *uuid, gboolean forget_meetings, GError **error)
{
  g_autoptr (GArray) forgotten = g_array_new (FALSE, FALSE, sizeof (sqlite3_int64));
  if (!uuid || !gcal_conference_store_is_disconnected (self, uuid))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Sign out of this identity before removing it");
      return FALSE;
    }
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); return FALSE; }
  /* Checked again under the same writer lock as the delete. */
  if (!check_removal (self, uuid, forget_meetings, forgotten, error))
    goto rollback;
  for (guint i = 0; i < forgotten->len; i++)
    {
      g_autoptr (sqlite3_stmt) stmt = prepare (self, "DELETE FROM ownership WHERE rowid=?1", error);
      if (!stmt) goto rollback;
      sqlite3_bind_int64 (stmt, 1, g_array_index (forgotten, sqlite3_int64, i));
      if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
    }
  if (!execute (self, "DELETE FROM workstation_bindings WHERE connection=?1", uuid, NULL, error) ||
      !execute (self, "DELETE FROM disconnected WHERE connection=?1", uuid, NULL, error) ||
      !execute (self, "DELETE FROM assignments WHERE connection=?1", uuid, NULL, error) ||
      !execute (self, "DELETE FROM connections WHERE uuid=?1", uuid, NULL, error))
    goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  return refresh_models (self, error);
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
  if (error && !*error) storage_error (error);
  return FALSE;
}

void
gcal_conference_owned_free (GcalConferenceOwned *owned)
{
  if (!owned) return;
  g_free (owned->source_uid); g_free (owned->event_uid); g_free (owned->recurrence_id);
  g_free (owned->revision); g_free (owned->operation_uuid); g_free (owned->account_key);
  gcal_conference_resource_free (owned->resource);
  g_free (owned);
}

GPtrArray *
gcal_conference_store_list_owned (GcalConferenceStore *self, GError **error)
{
  g_autoptr (GPtrArray) records = g_ptr_array_new_with_free_func ((GDestroyNotify) gcal_conference_owned_free);
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT source_uid,event_uid,rid,revision,operation_uuid,payload FROM ownership ORDER BY source_uid,event_uid,rid", error);
  g_autoptr (sqlite3_stmt) operations_stmt = prepare (self, "SELECT payload,version,uuid FROM operations", error);
  g_autoptr (GHashTable) operations = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);
  if (!stmt || !operations_stmt) return NULL;
  int status;
  /* Load the journal once instead of one statement per ownership row. */
  while ((status = sqlite3_step (operations_stmt)) == SQLITE_ROW)
    {
      g_autoptr (GcalConferenceOperation) op = operation_from_row (operations_stmt, error);
      const char *uuid = (const char *) sqlite3_column_text (operations_stmt, 2);

      if (!op || !uuid) { if (op) storage_error (error); return NULL; }
      g_hash_table_insert (operations, g_strdup (uuid), g_steal_pointer (&op));
    }
  if (status != SQLITE_DONE) { storage_error (error); return NULL; }
  while ((status = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      g_autoptr (GcalConferenceOwned) owned = g_new0 (GcalConferenceOwned, 1);
      owned->source_uid = g_strdup ((const char *) sqlite3_column_text (stmt, 0));
      owned->event_uid = g_strdup ((const char *) sqlite3_column_text (stmt, 1));
      owned->recurrence_id = g_strdup ((const char *) sqlite3_column_text (stmt, 2));
      owned->revision = g_strdup ((const char *) sqlite3_column_text (stmt, 3));
      owned->operation_uuid = g_strdup ((const char *) sqlite3_column_text (stmt, 4));
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), (const char *) sqlite3_column_text (stmt, 5), NULL, NULL, NULL);
      if (!value) { storage_error (error); return NULL; }
      owned->resource = gcal_conference_resource_deserialize (value, error);
      if (!owned->resource) return NULL;
      GcalConferenceOperation *origin = owned->operation_uuid ? g_hash_table_lookup (operations, owned->operation_uuid) : NULL;
      if (!origin) { if (!error || !*error) storage_error (error); return NULL; }
      owned->account_key = g_strdup (origin->account_key);
      g_ptr_array_add (records, g_steal_pointer (&owned));
    }
  if (status != SQLITE_DONE) { storage_error (error); return NULL; }
  return g_steal_pointer (&records);
}

gboolean
gcal_conference_store_owned_matches (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT revision,operation_uuid,payload FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=?3", error);
  if (!stmt) return FALSE;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->event_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, op->recurrence_id, -1, SQLITE_TRANSIENT);
  int status = sqlite3_step (stmt);
  if (status != SQLITE_ROW && status != SQLITE_DONE) { storage_error (error); return FALSE; }
  g_autoptr (GVariant) value = op->previous_resource ? gcal_conference_resource_serialize (op->previous_resource) : NULL;
  g_autofree char *payload = value ? g_variant_print (value, TRUE) : NULL;
  if (status != SQLITE_ROW || g_strcmp0 ((const char *) sqlite3_column_text (stmt, 0), op->before_ics) ||
      g_strcmp0 ((const char *) sqlite3_column_text (stmt, 1), op->ownership_uuid) ||
      g_strcmp0 ((const char *) sqlite3_column_text (stmt, 2), payload))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Recorded meeting ownership changed; review it again before cleanup");
      return FALSE;
    }
  g_autoptr (GcalConferenceOperation) origin = gcal_conference_store_load_operation (self, op->ownership_uuid, error);
  if (!origin) { if (!error || !*error) storage_error (error); return FALSE; }
  if (!op->account_key || g_strcmp0 (origin->account_key, op->account_key))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Recorded meeting account changed");
      return FALSE;
    }
  return TRUE;
}

gboolean
gcal_conference_store_commit_owned_cleanup (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  g_return_val_if_fail (op->cleanup_only && !op->calendar_committed, FALSE);
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); return FALSE; }
  GcalConferenceOperationState previous = op->state;
  g_autoptr (sqlite3_stmt) stmt = NULL;
  if (!gcal_conference_store_owned_matches (self, op, error)) goto rollback;
  stmt = prepare (self, "DELETE FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=?3", error);
  if (!stmt) goto rollback;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->event_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, op->recurrence_id, -1, SQLITE_TRANSIENT);
  if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  if (!save_operation_row (self, op, error)) goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  gcal_conference_operation_notify_state (op);
  g_signal_emit (self, changed_signal, 0);
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
  op->state = previous;
  return FALSE;
}

/* Validate the confirmation snapshot and persist consent under one writer lock. */
gboolean
gcal_conference_store_prepare_owned_cleanup (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  g_autoptr (GListModel) pending = NULL;
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); return FALSE; }
  if (!gcal_conference_store_owned_matches (self, op, error)) goto rollback;
  pending = gcal_conference_store_list_pending (self, error);
  if (!pending) goto rollback;
  for (guint i = 0; i < g_list_model_get_n_items (pending); i++)
    {
      g_autoptr (GcalConferenceOperation) other = g_list_model_get_item (pending, i);
      if ((!g_strcmp0 (other->source_uid, op->source_uid) && !g_strcmp0 (other->event_uid, op->event_uid)) ||
          (!g_strcmp0 (other->target_uid, op->source_uid) && !g_strcmp0 (other->saved_event_uid ? other->saved_event_uid : other->event_uid, op->event_uid)))
        { g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "Another operation owns this calendar event"); goto rollback; }
    }
  if (!save_operation_row (self, op, error)) goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
  return FALSE;
}

static gboolean
split_master_revision (const char *text, const char *uid)
{
  if (!text || !*text || !uid || !*uid) return FALSE;
  ICalComponent *component = i_cal_component_new_from_string (text);
  gboolean valid = component && i_cal_component_isa (component) == I_CAL_VEVENT_COMPONENT &&
    !g_strcmp0 (i_cal_component_get_uid (component), uid) &&
    !e_cal_util_component_is_instance (component);
  g_clear_object (&component);
  return valid;
}
static char *
split_resource_payload (const GcalConferenceResource *resource)
{
  if (!resource) return NULL;
  g_autoptr (GVariant) value = gcal_conference_resource_serialize (resource);
  return g_variant_print (value, TRUE);
}
static gboolean
split_source_owner_matches (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT payload FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=''", error);
  if (!stmt) return FALSE;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->event_uid, -1, SQLITE_TRANSIENT);
  int status = sqlite3_step (stmt);
  if (status != SQLITE_ROW && status != SQLITE_DONE) { storage_error (error); return FALSE; }
  g_autofree char *expected = split_resource_payload (op->previous_resource);
  if (op->previous_resource ? status != SQLITE_ROW || g_strcmp0 ((const char *) sqlite3_column_text (stmt, 0), expected) : status != SQLITE_DONE)
    return split_store_conflict (error);
  return TRUE;
}

static gboolean
split_remote_identity_equal (const GcalConferenceResource *a, const GcalConferenceResource *b)
{
  return a && b && !g_strcmp0 (a->provider_id, b->provider_id) &&
    !g_strcmp0 (a->owner_subject, b->owner_subject) && !g_strcmp0 (a->owner_issuer, b->owner_issuer) &&
    !g_strcmp0 (a->remote_id, b->remote_id);
}
static gboolean
split_future_resource_independent (GcalConferenceStore *self, GcalConferenceOperation *op, GError **error)
{
  if (!op->resource) return TRUE;
  if (split_remote_identity_equal (op->resource, op->previous_resource)) return split_store_conflict (error);
  g_autoptr (sqlite3_stmt) stmt = prepare (self, "SELECT source_uid,event_uid,rid,operation_uuid,payload FROM ownership", error);
  if (!stmt) return FALSE;
  int status;
  while ((status = sqlite3_step (stmt)) == SQLITE_ROW)
    {
      g_autoptr (GVariant) value = g_variant_parse (G_VARIANT_TYPE ("(sssssssu)"), (const char *) sqlite3_column_text (stmt, 4), NULL, NULL, NULL);
      if (!value) { storage_error (error); return FALSE; }
      g_autoptr (GcalConferenceResource) owned = gcal_conference_resource_deserialize (value, error);
      if (!owned) return FALSE;
      gboolean same_receipt = !g_strcmp0 ((const char *) sqlite3_column_text (stmt, 0), op->source_uid) &&
        !g_strcmp0 ((const char *) sqlite3_column_text (stmt, 1), op->saved_event_uid) &&
        !g_strcmp0 ((const char *) sqlite3_column_text (stmt, 2), "") &&
        !g_strcmp0 ((const char *) sqlite3_column_text (stmt, 3), op->uuid);
      /* Connection aliases and rotated public passwords do not create a new
       * remote room. Only this parent's own receipt is not another owner. */
      if (!same_receipt && split_remote_identity_equal (op->resource, owned)) return split_store_conflict (error);
    }
  if (status != SQLITE_DONE) { storage_error (error); return FALSE; }
  return TRUE;
}

gboolean
gcal_conference_store_commit_split_future (GcalConferenceStore *self, GcalConferenceOperation *op,
                                           const char *future_revision, GError **error)
{
  if (!op->split_series || op->split_future_committed || op->split_source_committed ||
      op->calendar_committed || op->state == GCAL_CONFERENCE_OPERATION_DONE ||
      !op->split_actions || op->split_action_index != 1 ||
      !split_master_revision (future_revision, op->saved_event_uid) ||
      !g_strcmp0 (op->saved_event_uid, op->event_uid)) return split_store_conflict (error);
  g_autoptr (sqlite3_stmt) stmt = NULL;
  g_autofree char *payload = split_resource_payload (op->resource);
  GcalConferenceOperationState previous = op->state;
  /* The confirmed first action and "ready for the next one" are one durable
   * fact. Left as SAVING, a crash here would make recovery treat the next,
   * never-dispatched action as an unknown outcome. */
  op->split_future_committed = TRUE;
  op->state = GCAL_CONFERENCE_OPERATION_REMOTE_READY;
  if (!gcal_conference_operation_validate_split (op, error)) goto restore;
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    { storage_error (error); goto restore; }
  if (!split_source_owner_matches (self, op, error) || !split_future_resource_independent (self, op, error)) goto rollback;
  /* A receipt may only add a new branch, never overwrite/adopt another owner. */
  stmt = prepare (self, "SELECT 1 FROM ownership WHERE source_uid=?1 AND event_uid=?2", error);
  if (!stmt) goto rollback;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, op->saved_event_uid, -1, SQLITE_TRANSIENT);
  int status = sqlite3_step (stmt);
  if (status != SQLITE_DONE)
    { if (status == SQLITE_ROW) split_store_conflict (error); else storage_error (error); goto rollback; }
  g_clear_pointer (&stmt, sqlite3_finalize);
  if (payload)
    {
      stmt = prepare (self, "INSERT INTO ownership(source_uid,event_uid,rid,operation_uuid,revision,payload) VALUES(?1,?2,'',?3,?4,?5)", error);
      if (!stmt) goto rollback;
      sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 2, op->saved_event_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 3, op->uuid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 4, future_revision, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 5, payload, -1, SQLITE_TRANSIENT);
      if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
    }
  if (!save_operation_row (self, op, error)) goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  gcal_conference_operation_notify_state (op);
  g_signal_emit (self, changed_signal, 0);
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
restore:
  op->split_future_committed = FALSE;
  op->state = previous;
  return FALSE;
}

gboolean
gcal_conference_store_keep_staged_split_room (GcalConferenceStore *self, GcalConferenceOperation *op,
                                              const char *planned_uid, const char *planned_revision, GError **error)
{
  if (!op->split_series || !op->cancel_requested || op->split_future_committed || op->split_source_committed ||
      op->calendar_committed || op->state == GCAL_CONFERENCE_OPERATION_DONE || !op->split_actions ||
      op->split_action_index || !op->resource || (op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT) ||
      !planned_uid || !g_strcmp0 (planned_uid, op->event_uid) || !split_master_revision (planned_revision, planned_uid))
    return split_store_conflict (error);
  g_autoptr (sqlite3_stmt) stmt = NULL;
  g_autofree char *payload = split_resource_payload (op->resource);
  GcalConferenceOperationState previous = op->state;
  /* The room was made for a series never written: recorded as owned, under
   * its planned UID, for an explicit cleanup only. One durable fact with the
   * cancelled split. */
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  if (!payload || !gcal_conference_operation_validate_split (op, error)) { if (!payload) split_store_conflict (error); goto restore; }
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK)
    { storage_error (error); goto restore; }
  if (!split_future_resource_independent (self, op, error)) goto rollback;
  stmt = prepare (self, "SELECT 1 FROM ownership WHERE source_uid=?1 AND event_uid=?2", error);
  if (!stmt) goto rollback;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, planned_uid, -1, SQLITE_TRANSIENT);
  int status = sqlite3_step (stmt);
  if (status != SQLITE_DONE)
    { if (status == SQLITE_ROW) split_store_conflict (error); else storage_error (error); goto rollback; }
  g_clear_pointer (&stmt, sqlite3_finalize);
  stmt = prepare (self, "INSERT INTO ownership(source_uid,event_uid,rid,operation_uuid,revision,payload) VALUES(?1,?2,'',?3,?4,?5)", error);
  if (!stmt) goto rollback;
  sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 2, planned_uid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 3, op->uuid, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 4, planned_revision, -1, SQLITE_TRANSIENT);
  sqlite3_bind_text (stmt, 5, payload, -1, SQLITE_TRANSIENT);
  if (sqlite3_step (stmt) != SQLITE_DONE) { storage_error (error); goto rollback; }
  if (!save_operation_row (self, op, error)) goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  gcal_conference_operation_notify_state (op);
  g_signal_emit (self, changed_signal, 0);
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
restore:
  op->state = previous;
  return FALSE;
}

gboolean
gcal_conference_store_commit_split_source (GcalConferenceStore *self, GcalConferenceOperation *op,
                                           const char *past_revision, GError **error)
{
  if (!op->split_series || !op->split_future_committed || op->split_source_committed || op->calendar_committed ||
      !op->split_actions || op->split_action_index != g_variant_n_children (op->split_actions) ||
      (op->split_source_removed ? past_revision && *past_revision : !split_master_revision (past_revision, op->event_uid)))
    return split_store_conflict (error);
  g_autoptr (sqlite3_stmt) stmt = NULL;
  GcalConferenceOperationState previous = op->state;
  op->split_source_committed = TRUE;
  op->calendar_committed = TRUE;
  op->state = GCAL_CONFERENCE_OPERATION_COMMITTED;
  if (!gcal_conference_operation_validate_split (op, error)) goto restore;
  if (sqlite3_exec (self->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto restore; }
  if (!split_source_owner_matches (self, op, error)) goto rollback;
  if (op->previous_resource)
    {
      stmt = prepare (self, op->split_source_removed
        ? "DELETE FROM ownership WHERE source_uid=?1 AND event_uid=?2 AND rid=''"
        : "UPDATE ownership SET revision=?3,operation_uuid=?4 WHERE source_uid=?1 AND event_uid=?2 AND rid=''", error);
      if (!stmt) goto rollback;
      sqlite3_bind_text (stmt, 1, op->source_uid, -1, SQLITE_TRANSIENT);
      sqlite3_bind_text (stmt, 2, op->event_uid, -1, SQLITE_TRANSIENT);
      if (!op->split_source_removed)
        {
          sqlite3_bind_text (stmt, 3, past_revision, -1, SQLITE_TRANSIENT);
          sqlite3_bind_text (stmt, 4, op->uuid, -1, SQLITE_TRANSIENT);
        }
      if (sqlite3_step (stmt) != SQLITE_DONE || sqlite3_changes (self->db) != 1) { storage_error (error); goto rollback; }
    }
  if (!save_operation_row (self, op, error)) goto rollback;
  if (sqlite3_exec (self->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) { storage_error (error); goto rollback; }
  op->version++;
  gcal_conference_operation_notify_state (op);
  g_signal_emit (self, changed_signal, 0);
  return TRUE;
rollback:
  sqlite3_exec (self->db, "ROLLBACK", NULL, NULL, NULL);
restore:
  op->split_source_committed = FALSE;
  op->calendar_committed = FALSE;
  op->state = previous;
  return FALSE;
}
