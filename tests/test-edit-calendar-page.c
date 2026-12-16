/* test-edit-calendar-page.c
 *
 * Exporting a calendar must release its GtkFileDialog; the async operation
 * keeps its own reference.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <adwaita.h>
#include <libecal/libecal.h>

#include "gcal-application.h"
#include "gcal-calendar-management-page.h"
#include "gcal-context.h"
#include "gcal-edit-calendar-page.h"
#include "gcal-manager.h"
#include "gcal-stub-calendar.h"
#include "gcal-utils.h"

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

/* The page asks the (unstarted) application for a manager and a parent
 * source; the export path only needs both to exist. */
static GcalManager *test_manager;

GcalManager *__real_gcal_context_get_manager (GcalContext *context);
GcalManager *
__wrap_gcal_context_get_manager (GcalContext *context)
{
  if (!test_manager)
    test_manager = gcal_manager_new ();

  return test_manager;
}

static gboolean return_null_parent_source;

ESource *__real_gcal_manager_get_source (GcalManager *manager, const char *uid);
ESource *
__wrap_gcal_manager_get_source (GcalManager *manager, const char *uid)
{
  if (return_null_parent_source)
    return NULL;

  return e_source_new_with_uid ("account", NULL, NULL);
}

/* The stub calendar has no client; ignore the page's presentation writes. */
void
__wrap_gcal_calendar_set_name (GcalCalendar *calendar, const gchar *name)
{
}

void
__wrap_gcal_calendar_set_visible (GcalCalendar *calendar, gboolean visible)
{
}

void
__wrap_gcal_calendar_set_color (GcalCalendar *calendar, const GdkRGBA *color)
{
}

static gboolean capture_dialog;
static gboolean dialog_created;
static GtkFileDialog *captured_dialog;
static GCancellable *captured_cancellable;

GtkFileDialog *__real_gtk_file_dialog_new (void);
GtkFileDialog *
__wrap_gtk_file_dialog_new (void)
{
  GtkFileDialog *dialog = __real_gtk_file_dialog_new ();

  if (capture_dialog)
    {
      dialog_created = TRUE;
      captured_dialog = dialog;
      g_object_add_weak_pointer (G_OBJECT (dialog), (gpointer *) &captured_dialog);
    }

  return dialog;
}

void __real_gtk_file_dialog_save (GtkFileDialog *, GtkWindow *, GCancellable *, GAsyncReadyCallback, gpointer);
void
__wrap_gtk_file_dialog_save (GtkFileDialog      *dialog,
                             GtkWindow          *parent,
                             GCancellable       *cancellable,
                             GAsyncReadyCallback callback,
                             gpointer            user_data)
{
  g_set_object (&captured_cancellable, cancellable);
}

static gboolean
muted_contains (GSettings   *settings,
                const gchar *uid)
{
  g_auto (GStrv) muted = g_settings_get_strv (settings, "muted-notification-sources");

  return muted && g_strv_contains ((const gchar * const *) muted, uid);
}

static void
notifications_row_toggles_setting (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  GtkWidget *page = g_object_new (GCAL_TYPE_EDIT_CALENDAR_PAGE, NULL);
  GSettings *settings = gcal_context_get_settings (
      gcal_application_get_context (GCAL_DEFAULT_APPLICATION));
  GtkWidget *row;

  g_assert_nonnull (settings);
  g_object_ref_sink (page);
  g_settings_set_strv (settings, "muted-notification-sources", NULL);
  gcal_calendar_management_page_activate (GCAL_CALENDAR_MANAGEMENT_PAGE (page), calendar);

  row = GTK_WIDGET (gtk_widget_get_template_child (page, GCAL_TYPE_EDIT_CALENDAR_PAGE,
                                                   "calendar_notifications_row"));
  g_assert_nonnull (row);
  g_assert_true (adw_switch_row_get_active (ADW_SWITCH_ROW (row)));

  /* Initializing the row from the setting must not write it. */
  g_assert_false (muted_contains (settings, "stub"));

  adw_switch_row_set_active (ADW_SWITCH_ROW (row), FALSE);
  g_assert_true (muted_contains (settings, "stub"));

  adw_switch_row_set_active (ADW_SWITCH_ROW (row), TRUE);
  g_assert_false (muted_contains (settings, "stub"));

  g_settings_set_strv (settings, "muted-notification-sources", NULL);
  g_object_unref (page);
  g_clear_object (&test_manager);
}

