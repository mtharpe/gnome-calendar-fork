/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
#include <adwaita.h>
G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_ACCOUNT_PAGE (gcal_conference_account_page_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceAccountPage, gcal_conference_account_page, GCAL, CONFERENCE_ACCOUNT_PAGE, AdwNavigationPage)
#include "gcal-conference-meetings-page.h"
/* meetings: the status model the main page already keeps for this identity, so
 * opening the page does not check each meeting again; NULL makes its own. */
GtkWidget *gcal_conference_account_page_new (GcalConferenceManager *manager, GcalConferenceConnection *connection, GcalConferenceMeetings *meetings);
/* TRUE when the identity is disconnected or has a pending operation that failed with AUTH_REQUIRED. */
gboolean gcal_conference_account_needs_sign_in (GcalConferenceManager *manager, GcalConferenceConnection *connection);
G_END_DECLS
