/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
G_BEGIN_DECLS
#define GCAL_TYPE_EVENT_REMOVAL (gcal_event_removal_get_type ())
G_DECLARE_FINAL_TYPE (GcalEventRemoval, gcal_event_removal, GCAL, EVENT_REMOVAL, GObject)
GcalEventRemoval *gcal_event_removal_new (GcalManager *, GcalConferenceManager *nullable_conference_manager, GcalEvent *, GcalRecurrenceModType);
gboolean gcal_event_removal_undo (GcalEventRemoval *);
gboolean gcal_event_removal_commit (GcalEventRemoval *);
GcalEvent *gcal_event_removal_get_event (GcalEventRemoval *);
GcalRecurrenceModType gcal_event_removal_get_mod (GcalEventRemoval *);
/* Valid after finished: the calendar deletion is confirmed, but conference
 * cleanup is still journaled for recovery. Never restore the calendar item. */
gboolean gcal_event_removal_get_cleanup_pending (GcalEventRemoval *);
void gcal_event_removal_quit_application (GApplication *);
/* finished(success, GError *nullable): success confirms calendar deletion.
 * Check cleanup_pending separately before claiming the meeting is deleted. */
G_END_DECLS
