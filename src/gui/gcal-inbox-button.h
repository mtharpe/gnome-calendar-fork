/* gcal-inbox-button.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include "gcal-invitation-inbox.h"

#include <adwaita.h>

G_BEGIN_DECLS

#define GCAL_TYPE_INBOX_BUTTON (gcal_inbox_button_get_type ())
G_DECLARE_FINAL_TYPE (GcalInboxButton, gcal_inbox_button, GCAL, INBOX_BUTTON, AdwBin)

GtkWidget           *gcal_inbox_button_new       (void);

GcalInvitationInbox *gcal_inbox_button_get_inbox (GcalInboxButton     *self);

void                 gcal_inbox_button_set_inbox (GcalInboxButton     *self,
                                                  GcalInvitationInbox *inbox);

G_END_DECLS