static void
notifications_row_preserves_other_muted_sources (void)
{
  const gchar *initial_uids[] = { "other", "stub", NULL };
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  GtkWidget *page = g_object_new (GCAL_TYPE_EDIT_CALENDAR_PAGE, NULL);
  GSettings *settings = gcal_context_get_settings (
      gcal_application_get_context (GCAL_DEFAULT_APPLICATION));
  g_auto (GStrv) muted = NULL;
  GtkWidget *row;

  g_assert_nonnull (settings);
  g_object_ref_sink (page);
  g_settings_set_strv (settings, "muted-notification-sources", initial_uids);
  gcal_calendar_management_page_activate (GCAL_CALENDAR_MANAGEMENT_PAGE (page), calendar);

  row = GTK_WIDGET (gtk_widget_get_template_child (page, GCAL_TYPE_EDIT_CALENDAR_PAGE,
                                                   "calendar_notifications_row"));
  g_assert_nonnull (row);
  g_assert_false (adw_switch_row_get_active (ADW_SWITCH_ROW (row)));

  /* Initializing from a muted list must not rewrite or reorder the setting. */
  muted = g_settings_get_strv (settings, "muted-notification-sources");
  g_assert_cmpuint (g_strv_length (muted), ==, 2);
  g_assert_cmpstr (muted[0], ==, "other");
  g_assert_cmpstr (muted[1], ==, "stub");
  g_clear_pointer (&muted, g_strfreev);

  /* Turning notifications on removes this calendar and keeps the other entry. */
  adw_switch_row_set_active (ADW_SWITCH_ROW (row), TRUE);
  muted = g_settings_get_strv (settings, "muted-notification-sources");
  g_assert_cmpuint (g_strv_length (muted), ==, 1);
  g_assert_cmpstr (muted[0], ==, "other");

  g_settings_set_strv (settings, "muted-notification-sources", NULL);
  g_object_unref (page);
  g_clear_object (&test_manager);
}

static void
export_releases_the_file_dialog (void)
{
  g_autoptr (GcalCalendar) calendar = gcal_stub_calendar_new (NULL, NULL);
  GtkWidget *page = g_object_new (GCAL_TYPE_EDIT_CALENDAR_PAGE, NULL);
  GtkWidget *remove_row;
  GtkWidget *export_row;

  g_object_ref_sink (page);
  gcal_calendar_management_page_activate (GCAL_CALENDAR_MANAGEMENT_PAGE (page), calendar);

  remove_row = GTK_WIDGET (gtk_widget_get_template_child (page, GCAL_TYPE_EDIT_CALENDAR_PAGE, "remove_button_row"));
  g_assert_nonnull (remove_row);
  export_row = gtk_widget_get_prev_sibling (remove_row);
  g_assert_nonnull (export_row);

  dialog_created = FALSE;
  capture_dialog = TRUE;
  g_signal_emit_by_name (export_row, "activated");
  capture_dialog = FALSE;

  g_assert_true (dialog_created);
  g_assert_null (captured_dialog);

  g_object_unref (page);
  g_clear_object (&captured_cancellable);
  g_clear_object (&test_manager);
}

