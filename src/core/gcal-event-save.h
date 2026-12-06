/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-manager.h"
G_BEGIN_DECLS

/* Errors whose message is written for the user and can be shown as is. */
#define GCAL_EVENT_SAVE_ERROR (gcal_event_save_error_quark ())
typedef enum
{
  /* The edit could not be applied to the whole series. */
  GCAL_EVENT_SAVE_ERROR_SERIES,
  /* A conference was chosen but conferencing is unavailable. */
  GCAL_EVENT_SAVE_ERROR_NO_CONFERENCING,
  /* A change to a repeating event of a server calendar (one meeting, this
   * and future ones, or the whole series) was not sent: the calendar is
   * offline or not connected (#20, #22). Nothing was saved. */
  GCAL_EVENT_SAVE_ERROR_OFFLINE,
} GcalEventSaveError;
GQuark gcal_event_save_error_quark (void);

#define GCAL_TYPE_EVENT_SAVE (gcal_event_save_get_type ())
G_DECLARE_FINAL_TYPE (GcalEventSave, gcal_event_save, GCAL, EVENT_SAVE, GObject)

/* The one save path for the event editor and for drags in the views. It copies
 * @nullable_original and @edited, settles SEQUENCE once and picks the scope:
 * for a series with a room (gcal_conference_manager_splits_future), All Future
 * Events (MOD_THIS_AND_FUTURE) from the first meeting of the stored series,
 * decided by recurrence identity, saves the whole series in place (MOD_ALL,
 * same UID and room); from a later meeting, or for any series without a room,
 * it is passed on as MOD_THIS_AND_FUTURE. A stored series that changed since the event was opened
 * fails with GCAL_CONFERENCE_ERROR_CONFLICT before anything is written. Without
 * a conference manager the calendar write backend saves directly. */
void gcal_event_save_async (GcalManager *, GcalConferenceManager *nullable_conference_manager,
                            GcalEvent *nullable_original, GcalEvent *edited, GcalCalendar *target,
                            const GcalConferenceChoice *, GcalRecurrenceModType, GCancellable *,
                            GAsyncReadyCallback, gpointer);
/* Returns the journaled operation (conference manager path) or NULL for a plain
 * calendar write; *committed reports a confirmed calendar write. On error,
 * returns NULL with *committed FALSE. G_IO_ERROR_NOT_SUPPORTED from a plain
 * write means a recurring event cannot move between calendars. */
GcalConferenceOperation *gcal_event_save_finish (GAsyncResult *, gboolean *committed, GError **);
/* After a successful gcal_event_save_finish of a plain calendar write (no
 * journaled operation): whether its confirmed "this and future" split left
 * the new series in UTC, where its meetings move by an hour at the next
 * clock change, and nothing will retry putting it back (#47). The
 * conference path reports this on its operation (rezone_pending) instead. */
gboolean gcal_event_save_left_future_in_utc (GAsyncResult *);

/* Save a drag/drop move through the same planner as the editor, keeping any
 * existing conference. The views call this instead of writing the calendar
 * directly, so a moved series gets the same scope, SEQUENCE and conflict
 * checks. Finish with gcal_event_save_finish; a GCAL_EVENT_SAVE_ERROR
 * message then says what was not moved, and why (#23). */
void gcal_event_save_move_async (GcalManager *, GcalConferenceManager *nullable_conference_manager,
                                 GcalEvent *original, GcalEvent *edited, GcalRecurrenceModType,
                                 GAsyncReadyCallback, gpointer);
G_END_DECLS
