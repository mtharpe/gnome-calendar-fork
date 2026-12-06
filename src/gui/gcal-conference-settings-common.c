/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-settings-common.h"
#include "config.h"
#include "gcal-conference-calendar-service.h"
#include <glib/gi18n.h>

static const char *provider_ids[] = { "zoom", "meet", "teams" };
static const char *provider_names[] = { "Zoom", "Google Meet", "Microsoft Teams" };

const char *
gcal_conference_ui_provider_id (guint index)
{
  return index < G_N_ELEMENTS (provider_ids) ? provider_ids[index] : NULL;
}
const char *
gcal_conference_ui_provider_name (const char *id)
{
  for (guint i = 0; i < G_N_ELEMENTS (provider_ids); i++)
    if (!g_strcmp0 (id, provider_ids[i]))
      return provider_names[i];
  return id;
}
void
gcal_conference_ui_clear_rows (AdwPreferencesGroup *group, GPtrArray *rows)
{
  for (guint i = 0; i < rows->len; i++)
    adw_preferences_group_remove (group, g_ptr_array_index (rows, i));
  g_ptr_array_set_size (rows, 0);
}
void
gcal_conference_ui_add_row (AdwPreferencesGroup *group, GPtrArray *rows, GtkWidget *row)
{
  g_ptr_array_add (rows, g_object_ref_sink (row));
  adw_preferences_group_add (group, row);
}
gboolean
gcal_conference_ui_is_assigned_to (GcalConferenceManager *manager, const char *account, const char *uuid)
{
  if (!account)
    return FALSE;
  g_autoptr (GListModel) assigned = gcal_conference_manager_list_for_account (manager, account);
  for (guint i = 0; i < g_list_model_get_n_items (assigned); i++)
    {
      g_autoptr (GcalConferenceConnection) connection = g_list_model_get_item (assigned, i);
      if (!g_strcmp0 (gcal_conference_connection_get_uuid (connection), uuid))
        return TRUE;
    }
  return FALSE;
}
void
gcal_conference_ui_notify (GtkWidget *widget, const char *text)
{
  /* gtk_widget_get_ancestor() includes the widget itself, so this also works for the dialog. */
  GtkWidget *dialog = gtk_widget_get_ancestor (widget, ADW_TYPE_PREFERENCES_DIALOG);
  if (dialog)
    adw_preferences_dialog_add_toast (ADW_PREFERENCES_DIALOG (dialog), adw_toast_new (text));
  else
    g_debug ("%s", text);
}
void
gcal_conference_ui_alert (GtkWidget *widget, const char *title, const char *detail)
{
  if (!gtk_widget_get_root (widget))
    {
      g_debug ("%s: %s", title, detail ? detail : "");
      return;
    }
  AdwDialog *dialog = adw_alert_dialog_new (title, detail);
  adw_alert_dialog_add_response (ADW_ALERT_DIALOG (dialog), "close", _ ("_Close"));
  adw_alert_dialog_set_default_response (ADW_ALERT_DIALOG (dialog), "close");
  adw_alert_dialog_set_close_response (ADW_ALERT_DIALOG (dialog), "close");
  adw_dialog_present (dialog, widget);
}
void
gcal_conference_ui_set_warning_description (GtkWidget *row, const char *text)
{
  if (text && *text)
    gtk_accessible_update_property (GTK_ACCESSIBLE (row), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, text, -1);
  else
    gtk_accessible_reset_property (GTK_ACCESSIBLE (row), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION);
}
void
gcal_conference_ui_pop_to_root (GtkWidget *page)
{
  GtkWidget *view = gtk_widget_get_ancestor (page, ADW_TYPE_NAVIGATION_VIEW);
  if (!view)
    return;
  g_autoptr (GListModel) stack = adw_navigation_view_get_navigation_stack (ADW_NAVIGATION_VIEW (view));
  g_autoptr (AdwNavigationPage) root = g_list_model_get_n_items (stack) ? g_list_model_get_item (stack, 0) : NULL;
  if (root && root != ADW_NAVIGATION_PAGE (page))
    adw_navigation_view_pop_to_page (ADW_NAVIGATION_VIEW (view), root);
}
const char *
gcal_conference_ui_sign_in_hint (GcalConferenceProvider *service, gboolean on_account_page)
{
  if (service && GCAL_IS_CONFERENCE_CALENDAR_SERVICE (service))
    return on_account_page ? _ ("Verifying the calendar account’s sign-in from Online Accounts. Leaving this page or closing Settings cancels this request.")
                           : _ ("Verifying the selected calendar’s sign-in. Connect Google or Microsoft in Online Accounts first.");
  if (service && gcal_conference_provider_has_local_auth (service))
    return on_account_page ? _ ("Complete sign-in in the Calendar sign-in window. Leaving this page or closing Settings cancels this request.")
                           : _ ("Complete sign-in in the Calendar sign-in window. Closing Settings cancels this request.");
  return on_account_page ? _ ("Complete sign-in in your browser. Leaving this page or closing Settings cancels this request.")
                         : _ ("Complete sign-in in your browser. Closing Settings cancels this request.");
}
