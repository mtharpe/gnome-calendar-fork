/* gcal-invitation-inbox.h
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#pragma once

#include "gcal-manager.h"
#include "gcal-timeline.h"

#include <gio/gio.h>

G_BEGIN_DECLS

#define GCAL_TYPE_INVITATION_INBOX (gcal_invitation_inbox_get_type ())
G_DECLARE_FINAL_TYPE (GcalInvitationInbox, gcal_invitation_inbox, GCAL, INVITATION_INBOX, GObject)

GcalInvitationInbox *gcal_invitation_inbox_new               (GcalManager         *manager);

GcalInvitationInbox *gcal_invitation_inbox_new_for_model     (GListModel          *source_model,
                                                              GcalTimeline        *pending_source,
                                                              GDateTime           *now);

guint                gcal_invitation_inbox_get_pending_count (GcalInvitationInbox *self);

G_END_DECLS
