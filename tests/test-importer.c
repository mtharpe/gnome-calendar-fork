/* test-importer.c
 *
 * i_cal_parser_parse_string() returns a full reference. Handing the parsed
 * component to the task must transfer that reference, not add another one.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <libecal/libecal.h>

#include "gcal-importer.h"

/* The parse reference is leaked before the fix; the weak pointer tells. */
static ICalComponent *parsed;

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

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/importer/transfers-parse-reference", import_transfers_the_parse_reference);

  return g_test_run ();
}
