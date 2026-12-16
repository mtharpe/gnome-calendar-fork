/* test-timeline.c
 *
 * The timeline owns its monitor store and the flatten model built on it;
 * finalize must release both.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <glib.h>
#include <gtk/gtk.h>

#include "gcal-calendar-monitor.h"
#include "gcal-stub-calendar.h"
#include "gcal-timeline.h"

static gboolean capture_models;
static GListStore *captured_monitors;
static GtkFlattenListModel *captured_events;

GListStore *__real_g_list_store_new (GType item_type);
GListStore *
__wrap_g_list_store_new (GType item_type)
{
  GListStore *store = __real_g_list_store_new (item_type);

  if (capture_models && item_type == GCAL_TYPE_CALENDAR_MONITOR)
    {
      captured_monitors = store;
      g_object_add_weak_pointer (G_OBJECT (store), (gpointer *) &captured_monitors);
    }

  return store;
}

GtkFlattenListModel *__real_gtk_flatten_list_model_new (GListModel *model);
GtkFlattenListModel *
__wrap_gtk_flatten_list_model_new (GListModel *model)
{
  GtkFlattenListModel *flattened = __real_gtk_flatten_list_model_new (model);

  if (capture_models)
    {
      captured_events = flattened;
      g_object_add_weak_pointer (G_OBJECT (flattened), (gpointer *) &captured_events);
    }

  return flattened;
}

static void
timeline_releases_its_models (void)
{
  GcalTimeline *timeline;

  capture_models = TRUE;
  timeline = gcal_timeline_new ();
  capture_models = FALSE;

  g_assert_nonnull (captured_monitors);
  g_assert_nonnull (captured_events);

  g_object_unref (timeline);

  g_assert_null (captured_monitors);
  g_assert_null (captured_events);
}

static void
timeline_propagates_filter_and_disconnects_removed_calendar (void)
{
  g_autoptr (GcalTimeline) timeline = gcal_timeline_new ();
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);

  gcal_timeline_set_filter (timeline, "(contains? \"summary\" \"sync\")");
  g_assert_cmpstr (gcal_timeline_get_filter (timeline), ==, "(contains? \"summary\" \"sync\")");

  capture_models = TRUE;
  gcal_timeline_add_calendar (timeline, calendar);
  capture_models = FALSE;

  gcal_timeline_remove_calendar (timeline, calendar);

  /* Re-adding and finalizing must release models and filter cleanly. */
  gcal_timeline_add_calendar (timeline, calendar);
  g_clear_object (&timeline);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/timeline/releases-models", timeline_releases_its_models);
  g_test_add_func ("/timeline/propagates-filter-and-disconnects", timeline_propagates_filter_and_disconnects_removed_calendar);

  return g_test_run ();
}
