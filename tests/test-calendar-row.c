/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <glib.h>
#include <gtk/gtk.h>
#include <adwaita.h>

#include "gcal-calendar-row.h"
#include "gcal-stub-calendar.h"

static GtkWidget *
find_label (GtkWidget *widget,
            const char *text)
{
  if (GTK_IS_LABEL (widget) &&
      !g_strcmp0 (gtk_label_get_text (GTK_LABEL (widget)), text))
    return widget;

  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    {
      GtkWidget *found = find_label (child, text);
      if (found)
        return found;
    }

  return NULL;
}

/* A calendar row shows the calendar's name, and an optional second line for
 * the account: Google names every primary calendar "Calendar". */
static void
account_subtitle (void)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, &error);
  g_autoptr (GtkWidget) row = NULL;
  g_autofree char *subtitle = NULL;
  GtkWidget *subtitle_label;
  const char *calendar_name;

  g_assert_no_error (error);
  g_assert_nonnull (calendar);

  row = g_object_ref_sink (gcal_calendar_row_new (calendar));

  calendar_name = gcal_calendar_get_name (calendar);
  g_assert_nonnull (calendar_name);
  g_assert_nonnull (find_label (row, calendar_name));

  g_object_get (row, "subtitle", &subtitle, NULL);
  g_assert_null (subtitle);

  g_object_set (row, "subtitle", "Personal", NULL);
  g_object_get (row, "subtitle", &subtitle, NULL);
  g_assert_cmpstr (subtitle, ==, "Personal");

  subtitle_label = find_label (row, "Personal");
  g_assert_nonnull (subtitle_label);
  g_assert_true (gtk_widget_get_visible (subtitle_label));

  g_object_set (row, "subtitle", NULL, NULL);
  g_assert_false (gtk_widget_get_visible (subtitle_label));
}

int
main (int argc, char **argv)
{
  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_test_add_func ("/calendar-row/account-subtitle", account_subtitle);

  return g_test_run ();
}
