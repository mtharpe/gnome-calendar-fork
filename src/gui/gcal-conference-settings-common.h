/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
#include <adwaita.h>
G_BEGIN_DECLS
/* Helpers shared by the Video Conferencing dialog's main, account and meetings pages. */

/* Provider ids in display order; NULL past the end. */
const char *gcal_conference_ui_provider_id (guint index);
/* "Zoom", "Google Meet", "Microsoft Teams", or the id itself when unknown. */
const char *gcal_conference_ui_provider_name (const char *id);
/* Rows a page rebuilds are tracked in rows so they can be removed again. */
void gcal_conference_ui_clear_rows (AdwPreferencesGroup *group, GPtrArray *rows);
void gcal_conference_ui_add_row (AdwPreferencesGroup *group, GPtrArray *rows, GtkWidget *row);
gboolean gcal_conference_ui_is_assigned_to (GcalConferenceManager *manager, const char *account, const char *uuid);
/* Successes: a toast on the enclosing preferences dialog. */
void gcal_conference_ui_notify (GtkWidget *widget, const char *text);
/* Failures and anything with safety wording: an alert that stays until dismissed. */
void gcal_conference_ui_alert (GtkWidget *widget, const char *title, const char *detail);
/* Where to finish signing in, for the "Waiting for Sign-In" row. on_account_page: the
 * attempt also ends when the user leaves that page. */
const char *gcal_conference_ui_sign_in_hint (GcalConferenceProvider *service, gboolean on_account_page);
/* Warning lines are widgets screen readers skip: they become the row's accessible
 * description, which NULL clears. */
void gcal_conference_ui_set_warning_description (GtkWidget *row, const char *nullable_text);
/* Returns the dialog's navigation to its main page, however deep it is. */
void gcal_conference_ui_pop_to_root (GtkWidget *page);
G_END_DECLS
