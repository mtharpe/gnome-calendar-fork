/* test-calendar-read-only.c
 *
 * gcal_calendar_is_read_only() must fail closed when the calendar has no
 * ECalClient: a source that is not writable is read-only. The test stub
 * overrides the vfunc so its existing "test-read-only" flag keeps working.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <libedataserver/libedataserver.h>

#include "gcal-calendar.h"
#include "gcal-stub-calendar.h"

#define TEST_TYPE_CALENDAR (test_calendar_get_type ())
G_DECLARE_FINAL_TYPE (TestCalendar, test_calendar, TEST, CALENDAR, GcalCalendar)

struct _TestCalendar
{
  GcalCalendar parent_instance;
};

G_DEFINE_TYPE (TestCalendar, test_calendar, GCAL_TYPE_CALENDAR)

static void
test_calendar_class_init (TestCalendarClass *klass)
{
}

static void
test_calendar_init (TestCalendar *self)
{
}

static void
clientless_base_fails_closed (void)
{
  g_autoptr (ESource) source = e_source_new_with_uid ("test", NULL, NULL);
  g_autoptr (TestCalendar) calendar = NULL;

  g_assert_nonnull (source);
  g_assert_false (e_source_get_writable (source));

  calendar = g_object_new (TEST_TYPE_CALENDAR, "source", source, NULL);

  g_assert_null (gcal_calendar_get_client (GCAL_CALENDAR (calendar)));
  g_assert_true (gcal_calendar_is_read_only (GCAL_CALENDAR (calendar)));
}

static void
stub_default_writable (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);

  g_assert_nonnull (calendar);
  g_assert_false (gcal_calendar_is_read_only (calendar));
}

static void
stub_honours_test_flag (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  gboolean read_only = FALSE;

  g_assert_nonnull (calendar);

  g_object_set_data (G_OBJECT (calendar), "test-read-only", GINT_TO_POINTER (TRUE));

  g_assert_true (gcal_calendar_is_read_only (calendar));

  g_object_get (calendar, "read-only", &read_only, NULL);
  g_assert_true (read_only);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/calendar/read-only/clientless-base-fails-closed", clientless_base_fails_closed);
  g_test_add_func ("/calendar/read-only/stub-default-writable", stub_default_writable);
  g_test_add_func ("/calendar/read-only/stub-honours-test-flag", stub_honours_test_flag);

  return g_test_run ();
}
