/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-web-sessions.h"
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct
{
  WebKitNetworkSession *session;
  gboolean busy;
} Profile;
struct _GcalConferenceWebSessions
{
  GObject parent_instance;
  char *root;
  GHashTable *profiles;
};
G_DEFINE_FINAL_TYPE (GcalConferenceWebSessions, gcal_conference_web_sessions, G_TYPE_OBJECT)
/* Weak entries do not prolong the lifetime of browser processes. */
static GHashTable *roots;
static void
weak_free (GWeakRef *ref)
{
  g_weak_ref_clear (ref);
  g_free (ref);
}
static void
profile_free (Profile *profile)
{
  g_clear_object (&profile->session);
  g_free (profile);
}
static void
finalize (GObject *object)
{
  GcalConferenceWebSessions *self = GCAL_CONFERENCE_WEB_SESSIONS (object);
  g_hash_table_unref (self->profiles);
  g_free (self->root);
  G_OBJECT_CLASS (gcal_conference_web_sessions_parent_class)->finalize (object);
}
static void
gcal_conference_web_sessions_class_init (GcalConferenceWebSessionsClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = finalize;
}
static void
gcal_conference_web_sessions_init (GcalConferenceWebSessions *self)
{
  self->profiles = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) profile_free);
}
static int
private_directory (int parent, const char *name, GError **error)
{
  int fd;
  struct stat st;
  if (mkdirat (parent, name, 0700) != 0 && errno != EEXIST)
    goto invalid;
  fd = openat (parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    goto invalid;
  if (fstat (fd, &st) == 0 && st.st_uid == getuid () && (st.st_mode & 0777) == 0700)
    return fd;
  close (fd);
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                       "Conference browser storage must be a private directory owned by this user");
  return -1;
}
GcalConferenceWebSessions *
gcal_conference_web_sessions_new (GFile *root, GError **error)
{
  g_autofree char *path = g_file_get_path (root);
  g_autofree char *canonical = path ? g_canonicalize_filename (path, NULL) : NULL;
  int fd;
  if (!canonical)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Conference sessions require local storage");
      return NULL;
    }
  /* Parent directories belong to the app's XDG directory, not the browser. */
  g_autofree char *parent = g_path_get_dirname (canonical);
  if (g_mkdir_with_parents (parent, 0700) != 0)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Conference session storage is unavailable");
      return NULL;
    }
  fd = private_directory (AT_FDCWD, canonical, error);
  if (fd < 0)
    return NULL;
  /* Lexical canonicalization does not resolve symlinks in parent directories.
   * Such aliases must use the same browser session and exclusive lease. */
  g_autofree char *physical = realpath (canonical, NULL);
  close (fd);
  if (!physical)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Conference session storage cannot be resolved");
      return NULL;
    }
  /* Refuse a profile root whose physical parent others can write to: they
   * could otherwise replace it between the checks and WebKit's use. */
  g_autofree char *physical_parent = g_path_get_dirname (physical);
  if (!gcal_conference_check_private_parent (physical_parent, error))
    return NULL;
  g_free (canonical);
  canonical = g_steal_pointer (&physical);
  if (!roots)
    roots = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) weak_free);
  GWeakRef *ref = g_hash_table_lookup (roots, canonical);
  GcalConferenceWebSessions *self = ref ? g_weak_ref_get (ref) : NULL;
  if (self)
    return self;
  self = g_object_new (GCAL_TYPE_CONFERENCE_WEB_SESSIONS, NULL);
  self->root = g_steal_pointer (&canonical);
  ref = g_new0 (GWeakRef, 1);
  g_weak_ref_init (ref, self);
  g_hash_table_replace (roots, g_strdup (self->root), ref);
  return self;
}
WebKitNetworkSession *
gcal_conference_web_sessions_acquire (GcalConferenceWebSessions *self, const char *uuid, GError **error)
{
  g_autofree char *lower = uuid ? g_ascii_strdown (uuid, -1) : NULL;
  if (!uuid || !g_uuid_string_is_valid (uuid) || g_strcmp0 (uuid, lower))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE, "Invalid conference connection identifier");
      return NULL;
    }
  Profile *profile = g_hash_table_lookup (self->profiles, uuid);
  if (profile && profile->busy)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This conference identity is already in use");
      return NULL;
    }
  if (!profile)
    {
      int root_fd = private_directory (AT_FDCWD, self->root, error);
      if (root_fd < 0)
        return NULL;
      int profile_fd = private_directory (root_fd, uuid, error);
      close (root_fd);
      if (profile_fd < 0)
        return NULL;
      int data_fd = private_directory (profile_fd, "data", error);
      int cache_fd = data_fd >= 0 ? private_directory (profile_fd, "cache", error) : -1;
      close (profile_fd);
      if (data_fd >= 0)
        close (data_fd);
      if (cache_fd < 0)
        return NULL;
      close (cache_fd);
      g_autofree char *data = g_build_filename (self->root, uuid, "data", NULL);
      g_autofree char *cache = g_build_filename (self->root, uuid, "cache", NULL);
      g_autofree char *cookies = g_build_filename (data, "cookies.sqlite", NULL);
      profile = g_new0 (Profile, 1);
      profile->session = webkit_network_session_new (data, cache);
      /* WebKit must not save typed passwords. Cookies retain provider-defined
       * expiry; unlike the legacy code we never extend session lifetimes. */
      webkit_network_session_set_persistent_credential_storage_enabled (profile->session, FALSE);
      webkit_cookie_manager_set_persistent_storage (webkit_network_session_get_cookie_manager (profile->session), cookies, WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
      g_hash_table_insert (self->profiles, g_strdup (uuid), profile);
    }
  profile->busy = TRUE;
  return g_object_ref (profile->session);
}
void
gcal_conference_web_sessions_release (GcalConferenceWebSessions *self, const char *uuid)
{
  Profile *profile = g_hash_table_lookup (self->profiles, uuid);
  g_return_if_fail (profile && profile->busy);
  profile->busy = FALSE;
}
/* Removes @path and everything below it without following symlinks. */
static gboolean
remove_tree (const char *path)
{
  struct stat st;
  gboolean ok = TRUE;
  if (g_lstat (path, &st) != 0)
    return errno == ENOENT;
  if (S_ISDIR (st.st_mode))
    {
      g_autoptr (GDir) dir = g_dir_open (path, 0, NULL);
      const char *name;
      while (dir && (name = g_dir_read_name (dir)))
        {
          g_autofree char *child = g_build_filename (path, name, NULL);
          ok = remove_tree (child) && ok;
        }
    }
  return g_remove (path) == 0 && ok;
}
/* Forgets the identity's browser profile: the live session, its cookie
 * database and everything else under its directory. WebKit may recreate files
 * while the session lives, so the session is dropped first; if something else
 * still holds it, nothing is removed and @error says so. */
