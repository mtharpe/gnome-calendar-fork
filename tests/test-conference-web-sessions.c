/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-web-sessions.h"
#include <glib/gstdio.h>
#include <sys/stat.h>

static const char *first = "887a2fba-60a5-4f88-91ce-c1a113f2732b";
static const char *second = "a9e385ba-118a-477a-a2ac-3af877c93bfb";
static void
completed (GObject *source, GAsyncResult *result, gpointer data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}
static GAsyncResult *
await_result (GAsyncResult **result)
{
  while (!*result)
    g_main_context_iteration (NULL, TRUE);
  return g_steal_pointer (result);
}
static void
remove_tree (GFile *file)
{
  g_autoptr (GFileEnumerator) children = g_file_enumerate_children (file, "standard::name,standard::type", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, NULL, NULL);
  GFileInfo *info;
  while (children && (info = g_file_enumerator_next_file (children, NULL, NULL)))
    {
      g_autoptr (GFile) child = g_file_get_child (file, g_file_info_get_name (info));
      if (g_file_info_get_file_type (info) == G_FILE_TYPE_DIRECTORY)
        remove_tree (child);
      else
        g_file_delete (child, NULL, NULL);
      g_object_unref (info);
    }
  g_file_delete (file, NULL, NULL);
}
static void
isolated_cookie_jars (void)
{
  g_autofree char *base = g_dir_make_tmp ("calendar-web-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (base, "profiles", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (path);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, &error);
  g_assert_no_error (error);
  g_autoptr (WebKitNetworkSession) a = gcal_conference_web_sessions_acquire (sessions, first, &error);
  g_autoptr (WebKitNetworkSession) b = gcal_conference_web_sessions_acquire (sessions, second, &error);
  g_assert_no_error (error);
  g_assert_true (a != b);
  g_assert_null (gcal_conference_web_sessions_acquire (sessions, first, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  WebKitCookieManager *cookies = webkit_network_session_get_cookie_manager (a);
  GAsyncResult *pending = NULL;
  g_autoptr (SoupCookie) cookie = soup_cookie_new ("identity", "first", "zoom.us", "/", 3600);
  webkit_cookie_manager_add_cookie (cookies, cookie, NULL, completed, &pending);
  g_autoptr (GAsyncResult) added = await_result (&pending);
  g_assert_true (webkit_cookie_manager_add_cookie_finish (cookies, added, &error));
  g_assert_no_error (error);
  webkit_cookie_manager_get_cookies (webkit_network_session_get_cookie_manager (b), "https://zoom.us/", NULL, completed, &pending);
  g_autoptr (GAsyncResult) queried = await_result (&pending);
  GList *other = webkit_cookie_manager_get_cookies_finish (webkit_network_session_get_cookie_manager (b), queried, &error);
  g_assert_no_error (error);
  g_assert_null (other);
  gcal_conference_web_sessions_release (sessions, first);
  g_autoptr (WebKitNetworkSession) again = gcal_conference_web_sessions_acquire (sessions, first, &error);
  g_assert_true (again == a);
  WebKitWebsiteDataManager *manager = webkit_network_session_get_website_data_manager (a);
  const char *directory = webkit_website_data_manager_get_base_data_directory (manager);
  struct stat st;
  g_assert_cmpint (g_stat (directory, &st), ==, 0);
  g_assert_cmpuint (st.st_mode & 0777, ==, 0700);
  g_assert_false (webkit_network_session_get_persistent_credential_storage_enabled (a));
  gcal_conference_web_sessions_release (sessions, first);
  gcal_conference_web_sessions_release (sessions, second);
  /* A session still held elsewhere could recreate files after a purge, so the
   * profile must survive until the live session is gone. */
  gcal_conference_web_sessions_clear_async (sessions, first, NULL, completed, &pending);
  g_autoptr (GAsyncResult) refused = await_result (&pending);
  g_assert_false (gcal_conference_web_sessions_clear_finish (sessions, refused, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  g_clear_error (&error);
  g_autofree char *kept = g_build_filename (path, first, NULL);
  g_assert_true (g_file_test (kept, G_FILE_TEST_IS_DIR));
  g_clear_object (&again);
  g_clear_object (&a);
  cookies = NULL;
  gcal_conference_web_sessions_clear_async (sessions, first, NULL, completed, &pending);
  g_autoptr (GAsyncResult) cleared = await_result (&pending);
  g_assert_true (gcal_conference_web_sessions_clear_finish (sessions, cleared, &error));
  g_assert_no_error (error);
  /* Removing the account also removes its cookie database and profile. */
  g_autofree char *profile_path = g_build_filename (path, first, NULL);
  g_autofree char *cookie_path = g_build_filename (profile_path, "data", "cookies.sqlite", NULL);
  g_assert_false (g_file_test (cookie_path, G_FILE_TEST_EXISTS));
  g_assert_false (g_file_test (profile_path, G_FILE_TEST_EXISTS));
  g_autofree char *other_path = g_build_filename (path, second, NULL);
  g_assert_true (g_file_test (other_path, G_FILE_TEST_IS_DIR));
  /* A fresh session for the same identity starts with no cookies. */
  g_autoptr (WebKitNetworkSession) fresh = gcal_conference_web_sessions_acquire (sessions, first, &error);
  g_assert_no_error (error);
  cookies = webkit_network_session_get_cookie_manager (fresh);
  webkit_cookie_manager_get_cookies (cookies, "https://zoom.us/", NULL, completed, &pending);
  g_autoptr (GAsyncResult) empty_result = await_result (&pending);
  GList *empty = webkit_cookie_manager_get_cookies_finish (cookies, empty_result, &error);
  g_assert_no_error (error);
  g_assert_null (empty);
  remove_tree (root);
  g_rmdir (base);
}
static void
reject_unsafe_profiles (void)
{
  g_autofree char *base = g_dir_make_tmp ("calendar-web-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (base, "profiles", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (path);
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalConferenceWebSessions) sessions = gcal_conference_web_sessions_new (root, &error);
  const char *bad[] = { "../escape", "", "zoom", "887A2FBA-60A5-4F88-91CE-C1A113F2732B" };
  for (guint i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      g_assert_null (gcal_conference_web_sessions_acquire (sessions, bad[i], &error));
      g_assert_nonnull (error);
      g_clear_error (&error);
    }
  g_autofree char *profile = g_build_filename (path, first, NULL);
  g_assert_cmpint (symlink ("/tmp", profile), ==, 0);
  g_assert_null (gcal_conference_web_sessions_acquire (sessions, first, &error));
  g_assert_nonnull (error);
  g_clear_error (&error);
  g_assert_cmpint (g_unlink (profile), ==, 0);
  g_assert_cmpint (g_mkdir (profile, 0755), ==, 0);
  /* The isolated test runner deliberately sets umask 077. */
  g_assert_cmpint (g_chmod (profile, 0755), ==, 0);
  g_assert_null (gcal_conference_web_sessions_acquire (sessions, first, &error));
  g_assert_nonnull (error);
  g_clear_error (&error);
  remove_tree (root);
  g_rmdir (base);
}
static void
rejects_shared_parent (void)
{
  g_autofree char *parent = g_dir_make_tmp ("calendar-web-shared-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (parent, "profiles", NULL);
  g_autoptr (GFile) root = g_file_new_for_path (path);
  g_autoptr (GFile) directory = g_file_new_for_path (parent);
  g_autoptr (GcalConferenceWebSessions) sessions = NULL;
  g_autoptr (GError) error = NULL;

  g_assert_cmpint (g_chmod (parent, 0777), ==, 0);
  sessions = gcal_conference_web_sessions_new (root, &error);
  g_assert_null (sessions);
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE);
  g_chmod (parent, 0700);
  remove_tree (directory);
}
static void
ancestor_alias_shares_lease (void)
{
  g_autofree char *parent = g_dir_make_tmp ("calendar-web-alias-XXXXXX", NULL);
  g_autofree char *path = g_build_filename (parent, "profiles", NULL);
  g_autofree char *alias = g_build_filename (parent, "alias", NULL);
  g_autofree char *aliased_path = g_build_filename (alias, "profiles", NULL);
  g_assert_cmpint (symlink (parent, alias), ==, 0);
  g_autoptr (GFile) root = g_file_new_for_path (path);
  g_autoptr (GFile) aliased_root = g_file_new_for_path (aliased_path);
  g_autoptr (GcalConferenceWebSessions) one = gcal_conference_web_sessions_new (root, NULL);
  g_autoptr (GcalConferenceWebSessions) two = gcal_conference_web_sessions_new (aliased_root, NULL);
  g_autoptr (GError) error = NULL;
  g_autoptr (WebKitNetworkSession) session = gcal_conference_web_sessions_acquire (one, first, &error);
  g_assert_no_error (error);
  g_assert_null (gcal_conference_web_sessions_acquire (two, first, &error));
  g_assert_error (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT);
  gcal_conference_web_sessions_release (one, first);
  g_assert_cmpint (g_unlink (alias), ==, 0);
  g_autoptr (GFile) directory = g_file_new_for_path (parent);
  remove_tree (directory);
}

int
main (int argc, char **argv)
{
  gtk_init ();
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/web-sessions/isolation-and-clear", isolated_cookie_jars);
  g_test_add_func ("/web-sessions/unsafe-paths", reject_unsafe_profiles);
  g_test_add_func ("/web-sessions/ancestor-alias-lease", ancestor_alias_shares_lease);
  g_test_add_func ("/conference-web-sessions/rejects-shared-parent", rejects_shared_parent);
  return g_test_run ();
}
