/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "gcal-conference-types.h"
#include "gcal-conference-operation.h"

G_BEGIN_DECLS

#define GCAL_TYPE_CONFERENCE_STORE (gcal_conference_store_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceStore, gcal_conference_store, GCAL, CONFERENCE_STORE, GObject)

/* A snapshot of locally recorded ownership, never adopted from a join URL. */
typedef struct
{
  char *source_uid, *event_uid, *recurrence_id, *revision, *operation_uuid, *account_key;
  GcalConferenceResource *resource;
} GcalConferenceOwned;
void gcal_conference_owned_free (GcalConferenceOwned *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceOwned, gcal_conference_owned_free)
GPtrArray *gcal_conference_store_list_owned (GcalConferenceStore *, GError **);
gboolean gcal_conference_store_prepare_owned_cleanup (GcalConferenceStore *, GcalConferenceOperation *, GError **);
gboolean gcal_conference_store_owned_matches (GcalConferenceStore *, GcalConferenceOperation *, GError **);
gboolean gcal_conference_store_commit_owned_cleanup (GcalConferenceStore *, GcalConferenceOperation *, GError **);

GcalConferenceStore *gcal_conference_store_new (GFile *database, GError **error);
gboolean gcal_conference_store_put_connection (GcalConferenceStore *, GcalConferenceConnection *, GError **);
gboolean gcal_conference_store_put_workstation_connection (GcalConferenceStore *, GcalConferenceConnection *, const char *account_key, GError **);
char *gcal_conference_store_dup_workstation_account (GcalConferenceStore *, const char *uuid, GError **);
GListModel *gcal_conference_store_list_all_connections (GcalConferenceStore *, GError **);
gboolean gcal_conference_store_assign (GcalConferenceStore *, const char *account_key, const char *uuid, gboolean enabled, GError **);
GListModel *gcal_conference_store_list_connections (GcalConferenceStore *, const char *account_key, GError **);
gboolean gcal_conference_store_set_default (GcalConferenceStore *, const char *account_key, const char *nullable_uuid, GError **);
char *gcal_conference_store_dup_default (GcalConferenceStore *, const char *account_key, GError **);

gboolean gcal_conference_store_save_operation (GcalConferenceStore *, GcalConferenceOperation *, GError **);
GcalConferenceOperation *gcal_conference_store_load_operation (GcalConferenceStore *, const char *uuid, GError **);
GListModel *gcal_conference_store_list_pending (GcalConferenceStore *, GError **);
/* Index is already advanced past the confirmed action. Neither API infers
 * confirmation or performs remote work. Source commit requires all actions. */
gboolean gcal_conference_store_commit_split_future (GcalConferenceStore *, GcalConferenceOperation *, const char *actual_future_revision_ics, GError **);
gboolean gcal_conference_store_commit_split_source (GcalConferenceStore *, GcalConferenceOperation *, const char *actual_past_revision_ics, GError **);
gboolean gcal_conference_store_commit_saved (GcalConferenceStore *, GcalConferenceOperation *, GError **);
/* Ends a move the user said was not made (#36), in one transaction: the
 * NOT_APPLIED choice, the DONE state and, when @record_resource is set, an
 * ownership record of it for the copy in the move's new calendar, keyed and
 * valued as gcal_conference_store_commit_saved () would. The original's record
 * is not touched. A record already there for the copy with another room is a
 * CONFLICT; on any failure nothing is written and @op is left as it was.
 * @ownership_inserted is TRUE only after a committed new ownership row;
 * notify listeners after removing the pending operation. */
gboolean gcal_conference_store_finish_not_applied (GcalConferenceStore *, GcalConferenceOperation *,
                                                   const GcalConferenceResource *record_resource, gboolean *ownership_inserted, GError **);
void gcal_conference_store_notify_ownership_changed (GcalConferenceStore *);
/* A cancelled split whose room was made but whose future series was never
 * written (cursor 0): records that room as owned, under the planned future
 * UID and revision, for an explicit cleanup only, and marks the split DONE,
 * in one transaction. Never for a calendar-bound room. */
gboolean gcal_conference_store_keep_staged_split_room (GcalConferenceStore *, GcalConferenceOperation *,
                                                       const char *planned_uid, const char *planned_revision, GError **);
GcalConferenceResource *gcal_conference_store_lookup_owned (GcalConferenceStore *, const char *source_uid, const char *event_uid, const char *recurrence_id, char **nullable_revision, GError **);
gboolean gcal_conference_store_is_disconnected (GcalConferenceStore *, const char *);
gboolean gcal_conference_store_disconnect (GcalConferenceStore *, const char *, GError **);
/* A record whose payload can't be read belongs to the identity of the conference its
 * recording operation wrote for that record's key (for a split: the original series'
 * conference on its own record, the future's on the future record); one that can't be
 * traced to an identity counts for every identity. */
gboolean gcal_conference_store_has_owned_meetings (GcalConferenceStore *, const char *);
/* The refusals of remove_connection that don't depend on forget_meetings, without deleting
 * or requiring a sign-out first: CONFLICT while an unfinished operation names the identity,
 * STORAGE when the journal or an ownership record that can't be traced can't be read. Run
 * it before signing out so those refusals never leave an account half-removed. */
gboolean gcal_conference_store_check_remove_connection (GcalConferenceStore *, const char *uuid, GError **);
/* Deletes a signed-out identity with its assignments, defaults and workstation binding.
 * Fails (GCAL_CONFERENCE_ERROR_CONFLICT) while an operation that is not DONE names it (its
 * connection, or the connection of its conference or previous conference),
 * checked in the same transaction as the delete; nothing is deleted then. Also fails
 * (CONFLICT) while meetings are recorded for it unless forget_meetings, which drops only
 * this identity's ownership records (damaged ones too, traced through the operation that
 * recorded them); remote meetings are never touched. A record that can't be traced to any
 * identity makes it fail (STORAGE) rather than risk another identity's records. */
gboolean gcal_conference_store_remove_connection (GcalConferenceStore *, const char *uuid, gboolean forget_meetings, GError **);
G_END_DECLS
