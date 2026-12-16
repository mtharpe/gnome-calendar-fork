/* test-stack-label.c
 *
 * GcalStackLabel measures its inner Gtk.Label for width at the height it is
 * allocated. A row that is being revealed is allocated a height of 0 before
 * it gets its real one, and measuring the label for width at that height made
 * GTK warn ("Trying to measure GtkLabel ... for width of 0"), which fails the
 * editor tests. The label must be measured at least at its own minimum
 * height.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>

#include "gcal-stack-label.h"

static GcalStackLabel *
new_stack_label (void)
{
  const char * const names[] = { "Repeat", "Weekly", NULL };
  GtkStringList *labels = gtk_string_list_new (names);
  GcalStackLabel *stack = g_object_new (GCAL_TYPE_STACK_LABEL, NULL);

  gcal_stack_label_compute_labels (stack, labels);
  gcal_stack_label_set_label (stack, "Repeat");

  g_object_unref (labels);

  return stack;
}

/* Allocating at a height of 0 measured the label for width at a height of 0. */
static void
allocate_at_zero_height (void)
{
  GtkWidget *window = gtk_window_new ();
  GcalStackLabel *stack = new_stack_label ();
  int width = 0;

  gtk_window_set_child (GTK_WINDOW (window), GTK_WIDGET (stack));

  gtk_widget_measure (GTK_WIDGET (stack), GTK_ORIENTATION_HORIZONTAL, -1,
                      NULL, &width, NULL, NULL);
  g_assert_cmpint (width, >, 0);

  gtk_widget_allocate (GTK_WIDGET (stack), width, 0, -1, NULL);
  g_assert_cmpint (gtk_widget_get_height (GTK_WIDGET (stack)), ==, 0);

  gtk_window_destroy (GTK_WINDOW (window));
}

int
main (int argc, char **argv)
{
  gtk_test_init (&argc, &argv, NULL);

  g_test_add_func ("/stack-label/allocate-at-zero-height", allocate_at_zero_height);

  return g_test_run ();
}