static gboolean
purge_profile (GcalConferenceWebSessions *self, const char *uuid, GError **error)
{
  g_autofree char *directory = g_build_filename (self->root, uuid, NULL);
  Profile *profile = g_hash_table_lookup (self->profiles, uuid);
  if (profile)
    {
      GWeakRef weak;
      g_weak_ref_init (&weak, profile->session);
      g_clear_object (&profile->session);
      g_autoptr (WebKitNetworkSession) alive = g_weak_ref_get (&weak);
      g_weak_ref_clear (&weak);
      if (alive)
        {
          /* Keep the identity registered with its still-live session. */
          profile->session = g_steal_pointer (&alive);
          g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "The conference browser profile is still in use");
          return FALSE;
        }
      g_hash_table_remove (self->profiles, uuid);
    }
  if (remove_tree (directory))
    return TRUE;
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "The conference browser profile could not be removed");
  return FALSE;
}
static gboolean
complete_purge (gpointer data)
{
  GTask *task = data;
  g_autoptr (GError) error = NULL;
  GcalConferenceWebSessions *self = g_task_get_source_object (task);
  g_autofree char *uuid = g_strdup (g_task_get_task_data (task));

  gcal_conference_web_sessions_release (self, uuid);
  if (purge_profile (self, uuid, &error))
    g_task_return_boolean (task, TRUE);
  else
    g_task_return_error (task, g_steal_pointer (&error));
  return G_SOURCE_REMOVE;
}
static void
on_cleared (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  GcalConferenceWebSessions *self = g_task_get_source_object (task);
  g_autofree char *uuid = g_strdup (g_task_get_task_data (task));
  gboolean cleared = webkit_website_data_manager_clear_finish (WEBKIT_WEBSITE_DATA_MANAGER (source), result, &error);

  if (!cleared)
    {
      gcal_conference_web_sessions_release (self, uuid);
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }

  /* Drop WebKitNetworkSession after WebKit's clear callback unwinds so
   * purging does not finalize the session while WebKit frames still reference
   * its WebsiteDataManager. */
  GMainContext *context = g_task_get_context (task);
  g_autoptr (GSource) idle = g_idle_source_new ();
  g_source_set_callback (idle, complete_purge, g_steal_pointer (&task), g_object_unref);
  g_source_attach (idle, context);
}
void
gcal_conference_web_sessions_clear_async (GcalConferenceWebSessions *self, const char *uuid, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (self, cancel, callback, data);
  g_autoptr (GError) error = NULL;
  g_task_set_source_tag (task, gcal_conference_web_sessions_clear_async);
  g_task_set_check_cancellable (task, FALSE);
  g_autoptr (WebKitNetworkSession) session = gcal_conference_web_sessions_acquire (self, uuid, &error);
  if (!session)
    {
      g_task_return_error (task, g_steal_pointer (&error));
      return;
    }
  g_task_set_task_data (task, g_strdup (uuid), g_free);
  webkit_website_data_manager_clear (webkit_network_session_get_website_data_manager (session), WEBKIT_WEBSITE_DATA_ALL, 0, cancel, on_cleared, g_object_ref (task));
}
gboolean
gcal_conference_web_sessions_clear_finish (GcalConferenceWebSessions *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
  g_return_val_if_fail (g_task_get_source_tag (G_TASK (result)) == gcal_conference_web_sessions_clear_async, FALSE);
  return g_task_propagate_boolean (G_TASK (result), error);
}
