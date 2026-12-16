/* test-attendee-details-page.c
 *
 * The details page creates six filters and six filter models; finalize must
 * release all twelve, or the base filter's `self` closure dangles.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>

#include "gcal-application.h"
#include "gcal-attendee-details-page.h"

GDBusProxy *__real_g_dbus_proxy_new_for_bus_sync (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GError **);
GDBusProxy *
__wrap_g_dbus_proxy_new_for_bus_sync (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                      const char *name, const char *path, const char *interface,
                                      GCancellable *cancel, GError **error)
{
  return __real_g_dbus_proxy_new_for_bus_sync (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                               info, name, path, interface, cancel, error);
}

void __real_g_dbus_proxy_new_for_bus (GBusType, GDBusProxyFlags, GDBusInterfaceInfo *, const char *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_g_dbus_proxy_new_for_bus (GBusType bus, GDBusProxyFlags flags, GDBusInterfaceInfo *info,
                                 const char *name, const char *path, const char *interface,
                                 GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  if (bus == G_BUS_TYPE_SYSTEM)
    bus = G_BUS_TYPE_SESSION;
  __real_g_dbus_proxy_new_for_bus (bus, flags | G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
                                   info, name, path, interface, cancel, callback, data);
}

/* Each captured object gets a weak-pointer slot; the slot goes NULL when the
 * page releases its last reference. */
static gboolean capture_models;
static GPtrArray *captured;

static void
capture (GObject *object)
{
  gpointer *slot = g_new0 (gpointer, 1);

  *slot = object;
  g_object_add_weak_pointer (object, slot);
  g_ptr_array_add (captured, slot);
}

GtkFilterListModel *__real_gtk_filter_list_model_new (GListModel *model, GtkFilter *filter);
GtkFilterListModel *
__wrap_gtk_filter_list_model_new (GListModel *model, GtkFilter *filter)
{
  GtkFilterListModel *filtered = __real_gtk_filter_list_model_new (model, filter);

  if (capture_models)
    capture (G_OBJECT (filtered));

  return filtered;
}

GtkCustomFilter *__real_gtk_custom_filter_new (GtkCustomFilterFunc match_func, gpointer user_data, GDestroyNotify destroy);
GtkCustomFilter *
__wrap_gtk_custom_filter_new (GtkCustomFilterFunc match_func, gpointer user_data, GDestroyNotify destroy)
{
  GtkCustomFilter *filter = __real_gtk_custom_filter_new (match_func, user_data, destroy);

  if (capture_models)
    capture (G_OBJECT (filter));

  return filter;
}

static void
details_page_releases_its_models (void)
{
  GcalAttendeeDetailsPage *page;

  captured = g_ptr_array_new_with_free_func (g_free);
  capture_models = TRUE;
  page = g_object_new (GCAL_TYPE_ATTENDEE_DETAILS_PAGE, NULL);
  capture_models = FALSE;

  g_assert_cmpuint (captured->len, ==, 12);

  g_object_ref_sink (page);
  g_object_unref (page);
  while (g_main_context_iteration (NULL, FALSE))
    ;

  for (guint i = 0; i < captured->len; i++)
    {
      gpointer *slot = g_ptr_array_index (captured, i);

      if (*slot)
        g_object_remove_weak_pointer (G_OBJECT (*slot), slot);
      g_assert_null (*slot);
    }

  g_ptr_array_unref (captured);
}

static void
collect_group_titles (GtkWidget *widget, GPtrArray *titles)
{
  if (ADW_IS_PREFERENCES_GROUP (widget))
    g_ptr_array_add (titles, g_strdup (adw_preferences_group_get_title (ADW_PREFERENCES_GROUP (widget))));

  for (GtkWidget *child = gtk_widget_get_first_child (widget);
       child != NULL;
       child = gtk_widget_get_next_sibling (child))
    collect_group_titles (child, titles);
}

/* The popover says "Maybe" and "No reply"; the participants page must use the
 * same terms rather than "Tentative" and "Not responded". */
static void
details_page_uses_popover_status_terms (void)
{
  g_autoptr (GPtrArray) titles = g_ptr_array_new_with_free_func (g_free);
  GtkWidget *page = g_object_ref_sink (g_object_new (GCAL_TYPE_ATTENDEE_DETAILS_PAGE, NULL));
  g_autofree gchar *joined = NULL;

  collect_group_titles (page, titles);
  g_ptr_array_add (titles, NULL);
  joined = g_strjoinv ("|", (gchar **) titles->pdata);

  g_assert_cmpstr (joined, ==, "Accepted|Maybe|Declined|Delegated|No reply");
  g_object_unref (page);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/attendee-details-page/releases-models", details_page_releases_its_models);

  g_test_add_func ("/attendee-details-page/status-terms", details_page_uses_popover_status_terms);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
