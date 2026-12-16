/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-store.h"
#include "gcal-calendar-write.h"
#include <glib/gstdio.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#define CONNECTION "887a2fba-60a5-4f88-91ce-c1a113f2732b"
#define BEFORE "BEGIN:VEVENT\r\nUID:original\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=4\r\nSUMMARY:Original\r\nEND:VEVENT\r\n"
#define PAST "BEGIN:VEVENT\r\nUID:original\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nSUMMARY:Original\r\nEND:VEVENT\r\n"
#define FUTURE "BEGIN:VEVENT\r\nUID:future-plan\r\nDTSTART:20261119T150000Z\r\nDTEND:20261119T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nSUMMARY:Future\r\nEND:VEVENT\r\n"
#define ACTUAL "BEGIN:VEVENT\r\nUID:future-confirmed\r\nDTSTART:20261119T150000Z\r\nDTEND:20261119T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nSUMMARY:Future\r\nEND:VEVENT\r\n"

typedef struct { char *directory, *path; GcalConferenceStore *store; } Fixture;
static void setup (Fixture *f, gconstpointer data)
{
  f->directory = g_dir_make_tmp ("gcal-split-store-XXXXXX", NULL);
  f->path = g_build_filename (f->directory, "conference.db", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  g_assert_nonnull (f->store);
}
static void teardown (Fixture *f, gconstpointer data)
{
  g_clear_object (&f->store);
  GDir *directory = g_dir_open (f->directory, 0, NULL);
  const char *name;
  while ((name = g_dir_read_name (directory)))
    { g_autofree char *path = g_build_filename (f->directory, name, NULL); g_unlink (path); }
  g_dir_close (directory); g_rmdir (f->directory);
  g_free (f->path); g_free (f->directory);
}
static char *set (const char *event)
{
  return *event ? g_strconcat ("BEGIN:VCALENDAR\r\nVERSION:2.0\r\n", event, "END:VCALENDAR\r\n", NULL) : g_strdup ("");
}
static GcalConferenceResource *room (const char *id)
{
  GcalConferenceResource *r = gcal_conference_resource_new ("zoom", CONNECTION, "host", "issuer", id, "https://zoom.us/j/123", NULL);
  r->capabilities = GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  return r;
}
static GVariant *actions (gboolean removed)
{
  GVariantBuilder array, action;
  g_variant_builder_init (&array, G_VARIANT_TYPE ("aa{sv}"));
  for (guint i = 0; i < 2; i++)
    {
      g_variant_builder_init (&action, G_VARIANT_TYPE_VARDICT);
      g_variant_builder_add (&action, "{sv}", "branch", g_variant_new_string (i ? "source" : "future"));
      g_variant_builder_add (&action, "{sv}", "kind", g_variant_new_uint32 (i ? removed ? GCAL_CALENDAR_WRITE_REMOVE : GCAL_CALENDAR_WRITE_UPDATE : GCAL_CALENDAR_WRITE_CREATE));
      g_variant_builder_add (&action, "{sv}", "mod", g_variant_new_uint32 (GCAL_RECURRENCE_MOD_ALL));
      g_variant_builder_add (&action, "{sv}", "uid", g_variant_new_string (i ? "original" : "future-plan"));
      g_variant_builder_add (&action, "{sv}", "rid", g_variant_new_string (""));
      g_variant_builder_add (&action, "{sv}", "before_ics", g_variant_new_string (i ? BEFORE : ""));
      g_variant_builder_add (&action, "{sv}", "desired_ics", g_variant_new_string (i ? removed ? "" : PAST : FUTURE));
      g_variant_builder_add (&action, "{sv}", "calendar_bound", g_variant_new_boolean (FALSE));
      g_variant_builder_add_value (&array, g_variant_builder_end (&action));
    }
  return g_variant_ref_sink (g_variant_builder_end (&array));
}
static GcalConferenceOperation *split (gboolean removed)
{
  GcalConferenceOperation *op = gcal_conference_operation_new ();
  op->source_uid = g_strdup ("calendar"); op->target_uid = g_strdup ("calendar");
  op->event_uid = g_strdup ("original"); op->saved_event_uid = g_strdup ("future-confirmed"); op->recurrence_id = g_strdup ("");
  op->account_key = g_strdup ("source:calendar"); op->connection_uuid = g_strdup (CONNECTION);
  op->before_ics = g_strdup (BEFORE); op->desired_ics = g_strdup (FUTURE);
  op->mod = GCAL_RECURRENCE_MOD_ALL; op->write_kind = GCAL_CALENDAR_WRITE_UPDATE;
  op->split_series = TRUE; op->split_source_removed = removed;
  op->split_before_set_ics = set (BEFORE); op->split_past_set_ics = set (removed ? "" : PAST); op->split_future_set_ics = set (FUTURE);
  op->split_actions = actions (removed);
  op->previous_resource = room ("old-room"); op->resource = room ("new-room");
  return op;
}
static void seed (Fixture *f, GcalConferenceOperation *op)
{
  g_autoptr (GcalConferenceOperation) old = gcal_conference_operation_new ();
  old->source_uid = g_strdup ("calendar"); old->event_uid = g_strdup ("original"); old->recurrence_id = g_strdup ("");
  old->desired_ics = g_strdup (BEFORE); old->resource = gcal_conference_resource_copy (op->previous_resource);
  g_assert_true (gcal_conference_store_save_operation (f->store, old, NULL));
  g_assert_true (gcal_conference_store_commit_saved (f->store, old, NULL));
  old->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, old, NULL));
}
static void progress (Fixture *f, gconstpointer data)
{
  gboolean removed = GPOINTER_TO_INT (data);
  g_autoptr (GcalConferenceOperation) op = split (removed);
  seed (f, op);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  op->split_action_index = 1;
  g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  g_assert_true (op->split_future_committed); g_assert_false (op->calendar_committed);
  g_autoptr (GcalConferenceResource) past = gcal_conference_store_lookup_owned (f->store, "calendar", "original", "", NULL, NULL);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "calendar", "future-confirmed", "", NULL, NULL);
  g_assert_cmpstr (past->remote_id, ==, "old-room"); g_assert_cmpstr (future->remote_id, ==, "new-room");
  g_clear_object (&f->store);
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL);
  g_autoptr (GcalConferenceOperation) loaded = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_true (loaded->split_future_committed); g_assert_false (loaded->split_source_committed);
  g_assert_cmpuint (loaded->split_action_index, ==, 1);
  loaded->split_action_index = 2;
  g_assert_true (gcal_conference_store_commit_split_source (f->store, loaded, removed ? NULL : PAST, NULL));
  g_assert_true (loaded->split_source_committed); g_assert_true (loaded->calendar_committed);
  g_clear_pointer (&past, gcal_conference_resource_free);
  g_autofree char *revision = NULL;
  past = gcal_conference_store_lookup_owned (f->store, "calendar", "original", "", &revision, NULL);
  if (removed) g_assert_null (past);
  else { g_assert_cmpstr (past->remote_id, ==, "old-room"); g_assert_cmpstr (revision, ==, PAST); }
  loaded->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, loaded, NULL));
}
static void ordinary_commit_rejects_split (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  seed (f, op); g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_commit_saved (f->store, op, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_false (op->calendar_committed);
}
static GVariant *change_action (GVariant *array, guint index, const char *key, GVariant *value)
{
  GVariantBuilder result;
  g_variant_builder_init (&result, G_VARIANT_TYPE ("aa{sv}"));
  for (guint i = 0; i < g_variant_n_children (array); i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (array, i);
      if (i == index)
        { GVariantDict dict; g_variant_dict_init (&dict, action); g_variant_dict_insert_value (&dict, key, value); g_variant_builder_add_value (&result, g_variant_dict_end (&dict)); }
      else g_variant_builder_add_value (&result, action);
    }
  return g_variant_ref_sink (g_variant_builder_end (&result));
}
static void invalid_plan (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  GVariant *replacement = NULL;
  switch (variant)
    {
    case 0: replacement = change_action (op->split_actions, 0, "uid", g_variant_new_string ("injected-third-uid")); break;
    case 1: replacement = change_action (op->split_actions, 0, "calendar_uid", g_variant_new_string ("other-calendar")); break;
    case 2: replacement = change_action (op->split_actions, 0, "mod", g_variant_new_uint32 (GCAL_RECURRENCE_MOD_THIS_AND_FUTURE)); break;
    case 3: replacement = change_action (op->split_actions, 0, "desired_ics", g_variant_new_string (BEFORE)); break;
    case 4: g_free (op->target_uid); op->target_uid = g_strdup ("another-calendar"); break;
    case 5: op->split_action_index = 9; break;
    case 6: op->calendar_committed = TRUE; break;
    case 7: op->state = GCAL_CONFERENCE_OPERATION_DONE; break;
    case 8: op->split_source_committed = TRUE; break;
    case 9: g_free (op->split_before_set_ics); op->split_before_set_ics = set (FUTURE); break;
    case 10: replacement = change_action (op->split_actions, 1, "mod", g_variant_new_uint32 (GCAL_RECURRENCE_MOD_ONLY_THIS_STORED)); break;
    case 11: replacement = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE_VARDICT, NULL, 0)); break;
    case 12: replacement = change_action (op->split_actions, 1, "calendar_bound", g_variant_new_boolean (TRUE)); break;
    }
  if (replacement) { g_variant_unref (op->split_actions); op->split_actions = replacement; }
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_save_operation (f->store, op, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_cmpuint (op->version, ==, 0);
}
/* Journaled ICS sets are read back on restart (split_parse_set in the
 * manager); the store must refuse sets that are not one coherent series, so
 * a damaged or hostile text never reaches that parser as a plan. */
