/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-operation.h"
#include "gcal-conference-provider.h"
#include "gcal-conference-store.h"
#include "gcal-manager.h"
#include "gcal-conference-oauth.h"
G_BEGIN_DECLS
#define GCAL_TYPE_CONFERENCE_MANAGER (gcal_conference_manager_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceManager, gcal_conference_manager, GCAL, CONFERENCE_MANAGER, GObject)
/* Optional sources is a live source snapshot for tests; production resolves the
 * current EDS registry through calendar_manager on every authorization check. */
GcalConferenceManager *gcal_conference_manager_new (GcalConferenceStore *, GcalManager *, GListModel *nullable_sources, GError **);
void gcal_conference_manager_add_provider (GcalConferenceManager *, GcalConferenceProvider *);
GListModel *gcal_conference_manager_list_for_account (GcalConferenceManager *, const char *account_key);
GListModel *gcal_conference_manager_get_pending_operations (GcalConferenceManager *);
char *gcal_conference_manager_dup_account_key (GcalConferenceManager *, GcalCalendar *, GError **);
void gcal_conference_manager_save_async (GcalConferenceManager *, GcalEvent *nullable_original, GcalEvent *edited, GcalCalendar *target, const GcalConferenceChoice *, GcalRecurrenceModType, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceOperation *gcal_conference_manager_save_finish (GcalConferenceManager *, GAsyncResult *, GError **);
gboolean gcal_conference_manager_splits_future (GcalConferenceManager *, GcalEvent *original, const GcalConferenceChoice *, GError **);
void gcal_conference_manager_remove_async (GcalConferenceManager *, GcalEvent *, GcalRecurrenceModType, GCancellable *, GAsyncReadyCallback, gpointer);
/* Returns the committed calendar removal operation, including pending cleanup.
 * The caller owns the result; choose this or the boolean finish, never both. */
GcalConferenceOperation *gcal_conference_manager_remove_operation_finish (GcalConferenceManager *, GAsyncResult *, GError **);
gboolean gcal_conference_manager_remove_finish (GcalConferenceManager *, GAsyncResult *, GError **);
void gcal_conference_manager_recover_async (GcalConferenceManager *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_manager_recover_finish (GcalConferenceManager *, GAsyncResult *, GError **);
/* Explicit user confirmation: delete only this exact locally owned Zoom meeting or whole-series master.
 * Does not modify the calendar or infer ownership from its current contents. */
void gcal_conference_manager_cleanup_owned_async (GcalConferenceManager *, const GcalConferenceOwned *, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceOperation *gcal_conference_manager_cleanup_owned_finish (GcalConferenceManager *, GAsyncResult *, GError **);
/* Read-only: asks the owned meeting's original calendar for its event. Never deletes.
 * check_owned_finish returns the event, or NULL and exactly one of:
 *  - E_CAL_CLIENT_ERROR / E_CAL_CLIENT_ERROR_OBJECT_NOT_FOUND: a local calendar, whose client
 *    was online when asked and when it answered, returned no whole event (empty recurrence ID).
 *    The only "not found".
 *  - G_IO_ERROR / G_IO_ERROR_NOT_FOUND: not confirmed. A server calendar, online in the same
 *    way, returned no whole event. Not proof that the event is gone (see below), so never "not
 *    found" (#39).
 *  - G_IO_ERROR / G_IO_ERROR_CANCELLED: the check was cancelled.
 *  - GCAL_CONFERENCE_ERROR / GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME: unreachable. The calendar is
 *    not available here, was offline, failed, did not answer, or the lookup was for an instance.
 *    Never treat this as the event being absent.
 * EDS meta backends (CalDAV, Google; EDS 3.62 ecmb_get_object_sync) try the server on a
 * local-cache miss, ignore that error and still return OBJECT_NOT_FOUND, even online. So a
 * server calendar's miss is no proof (#33), only "not confirmed". Deletion stays behind
 * explicit confirmation in every case. */
void gcal_conference_manager_check_owned_async (GcalConferenceManager *, const GcalConferenceOwned *, GCancellable *, GAsyncReadyCallback, gpointer);
ICalComponent *gcal_conference_manager_check_owned_finish (GcalConferenceManager *, GAsyncResult *, GError **);
GcalConferenceStore *gcal_conference_manager_get_store (GcalConferenceManager *);
GcalConferenceProvider *gcal_conference_manager_get_provider (GcalConferenceManager *, const char *provider_id);
GcalConferenceResource *gcal_conference_manager_dup_owned (GcalConferenceManager *, GcalEvent *);
/* The room owned by the series @event belongs to, whichever of its meetings
 * @event is; for an event that is not a series, its own room. */
GcalConferenceResource *gcal_conference_manager_dup_series_owned (GcalConferenceManager *, GcalEvent *);
void gcal_conference_manager_set_oauth (GcalConferenceManager *, GcalConferenceOAuth *);
gboolean gcal_conference_manager_assign (GcalConferenceManager *, const char *, const char *, gboolean, GError **);
gboolean gcal_conference_manager_set_default (GcalConferenceManager *, const char *, const char *, GError **);
gboolean gcal_conference_manager_has_owned_meetings (GcalConferenceManager *, const char *);
void gcal_conference_manager_disconnect_async (GcalConferenceManager *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_manager_disconnect_finish (GcalConferenceManager *, GAsyncResult *, GError **);
/* Call before signing out to remove: fails CONFLICT while an unfinished operation (live or
 * journaled) names the identity, STORAGE when Calendar's records can't be read. */
gboolean gcal_conference_manager_check_remove_connection (GcalConferenceManager *, const char *uuid, GError **);
/* Call only after disconnect succeeded: deletes Calendar's record of the identity (see
 * gcal_conference_store_remove_connection). Never contacts the provider or Online Accounts.
 * Fails (CONFLICT) while an unfinished operation names the identity (see check_remove_connection). */
gboolean gcal_conference_manager_remove_connection (GcalConferenceManager *, const char *uuid, gboolean forget_meetings, GError **);
GListModel *gcal_conference_manager_get_calendars (GcalConferenceManager *);
gboolean gcal_conference_manager_can_connect (GcalConferenceManager *, const char *);
void gcal_conference_manager_connect_async (GcalConferenceManager *, const char *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void gcal_conference_manager_connect_for_account_async (GcalConferenceManager *, const char *provider, const char *account_key, const char *existing_uuid, GCancellable *, GAsyncReadyCallback, gpointer);
GcalConferenceConnection *gcal_conference_manager_connect_finish (GcalConferenceManager *, GAsyncResult *, GError **);
char *gcal_conference_manager_dup_account_name (GcalConferenceManager *, GcalCalendar *);
/* Backend name ("google", "microsoft365", ...) of the collection the calendar belongs to, or NULL. */
char *gcal_conference_manager_dup_collection_backend (GcalConferenceManager *, GcalCalendar *);
gboolean gcal_conference_manager_can_cancel_operation (GcalConferenceManager *, const char *uuid);
void gcal_conference_manager_retry_async (GcalConferenceManager *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
void gcal_conference_manager_cancel_operation_async (GcalConferenceManager *, const char *, GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_manager_retry_finish (GcalConferenceManager *, GAsyncResult *, GError **);
/* A split stopped by an edit made elsewhere that the split could not keep
 * waits for the user's choice (#11). Returns the choices it offers, as
 * GCAL_CONFERENCE_SPLIT_OFFERS bits, or 0 when it is not waiting:
 *  - FINISH rewrites every split record that differs back to the plan,
 *    overwriting the other change; not offered once records were added or
 *    removed elsewhere.
 *  - UNDO restores the series as it was before the split, overwriting any
 *    change to it, and removes the future series; offered only once that was
 *    written, and never for a room the provider's calendar holds (Meet,
 *    Teams). A new Zoom room stays recorded, for explicit cleanup only.
 * Leaving it pending is always possible and changes nothing. The operation's
 * split_choice_lapsed tells a split that waits again because the series
 * changed after the last choice. */
guint gcal_conference_manager_get_split_choices (GcalConferenceManager *, const char *uuid);
/* Journals @choice, then carries it out like Retry. LEAVE_PENDING journals
 * nothing. Fails CONFLICT when the split is not waiting for a choice or is
 * running, INELIGIBLE when the choice is not offered. */
void gcal_conference_manager_resolve_split_async (GcalConferenceManager *, const char *uuid, GcalConferenceSplitChoice,
                                                  GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_manager_resolve_split_finish (GcalConferenceManager *, GAsyncResult *, GError **);
/* A calendar change only the user can settle stops in Needs Attention
 * until they say what happened (#34, #35). Retry cannot settle it, and
 * Cancel is refused. Returns the answers it offers, as
 * GCAL_CONFERENCE_OUTCOME_OFFERS bits, or 0 when it is not waiting:
 *  - Both: nothing can be proven. A move whose receipt was lost, found in
 *    its new calendar as moved, while only a server calendar, whose miss may
 *    be a failed read, reports the original gone (#32); a whole-series
 *    removal whose receipt was lost, which only such a calendar's miss
 *    reports done (#33).
 *    An occurrence removal (THIS_ONLY or THIS_AND_FUTURE, with a
 *    RECURRENCE-ID, #38) whose series is missing where a miss proves nothing
 *    (as for #33), or whose series cannot be judged.
 *  - NOT_APPLIED alone: the original was found, so "it took effect" is never
 *    offered. A move found in both calendars (its new one as moved); a
 *    whole-series removal whose series is still there (#35); an occurrence
 *    removal whose occurrences are still in their series (#38).
 *  - APPLIED alone: a split being undone whose future series a server
 *    calendar misses, online, without a confirmed removal of it to prove
 *    it gone (#45). Its NOT_APPLIED would be no answer: undo removes the
 *    series itself once found.
 * Also offered for a move that changed its room: replaced it, dropped it,
 * or added one (#36). An occurrence removal whose occurrences the series
 * no longer holds is committed without asking, on any calendar (#38).
 * Not offered while the change runs. With no answer nothing changes: no
 * ownership moves, and no room is deleted. */
guint gcal_conference_manager_get_outcome_choices (GcalConferenceManager *, const char *uuid);
/* Journals @choice as the user's, then carries it out:
 *  - APPLIED: like Retry, but the original's absence counts as the user
 *    confirmed it. The new calendar must still hold the change as made, and
 *    the original calendar must still not find it; otherwise the choice
 *    lapses, nothing is committed, and the change waits again. Committed, a
 *    move's new room, if any, is recorded for the moved event, and cleanup
 *    then deletes the original's room if the move replaced or dropped it.
 *    A whole removal's room is deleted; an occurrence removal's commit only
 *    ends the operation. Nothing is deleted before the commit.
 *  - NOT_APPLIED: ends the change as not made, in the same journal write that
 *    records the choice. The original's room stays recorded for it, and
 *    nothing remote is contacted or deleted. A move's copy in its new
 *    calendar stays there. If the move brought a new room, that same write
 *    records it for the copy (operation UUID, desired revision), so deleting
 *    the copy later deletes that room; if another room is already recorded
 *    for the copy, nothing is written and this fails CONFLICT (#36). With no
 *    new room the copy is unowned: deleting it later deletes no room.
 *  - UNDECIDED: journals and changes nothing.
 * Fails CONFLICT when the change is not waiting for a choice or is
 * running, INELIGIBLE for a choice it does not offer. A journal failure changes
 * nothing.
 * For a whole removal (#33), APPLIED commits it, and its room is deleted,
 * only while the calendar still misses the series; found, the choice lapses.
 * For an occurrence removal (#38), APPLIED commits it while its series is
 * missing or cannot be judged, and nothing else: no ownership record changes
 * and no room is deleted. Its occurrences found in the series, the choice
 * lapses (CONFLICT).
 * For a split undo (#45), APPLIED lets undo go on as if the future series
 * were removed: it restores what the past series still needs, then ends.
 * Found again, the answer lapses and undo removes the series itself. Its
 * room stays recorded as owned, for an explicit cleanup. */
void gcal_conference_manager_resolve_outcome_async (GcalConferenceManager *, const char *uuid, GcalConferenceOutcomeChoice,
                                                    GCancellable *, GAsyncReadyCallback, gpointer);
gboolean gcal_conference_manager_resolve_outcome_finish (GcalConferenceManager *, GAsyncResult *, GError **);
G_END_DECLS