static void
local_calendar_without_file_and_null_parent_does_not_crash (void)
{
  g_autoptr (ESource) source = e_source_new_with_uid ("local-no-file", NULL, NULL);
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;
  GtkWidget *page = g_object_ref_sink (g_object_new (GCAL_TYPE_EDIT_CALENDAR_PAGE, NULL));
  AdwActionRow *url_row;

  e_source_set_parent (source, "missing-parent");
  e_source_get_extension (source, E_SOURCE_EXTENSION_LOCAL_BACKEND);

  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error, "source", source, NULL);
  g_assert_no_error (error);
  g_assert_nonnull (calendar);

  return_null_parent_source = TRUE;
  gcal_calendar_management_page_activate (GCAL_CALENDAR_MANAGEMENT_PAGE (page), calendar);
  return_null_parent_source = FALSE;

  url_row = ADW_ACTION_ROW (gtk_widget_get_template_child (page, GCAL_TYPE_EDIT_CALENDAR_PAGE, "calendar_url_row"));
  g_assert_nonnull (url_row);
  g_assert_cmpstr (adw_action_row_get_subtitle (url_row), ==, "On This Computer");

  g_object_unref (page);
  g_clear_object (&test_manager);
}

static void
remote_url_escapes_markup_and_dispose_cancels_export (void)
{
  g_autoptr (ESource) source = e_source_new_with_uid ("remote-cal", NULL, NULL);
  g_autoptr (GcalCalendar) calendar = NULL;
  g_autoptr (GError) error = NULL;
  ESourceAuthentication *auth;
  ESourceWebdav *webdav;
  GtkWidget *page = g_object_ref_sink (g_object_new (GCAL_TYPE_EDIT_CALENDAR_PAGE, NULL));
  AdwActionRow *url_row;
  GtkWidget *remove_row;
  GtkWidget *export_row;

  auth = e_source_get_extension (source, E_SOURCE_EXTENSION_AUTHENTICATION);
  e_source_authentication_set_host (auth, "cal.example.org");
  webdav = e_source_get_extension (source, E_SOURCE_EXTENSION_WEBDAV_BACKEND);
  e_source_webdav_set_resource_path (webdav, "/cal/a&b");

  calendar = g_initable_new (GCAL_TYPE_STUB_CALENDAR, NULL, &error, "source", source, NULL);
  g_assert_no_error (error);

  gcal_calendar_management_page_activate (GCAL_CALENDAR_MANAGEMENT_PAGE (page), calendar);

  url_row = ADW_ACTION_ROW (gtk_widget_get_template_child (page, GCAL_TYPE_EDIT_CALENDAR_PAGE, "calendar_url_row"));
  g_assert_nonnull (url_row);
  g_assert_nonnull (strstr (adw_action_row_get_subtitle (url_row), "&amp;"));

  remove_row = GTK_WIDGET (gtk_widget_get_template_child (page, GCAL_TYPE_EDIT_CALENDAR_PAGE, "remove_button_row"));
  export_row = gtk_widget_get_prev_sibling (remove_row);
  g_clear_object (&captured_cancellable);
  g_signal_emit_by_name (export_row, "activated");
  g_assert_nonnull (captured_cancellable);
  g_assert_false (g_cancellable_is_cancelled (captured_cancellable));

  g_object_unref (page);
  g_assert_true (g_cancellable_is_cancelled (captured_cancellable));

  g_clear_object (&captured_cancellable);
  g_clear_object (&test_manager);
}

int
main (int argc, char **argv)
{
  int status;

  gtk_test_init (&argc, &argv, NULL);
  adw_init ();

  g_autoptr (GcalApplication) application = gcal_application_new ();
  g_application_set_default (G_APPLICATION (application));

  g_test_add_func ("/edit-calendar-page/export-releases-dialog", export_releases_the_file_dialog);
  g_test_add_func ("/edit-calendar-page/notifications-row-toggles-setting", notifications_row_toggles_setting);
  g_test_add_func ("/edit-calendar-page/notifications-row-preserves-others", notifications_row_preserves_other_muted_sources);
  g_test_add_func ("/edit-calendar-page/local-without-file-and-null-parent", local_calendar_without_file_and_null_parent_does_not_crash);
  g_test_add_func ("/edit-calendar-page/remote-url-escapes-markup-and-dispose-cancels-export", remote_url_escapes_markup_and_dispose_cancels_export);

  status = g_test_run ();
  g_application_set_default (NULL);
  return status;
}