static void malformed_split_sets (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  const char *other = "BEGIN:VEVENT\r\nUID:other\r\nRECURRENCE-ID:20261126T150000Z\r\nDTSTART:20261126T150000Z\r\nEND:VEVENT\r\n";
  const char *orphan = "BEGIN:VEVENT\r\nUID:original\r\nRECURRENCE-ID:20261112T150000Z\r\nDTSTART:20261112T150000Z\r\nEND:VEVENT\r\n";
  g_autofree char *text = NULL;
  switch (variant)
    {
    case 0: g_free (op->split_before_set_ics); op->split_before_set_ics = g_strdup ("this is not an iCalendar object"); break;
    case 1: g_free (op->split_future_set_ics); op->split_future_set_ics = g_strdup ("BEGIN:VEVENT\r\nDTSTART:20261119T150000Z\r\nEND:VEVENT\r\n"); break; /* No UID. */
    case 2: g_free (op->split_past_set_ics); op->split_past_set_ics = g_strdup ("\x01\x02\xff\xfe not text"); break;
    case 3: /* Oversized garbage, 1 MiB. */
      g_free (op->split_future_set_ics); op->split_future_set_ics = g_malloc (1 << 20);
      memset (op->split_future_set_ics, 'X', (1 << 20) - 1); op->split_future_set_ics[(1 << 20) - 1] = '\0'; break;
    case 4: /* The same meeting twice. */
      text = g_strconcat (FUTURE, FUTURE, NULL); g_free (op->split_future_set_ics); op->split_future_set_ics = set (text); break;
    case 5: /* Two UIDs in one set. */
      text = g_strconcat (FUTURE, other, NULL); g_free (op->split_future_set_ics); op->split_future_set_ics = set (text); break;
    case 6: /* An exclusion rule is not supported. */
      text = g_strdup ("BEGIN:VEVENT\r\nUID:future-plan\r\nDTSTART:20261119T150000Z\r\nRRULE:FREQ=DAILY;COUNT=3\r\nEXRULE:FREQ=WEEKLY\r\nEND:VEVENT\r\n");
      g_free (op->split_future_set_ics); op->split_future_set_ics = set (text); break;
    case 7: /* More actions than any split plans. */
      {
        GVariantBuilder array;
        g_autoptr (GVariant) first = g_variant_get_child_value (op->split_actions, 0);
        g_variant_builder_init (&array, G_VARIANT_TYPE ("aa{sv}"));
        for (guint i = 0; i < 4097; i++) g_variant_builder_add_value (&array, first);
        g_variant_unref (op->split_actions); op->split_actions = g_variant_ref_sink (g_variant_builder_end (&array));
      }
      break;
    case 8: /* The past series must keep the source UID. */
      text = g_strdup ("BEGIN:VEVENT\r\nUID:someone-else\r\nDTSTART:20261105T150000Z\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nEND:VEVENT\r\n");
      g_free (op->split_past_set_ics); op->split_past_set_ics = set (text); break;
    case 9: /* An override with no series master. */
      g_free (op->split_before_set_ics); op->split_before_set_ics = set (orphan); break;
    }
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_save_operation (f->store, op, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_assert_cmpuint (op->version, ==, 0);
}
static void nullable_plan_and_legacy_defaults (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  g_clear_pointer (&op->split_actions, g_variant_unref);
  const guint states[] = { GCAL_CONFERENCE_OPERATION_PREPARED, GCAL_CONFERENCE_OPERATION_CREATING,
    GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN, GCAL_CONFERENCE_OPERATION_REMOTE_READY,
    GCAL_CONFERENCE_OPERATION_SAVING, GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION };
  for (guint i = 0; i < G_N_ELEMENTS (states); i++)
    {
      op->state = states[i];
      g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
      g_autoptr (GcalConferenceOperation) loaded = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
      g_assert_nonnull (loaded); g_assert_true (loaded->split_series); g_assert_null (loaded->split_actions);
    }
  op->state = GCAL_CONFERENCE_OPERATION_PREPARED;
  op->split_actions = actions (FALSE);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GVariant) value = gcal_conference_operation_serialize (op);
  GVariantDict dict; g_variant_dict_init (&dict, value);
  const char *fields[] = {"split_series", "split_source_removed", "split_future_committed", "split_source_committed", "split_action_index", "split_actions", "split_before_set_ics", "split_past_set_ics", "split_future_set_ics"};
  for (guint i = 0; i < G_N_ELEMENTS (fields); i++) g_variant_dict_remove (&dict, fields[i]);
  g_autoptr (GVariant) old = g_variant_ref_sink (g_variant_dict_end (&dict));
  g_autoptr (GcalConferenceOperation) legacy = gcal_conference_operation_deserialize (old, NULL);
  g_assert_nonnull (legacy); g_assert_false (legacy->split_series); g_assert_null (legacy->split_actions);
}
static void immutable_plan (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  if (variant == 3) seed (f, op);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GVariant) original = g_variant_ref (op->split_actions);
  if (variant == 0)
    {
      /* Semantically identical ICS is a valid plan, but frozen action bytes
       * still cannot be replaced after they have been persisted. */
      const char *reordered = "BEGIN:VEVENT\r\nSUMMARY:Future\r\nUID:future-plan\r\nDTSTART:20261119T150000Z\r\nDTEND:20261119T160000Z\r\nRRULE:FREQ=WEEKLY;COUNT=2\r\nEND:VEVENT\r\n";
      GVariant *changed = change_action (original, 0, "desired_ics", g_variant_new_string (reordered));
      g_variant_unref (op->split_actions); op->split_actions = changed;
    }
  else if (variant == 1) { g_free (op->connection_uuid); op->connection_uuid = g_strdup ("a9e385ba-118a-477a-a2ac-3af877c93bfb"); }
  else if (variant == 2) { g_free (op->previous_resource->owner_subject); op->previous_resource->owner_subject = g_strdup ("another-owner"); }
  else
    {
      op->split_action_index = 1; g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
      g_free (op->resource->remote_id); op->resource->remote_id = g_strdup ("different-room");
    }
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_save_operation (f->store, op, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_autoptr (GcalConferenceOperation) loaded = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_true (g_variant_equal (loaded->split_actions, original));
}
static void no_false_completion (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  seed (f, op); g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT); g_clear_error (&error);
  op->split_action_index = 1;
  g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  g_assert_false (gcal_conference_store_commit_split_source (f->store, op, PAST, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_false (op->calendar_committed); g_assert_false (op->split_source_committed);
}
static void commit_rollback (Fixture *f, gconstpointer data)
{
  gboolean source = GPOINTER_TO_INT (data);
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  seed (f, op); g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  op->split_action_index = 1;
  if (source) g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  sqlite3 *db = NULL; g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "CREATE TRIGGER reject_split BEFORE UPDATE ON operations BEGIN SELECT RAISE(FAIL,'test failure'); END", NULL, NULL, NULL), ==, SQLITE_OK);
  if (source) op->split_action_index = 2;
  g_autoptr (GError) error = NULL;
  g_assert_false (source ? gcal_conference_store_commit_split_source (f->store, op, PAST, &error)
                        : gcal_conference_store_commit_split_future (f->store, op, ACTUAL, &error));
  g_assert_nonnull (error); g_assert_false (op->calendar_committed); g_assert_false (op->split_source_committed);
  g_assert_cmpint (op->split_future_committed, ==, source);
  g_autoptr (GcalConferenceOperation) stored = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpuint (stored->split_action_index, ==, source ? 1 : 0);
  g_autofree char *revision = NULL;
  g_autoptr (GcalConferenceResource) old = gcal_conference_store_lookup_owned (f->store, "calendar", "original", "", &revision, NULL);
  g_assert_nonnull (old); g_assert_cmpstr (revision, ==, BEFORE);
  g_autoptr (GcalConferenceResource) future = gcal_conference_store_lookup_owned (f->store, "calendar", "future-confirmed", "", NULL, NULL);
  g_assert_cmpint (future != NULL, ==, source);
  sqlite3_close (db);
}
static void unowned_branches (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  g_clear_pointer (&op->previous_resource, gcal_conference_resource_free);
  if (GPOINTER_TO_INT (data)) g_clear_pointer (&op->resource, gcal_conference_resource_free);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  op->split_action_index = 1;
  g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  op->split_action_index = 2;
  g_assert_true (gcal_conference_store_commit_split_source (f->store, op, PAST, NULL));
  g_autoptr (GPtrArray) owned = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (owned->len, ==, GPOINTER_TO_INT (data) ? 0 : 1);
}
static void schema4_backup (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE); seed (f, op);
  g_clear_object (&f->store);
  sqlite3 *db = NULL; g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_exec (db, "PRAGMA user_version=4", NULL, NULL, NULL), ==, SQLITE_OK); sqlite3_close (db);
  g_autofree char *base = g_strconcat (f->path, ".schema4-backup", NULL);
  g_autofree char *sentinel = g_build_filename (f->directory, "sentinel", NULL);
  if (GPOINTER_TO_INT (data))
    { g_assert_true (g_file_set_contents (sentinel, "keep", -1, NULL)); g_assert_cmpint (symlink (sentinel, base), ==, 0); }
  g_autoptr (GFile) file = g_file_new_for_path (f->path);
  f->store = gcal_conference_store_new (file, NULL); g_assert_nonnull (f->store);
  GDir *directory = g_dir_open (f->directory, 0, NULL); const char *name; guint backups = 0;
  while ((name = g_dir_read_name (directory)))
    if (g_str_has_prefix (name, "conference.db.schema4-backup"))
      {
        g_autofree char *path = g_build_filename (f->directory, name, NULL);
        struct stat statbuf; g_assert_cmpint (lstat (path, &statbuf), ==, 0);
        if (S_ISLNK (statbuf.st_mode)) continue;
        backups++; g_assert_true (S_ISREG (statbuf.st_mode)); g_assert_cmpuint (statbuf.st_uid, ==, geteuid ()); g_assert_cmpuint (statbuf.st_mode & 0777, ==, 0600);
        g_assert_cmpint (sqlite3_open_v2 (path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
        sqlite3_stmt *stmt = NULL; sqlite3_prepare_v2 (db, "PRAGMA user_version", -1, &stmt, NULL); g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW); g_assert_cmpint (sqlite3_column_int (stmt, 0), ==, 4); sqlite3_finalize (stmt);
        sqlite3_prepare_v2 (db, "SELECT count(*) FROM ownership", -1, &stmt, NULL); g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW); g_assert_cmpint (sqlite3_column_int (stmt, 0), ==, 1); sqlite3_finalize (stmt); sqlite3_close (db);
      }
  g_dir_close (directory); g_assert_cmpuint (backups, ==, 1);
  if (GPOINTER_TO_INT (data)) { g_autofree char *contents = NULL; g_file_get_contents (sentinel, &contents, NULL, NULL); g_assert_cmpstr (contents, ==, "keep"); }
  g_assert_cmpint (sqlite3_open_v2 (f->path, &db, SQLITE_OPEN_READONLY, NULL), ==, SQLITE_OK);
  sqlite3_stmt *stmt = NULL; sqlite3_prepare_v2 (db, "PRAGMA user_version", -1, &stmt, NULL); g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW); g_assert_cmpint (sqlite3_column_int (stmt, 0), ==, 5); sqlite3_finalize (stmt); sqlite3_close (db);
}
static void add_action (GVariantBuilder *array, const char *branch, guint kind, guint mod, const char *uid, const char *rid, const char *old, const char *desired)
{
  GVariantBuilder action;
  g_variant_builder_init (&action, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&action, "{sv}", "branch", g_variant_new_string (branch));
  g_variant_builder_add (&action, "{sv}", "kind", g_variant_new_uint32 (kind));
  g_variant_builder_add (&action, "{sv}", "mod", g_variant_new_uint32 (mod));
  g_variant_builder_add (&action, "{sv}", "uid", g_variant_new_string (uid));
  g_variant_builder_add (&action, "{sv}", "rid", g_variant_new_string (rid));
  g_variant_builder_add (&action, "{sv}", "before_ics", g_variant_new_string (old));
  g_variant_builder_add (&action, "{sv}", "desired_ics", g_variant_new_string (desired));
  g_variant_builder_add (&action, "{sv}", "calendar_bound", g_variant_new_boolean (FALSE));
  g_variant_builder_add_value (array, g_variant_builder_end (&action));
}
static void exception_action_progress (Fixture *f, gconstpointer data)
{
  const char *old_exception = "BEGIN:VEVENT\r\nUID:original\r\nRECURRENCE-ID:20261126T150000Z\r\nDTSTART:20261126T160000Z\r\nDTEND:20261126T170000Z\r\nSUMMARY:Private override\r\nEND:VEVENT\r\n";
  const char *new_exception = "BEGIN:VEVENT\r\nUID:future-plan\r\nRECURRENCE-ID:20261126T150000Z\r\nDTSTART:20261126T160000Z\r\nDTEND:20261126T170000Z\r\nSUMMARY:Private override\r\nEND:VEVENT\r\n";
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  g_autofree char *before_events = g_strconcat (BEFORE, old_exception, NULL);
  g_autofree char *future_events = g_strconcat (FUTURE, new_exception, NULL);
  g_free (op->split_before_set_ics); op->split_before_set_ics = set (before_events);
  g_free (op->split_future_set_ics); op->split_future_set_ics = set (future_events);
  GVariantBuilder array; g_variant_builder_init (&array, G_VARIANT_TYPE ("aa{sv}"));
  add_action (&array, "future", GCAL_CALENDAR_WRITE_CREATE, GCAL_RECURRENCE_MOD_ALL, "future-plan", "", "", FUTURE);
  add_action (&array, "future", GCAL_CALENDAR_WRITE_CREATE, GCAL_RECURRENCE_MOD_THIS_ONLY, "future-plan", "20261126T150000Z", "", new_exception);
  add_action (&array, "source", GCAL_CALENDAR_WRITE_UPDATE, GCAL_RECURRENCE_MOD_ALL, "original", "", BEFORE, PAST);
  add_action (&array, "source", GCAL_CALENDAR_WRITE_REMOVE, GCAL_RECURRENCE_MOD_ONLY_THIS_STORED, "original", "20261126T150000Z", old_exception, "");
  g_variant_unref (op->split_actions); op->split_actions = g_variant_ref_sink (g_variant_builder_end (&array));
  seed (f, op); g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  op->split_action_index = 1; g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  op->split_action_index = 4;
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_commit_split_source (f->store, op, PAST, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_false (op->calendar_committed); g_assert_false (op->split_source_committed);
  op->split_action_index = 2; g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GcalConferenceOperation) reopened = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  g_assert_cmpuint (reopened->split_action_index, ==, 2); g_assert_false (reopened->calendar_committed);
  reopened->split_action_index = 3; g_assert_true (gcal_conference_store_save_operation (f->store, reopened, NULL));
  reopened->split_action_index = 4; g_assert_true (gcal_conference_store_commit_split_source (f->store, reopened, PAST, NULL));
  g_assert_true (reopened->calendar_committed);
}
static void stale_branch_writer (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  seed (f, op); g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_autoptr (GcalConferenceOperation) stale = gcal_conference_store_load_operation (f->store, op->uuid, NULL);
  op->split_action_index = 1; g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  stale->split_action_index = 1;
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_commit_split_future (f->store, stale, ACTUAL, &error));
  g_assert_nonnull (error); g_assert_false (stale->split_future_committed);
  g_autoptr (GPtrArray) owned = gcal_conference_store_list_owned (f->store, NULL);
  g_assert_cmpuint (owned->len, ==, 2);
}
static void preplan_identity_immutable (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  g_clear_pointer (&op->split_actions, g_variant_unref);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  g_free (op->split_before_set_ics); op->split_before_set_ics = set (PAST);
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_save_operation (f->store, op, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
}
static void receipt_action_route (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  gboolean bound = variant != 2;
  if (variant == 1) g_clear_pointer (&op->resource, gcal_conference_resource_free);
  if (variant >= 2) op->resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT;
  GVariant *updated = change_action (op->split_actions, 0, "calendar_bound", g_variant_new_boolean (bound));
  g_variant_unref (op->split_actions); op->split_actions = updated;
  g_autoptr (GError) error = NULL;
  gboolean saved = gcal_conference_store_save_operation (f->store, op, &error);
  if (variant < 3)
    {
      g_assert_false (saved);
      g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
      g_assert_cmpuint (op->version, ==, 0);
    }
  else { g_assert_true (saved); g_assert_no_error (error); }
}

static void
count_store_changed (GcalConferenceStore *store, gpointer data)
{
  (*(guint *) data)++;
}

static void independent_resource_identity (Fixture *f, gconstpointer data)
{
  guint variant = GPOINTER_TO_UINT (data);
  g_autoptr (GcalConferenceOperation) op = split (FALSE);
  if (variant != 1 && variant != 5 && variant != 6)
    { g_free (op->resource->remote_id); op->resource->remote_id = g_strdup (op->previous_resource->remote_id); }
  g_free (op->resource->connection_uuid); op->resource->connection_uuid = g_strdup ("a9e385ba-118a-477a-a2ac-3af877c93bfb");
  g_free (op->connection_uuid); op->connection_uuid = g_strdup (op->resource->connection_uuid);
  g_free (op->resource->join_uri); op->resource->join_uri = g_strdup ("https://zoom.us/j/123?pwd=rotated");
  if (variant == 2) { g_free (op->resource->owner_subject); op->resource->owner_subject = g_strdup ("different-host"); }
  if (variant == 3) { g_free (op->resource->provider_id); op->resource->provider_id = g_strdup ("teams"); }
  if (variant == 4) { g_free (op->resource->owner_issuer); op->resource->owner_issuer = g_strdup ("different-organization"); }
  seed (f, op);
  if (variant == 1 || variant == 5 || variant == 6)
    {
      guint changed = 0;
      gulong sig = g_signal_connect (f->store, "changed", G_CALLBACK (count_store_changed), &changed);
      g_autoptr (GcalConferenceOperation) other = gcal_conference_operation_new ();
      other->source_uid = g_strdup ("other-calendar"); other->event_uid = g_strdup ("other-event");
      other->recurrence_id = g_strdup (variant == 6 ? "20261112T150000Z" : "");
      other->desired_ics = g_strdup ("BEGIN:VEVENT\r\nUID:other-event\r\nDTSTART:20261105T150000Z\r\nDTEND:20261105T160000Z\r\nEND:VEVENT\r\n");
      other->resource = gcal_conference_resource_copy (op->resource);
      g_free (other->resource->connection_uuid); other->resource->connection_uuid = g_strdup (CONNECTION);
      if (variant == 5) { g_free (other->resource->owner_subject); other->resource->owner_subject = g_strdup ("unrelated-host"); }
      g_assert_true (gcal_conference_store_save_operation (f->store, other, NULL));
      g_assert_true (gcal_conference_store_commit_saved (f->store, other, NULL));
      g_assert_cmpuint (changed, ==, 1);
      g_signal_handler_disconnect (f->store, sig);
      other->state = GCAL_CONFERENCE_OPERATION_DONE; g_assert_true (gcal_conference_store_save_operation (f->store, other, NULL));
    }
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  op->split_action_index = 1;
  g_autoptr (GError) error = NULL;
  gboolean committed = gcal_conference_store_commit_split_future (f->store, op, ACTUAL, &error);
  if (variant < 2 || variant == 6)
    {
      g_assert_false (committed); g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
      g_assert_false (op->split_future_committed); g_assert_false (op->calendar_committed);
      g_assert_null (gcal_conference_store_lookup_owned (f->store, "calendar", "future-confirmed", "", NULL, NULL));
    }
  else { g_assert_true (committed); g_assert_no_error (error); }
}

#define OTHER "a9e385ba-118a-477a-a2ac-3af877c93bfb"
static void damage (Fixture *f, const char *event_uid)
{
  sqlite3 *db = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  char *sql = sqlite3_mprintf ("UPDATE ownership SET payload='damaged' WHERE event_uid=%Q", event_uid);
  g_assert_cmpint (sqlite3_exec (db, sql, NULL, NULL, NULL), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_changes (db), ==, 1);
  sqlite3_free (sql);
  sqlite3_close (db);
}
static guint rows_for (Fixture *f, const char *event_uid)
{
  sqlite3 *db = NULL; sqlite3_stmt *stmt = NULL;
  g_assert_cmpint (sqlite3_open (f->path, &db), ==, SQLITE_OK);
  g_assert_cmpint (sqlite3_prepare_v2 (db, "SELECT count(*) FROM ownership WHERE event_uid=?1", -1, &stmt, NULL), ==, SQLITE_OK);
  sqlite3_bind_text (stmt, 1, event_uid, -1, SQLITE_TRANSIENT);
  g_assert_cmpint (sqlite3_step (stmt), ==, SQLITE_ROW);
  guint count = sqlite3_column_int (stmt, 0);
  sqlite3_finalize (stmt); sqlite3_close (db);
  return count;
}
/* A finished split: the original series' record (identity CONNECTION) is re-pointed to the
 * split operation, whose own conference (if any) belongs to OTHER. */
static GcalConferenceOperation *finished_split (Fixture *f, gboolean future_conference)
{
  for (guint i = 0; i < 2; i++)
    {
      g_autoptr (GcalConferenceConnection) connection = gcal_conference_connection_new (i ? OTHER : CONNECTION, "zoom", i ? "other" : "host", "issuer", "", "", NULL);
      g_assert_true (gcal_conference_store_put_connection (f->store, connection, NULL));
    }
  GcalConferenceOperation *op = split (FALSE);
  g_clear_pointer (&op->resource, gcal_conference_resource_free);
  if (future_conference)
    {
      op->resource = room ("new-room");
      g_free (op->resource->connection_uuid);
      op->resource->connection_uuid = g_strdup (OTHER);
    }
  seed (f, op);
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  op->split_action_index = 1;
  g_assert_true (gcal_conference_store_commit_split_future (f->store, op, ACTUAL, NULL));
  op->split_action_index = 2;
  g_assert_true (gcal_conference_store_commit_split_source (f->store, op, PAST, NULL));
  op->state = GCAL_CONFERENCE_OPERATION_DONE;
  g_assert_true (gcal_conference_store_save_operation (f->store, op, NULL));
  return op;
}
static void damaged_split_records (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = finished_split (f, TRUE);
  damage (f, "original");
  damage (f, "future-confirmed");
  /* Each damaged record keeps the identity its key says: the original series' conference, the future's own. */
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, CONNECTION));
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, OTHER));
  g_assert_true (gcal_conference_store_disconnect (f->store, OTHER, NULL));
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_remove_connection (f->store, OTHER, FALSE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  /* Remove Anyway on the future's identity never touches the original series' record. */
  g_assert_true (gcal_conference_store_remove_connection (f->store, OTHER, TRUE, NULL));
  g_assert_cmpuint (rows_for (f, "future-confirmed"), ==, 0);
  g_assert_cmpuint (rows_for (f, "original"), ==, 1);
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, CONNECTION));
  g_assert_true (gcal_conference_store_disconnect (f->store, CONNECTION, NULL));
  g_assert_true (gcal_conference_store_remove_connection (f->store, CONNECTION, TRUE, NULL));
  g_assert_cmpuint (rows_for (f, "original"), ==, 0);
}
static void damaged_split_without_future_conference (Fixture *f, gconstpointer data)
{
  g_autoptr (GcalConferenceOperation) op = finished_split (f, FALSE);
  damage (f, "original");
  /* The split operation has no conference of its own; the record is still the original identity's. */
  g_assert_true (gcal_conference_store_has_owned_meetings (f->store, CONNECTION));
  g_assert_false (gcal_conference_store_has_owned_meetings (f->store, OTHER));
  g_assert_true (gcal_conference_store_disconnect (f->store, OTHER, NULL));
  g_assert_true (gcal_conference_store_remove_connection (f->store, OTHER, FALSE, NULL));
  g_assert_cmpuint (rows_for (f, "original"), ==, 1);
  g_assert_true (gcal_conference_store_disconnect (f->store, CONNECTION, NULL));
  g_autoptr (GError) error = NULL;
  g_assert_false (gcal_conference_store_remove_connection (f->store, CONNECTION, FALSE, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_assert_true (gcal_conference_store_remove_connection (f->store, CONNECTION, TRUE, NULL));
  g_assert_cmpuint (rows_for (f, "original"), ==, 0);
}
int main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add ("/split-store/progress-retains-past", Fixture, NULL, setup, progress, teardown);
  g_test_add ("/split-store/damaged-split-records", Fixture, NULL, setup, damaged_split_records, teardown);
  g_test_add ("/split-store/damaged-split-without-future-conference", Fixture, NULL, setup, damaged_split_without_future_conference, teardown);
  g_test_add ("/split-store/progress-removes-past", Fixture, GINT_TO_POINTER (TRUE), setup, progress, teardown);
  g_test_add ("/split-store/no-ordinary-commit", Fixture, NULL, setup, ordinary_commit_rejects_split, teardown);
  for (guint i = 0; i < 13; i++) { g_autofree char *path = g_strdup_printf ("/split-store/invalid-plan/%u", i); g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, invalid_plan, teardown); }
  for (guint i = 0; i < 10; i++) { g_autofree char *path = g_strdup_printf ("/split-store/malformed-sets/%u", i); g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, malformed_split_sets, teardown); }
  g_test_add ("/split-store/nullable-plan-and-legacy-defaults", Fixture, NULL, setup, nullable_plan_and_legacy_defaults, teardown);
  g_test_add ("/split-store/immutable-plan", Fixture, NULL, setup, immutable_plan, teardown);
  g_test_add ("/split-store/no-false-completion", Fixture, NULL, setup, no_false_completion, teardown);
  g_test_add ("/split-store/future-rollback", Fixture, NULL, setup, commit_rollback, teardown);
  g_test_add ("/split-store/source-rollback", Fixture, GINT_TO_POINTER (TRUE), setup, commit_rollback, teardown);
  g_test_add ("/split-store/ordinary-source", Fixture, NULL, setup, unowned_branches, teardown);
  g_test_add ("/split-store/no-conferences", Fixture, GINT_TO_POINTER (TRUE), setup, unowned_branches, teardown);
  g_test_add ("/split-store/schema4-backup", Fixture, NULL, setup, schema4_backup, teardown);
  g_test_add ("/split-store/schema4-backup-leaf-symlink", Fixture, GINT_TO_POINTER (TRUE), setup, schema4_backup, teardown);
  g_test_add ("/split-store/exception-progress-only-stored-remove", Fixture, NULL, setup, exception_action_progress, teardown);
  g_test_add ("/split-store/stale-branch-writer", Fixture, NULL, setup, stale_branch_writer, teardown);
  g_test_add ("/split-store/preplan-source-immutable", Fixture, NULL, setup, preplan_identity_immutable, teardown);
  for (guint i = 1; i <= 3; i++)
    { g_autofree char *path = g_strdup_printf ("/split-store/immutable-owner/%u", i); g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, immutable_plan, teardown); }
  g_test_add ("/split-store/route-mismatch/standalone-bound", Fixture, GUINT_TO_POINTER (0), setup, receipt_action_route, teardown);
  g_test_add ("/split-store/route-mismatch/no-resource-bound", Fixture, GUINT_TO_POINTER (1), setup, receipt_action_route, teardown);
  g_test_add ("/split-store/route-mismatch/calendar-resource-unbound", Fixture, GUINT_TO_POINTER (2), setup, receipt_action_route, teardown);
  g_test_add ("/split-store/calendar-resource-bound", Fixture, GUINT_TO_POINTER (3), setup, receipt_action_route, teardown);
  for (guint i = 0; i < 7; i++)
    { g_autofree char *path = g_strdup_printf ("/split-store/resource-independence/%u", i); g_test_add (path, Fixture, GUINT_TO_POINTER (i), setup, independent_resource_identity, teardown); }
  return g_test_run ();
}
