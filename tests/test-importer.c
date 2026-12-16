/* test-importer.c
 *
 * i_cal_parser_parse_string() returns a full reference. Handing the parsed
 * component to the task must transfer that reference, not add another one.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib/gstdio.h>
#include <libecal/libecal.h>

#include "gcal-importer.h"

/* The parse reference is leaked before the fix; the weak pointer tells. */
static ICalComponent *parsed;
static gboolean poison_ical_errno;

ICalComponent *__real_i_cal_parser_parse_string (const gchar *string);
ICalComponent *
__wrap_i_cal_parser_parse_string (const gchar *string)
{
  ICalComponent *component = __real_i_cal_parser_parse_string (string);

  if (component)
    {
      parsed = component;
      g_object_add_weak_pointer (G_OBJECT (component), (gpointer *) &parsed);
    }

  if (poison_ical_errno)
    i_cal_error_set_errno (I_CAL_PARSE_ERROR);

  return component;
}

static void
on_imported (GObject      *source,
             GAsyncResult *result,
             gpointer      data)
{
  *(GAsyncResult **) data = g_object_ref (result);
}

static GAsyncResult *
wait_result (GAsyncResult **pending)
{
  while (!*pending)
    g_main_context_iteration (NULL, TRUE);

  return g_steal_pointer (pending);
}

static void
import_transfers_the_parse_reference (void)
{
  g_autofree gchar *path = g_test_build_filename (G_TEST_DIST, "calendar.ics", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;
  ICalComponent *component;

  gcal_importer_import_file (file, NULL, on_imported, &pending);
  result = wait_result (&pending);

  component = gcal_importer_import_file_finish (result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (component);
  g_assert_nonnull (parsed);

  /* The caller's reference is the only one the import may have kept. */
  g_object_unref (component);
  g_assert_null (parsed);
}

static void
import_invalid_utf8_returns_error (void)
{
  static const char invalid_ics[] =
    "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nUID:bad-utf8@example\r\n"
    "SUMMARY:Bad \xff\xfe\x80 text\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
  g_autofree gchar *tmp_dir = g_dir_make_tmp ("gcal-importer-test-XXXXXX", NULL);
  g_autofree gchar *path = g_build_filename (tmp_dir, "invalid.ics", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;
  ICalComponent *component;

  g_assert_nonnull (tmp_dir);
  g_assert_true (g_file_set_contents (path, invalid_ics, sizeof (invalid_ics) - 1, &error));
  g_assert_no_error (error);

  gcal_importer_import_file (file, NULL, on_imported, &pending);
  result = wait_result (&pending);

  component = gcal_importer_import_file_finish (result, &error);
  g_assert_null (component);
  g_assert_nonnull (error);

  g_unlink (path);
  g_rmdir (tmp_dir);
}

static void
import_clears_stale_ical_errno (void)
{
  g_autofree gchar *path = g_test_build_filename (G_TEST_DIST, "calendar.ics", NULL);
  g_autoptr (GFile) file = g_file_new_for_path (path);
  g_autoptr (GAsyncResult) result = NULL;
  g_autoptr (GError) error = NULL;
  GAsyncResult *pending = NULL;
  ICalComponent *component = NULL;

  /* First import leaves a parse errno on the worker thread and must not leak component. */
  poison_ical_errno = TRUE;
  gcal_importer_import_file (file, NULL, on_imported, &pending);
  result = wait_result (&pending);
  component = gcal_importer_import_file_finish (result, &error);
  g_assert_null (component);
  g_assert_nonnull (error);
  g_assert_null (parsed);
  g_clear_error (&error);
  g_clear_object (&result);

  /* Subsequent import on the same worker thread must clear stale libical errno. */
  poison_ical_errno = FALSE;
  i_cal_error_set_errno (I_CAL_PARSE_ERROR);
  gcal_importer_import_file (file, NULL, on_imported, &pending);
  result = wait_result (&pending);
  component = gcal_importer_import_file_finish (result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (component);
  g_clear_object (&component);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/importer/transfers-parse-reference", import_transfers_the_parse_reference);
  g_test_add_func ("/importer/invalid-utf8-returns-error", import_invalid_utf8_returns_error);
  g_test_add_func ("/importer/clears-stale-ical-errno", import_clears_stale_ical_errno);

  return g_test_run ();
}
