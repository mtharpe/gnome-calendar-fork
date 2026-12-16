/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "gcal-conference-types.h"
#include "gcal-recurrence.h"
G_BEGIN_DECLS

typedef enum
{
  GCAL_CONFERENCE_OPERATION_PREPARED,
  GCAL_CONFERENCE_OPERATION_CREATING,
  GCAL_CONFERENCE_OPERATION_CREATE_UNKNOWN,
  GCAL_CONFERENCE_OPERATION_REMOTE_READY,
  GCAL_CONFERENCE_OPERATION_SAVING,
  GCAL_CONFERENCE_OPERATION_SAVE_UNKNOWN,
  GCAL_CONFERENCE_OPERATION_COMMITTED,
  GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING,
  GCAL_CONFERENCE_OPERATION_DONE,
  GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION,
} GcalConferenceOperationState;
typedef enum
{
  GCAL_CONFERENCE_CHOICE_KEEP,
  GCAL_CONFERENCE_CHOICE_NONE,
  GCAL_CONFERENCE_CHOICE_CONNECTION,
} GcalConferenceChoiceKind;
typedef struct
{
  GcalConferenceChoiceKind kind;
  char *connection_uuid;
  gboolean replace_external;
} GcalConferenceChoice;
GcalConferenceChoice *gcal_conference_choice_copy (const GcalConferenceChoice *);
void gcal_conference_choice_free (GcalConferenceChoice *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceChoice, gcal_conference_choice_free)

#define GCAL_TYPE_CONFERENCE_OPERATION (gcal_conference_operation_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceOperation, gcal_conference_operation, GCAL, CONFERENCE_OPERATION, GObject)
/* Internal journal representation. Only the manager mutates live operations;
 * widgets consume getters and notify::state, never write these fields. */
/* What the user chose for a split stopped by an edit made elsewhere (#11).
 * Leaving it pending journals nothing. */
typedef enum
{
  GCAL_CONFERENCE_SPLIT_LEAVE_PENDING,
  GCAL_CONFERENCE_SPLIT_FINISH,
  GCAL_CONFERENCE_SPLIT_UNDO,
} GcalConferenceSplitChoice;
/* A set of choices, as gcal_conference_manager_get_split_choices returns it. */
#define GCAL_CONFERENCE_SPLIT_OFFERS(choice) (1u << (choice))
/* What the user says about a calendar change whose outcome Calendar cannot
 * prove (#34), for gcal_conference_manager_resolve_outcome_async. It is the
 * user's word, journaled as theirs, never inferred:
 *  - APPLIED: the change took effect. A move: the original event is gone,
 *    and the meeting stays with the moved event. A removal (#33): the event
 *    is gone, and its room is deleted.
 *  - NOT_APPLIED: the original event still exists. The change is abandoned,
 *    and the room stays recorded for the original event; nothing is deleted. */
typedef enum
{
  GCAL_CONFERENCE_OUTCOME_UNDECIDED,
  GCAL_CONFERENCE_OUTCOME_APPLIED,
  GCAL_CONFERENCE_OUTCOME_NOT_APPLIED,
} GcalConferenceOutcomeChoice;
/* A set of answers, as gcal_conference_manager_get_outcome_choices returns
 * it: both when nothing can be proven, NOT_APPLIED alone when the original
 * was found, so the change was not (or not wholly) made (#35). */
#define GCAL_CONFERENCE_OUTCOME_OFFERS(choice) (1u << (choice))
#define GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH \
  (GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_APPLIED) | GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_NOT_APPLIED))

struct _GcalConferenceOperation
{
  GObject parent_instance;
  char *uuid, *source_uid, *event_uid, *recurrence_id, *target_uid, *saved_event_uid;
  char *ownership_uuid;
  char *account_key, *connection_uuid, *before_ics, *desired_ics, *intent_ics;
  GcalConferenceResource *resource, *previous_resource;
  guint64 version;
  GcalConferenceOperationState state, resume_state;
  gboolean has_resume_state;
  GcalRecurrenceModType mod;
  gint write_kind;
  guint choice_kind;
  /* Complete immutable branch plans. Action UIDs use the planned future UID;
   * saved_event_uid is its sole provider-confirmed alias for execution. */
  gboolean split_series, split_source_removed, split_future_committed, split_source_committed;
  guint split_action_index;
  GVariant *split_actions; /* aa{sv}: branch,kind,mod,uid,rid,before_ics,desired_ics,calendar_bound */
  char *split_before_set_ics, *split_past_set_ics, *split_future_set_ics;
  /* a{s(ssas)}: future RID -> (its text before the latest carry, the text
   * that carry writes, every field carried so far). An edit made elsewhere and
   * carried into a future record is journaled before it is sent (#11), so a
   * later read tells the split's own carry from a change made to the record
   * itself, and undoes a carry whose edit was undone. */
  GVariant *split_carried;
  /* The choice the user made (journaled before any of its writes; FINISH may
   * fall back to none when it is no longer possible), and while the split
   * waits for one, the choices it offers. */
  guint split_choice, split_choice_offers;
  /* a{ss}: "source|RID" or "future|RID" -> each record as the split saw it
   * when it stopped for the user's choice. The choice covers that state only:
   * a record that later differs from it (attendees aside), other than as the
   * choice itself writes it, lapses the choice. */
  GVariant *split_consent;
  /* The split waits again because the choice made lapsed (the series changed
   * after it), until the next choice is journaled. */
  gboolean split_choice_lapsed;
  /* Undo's own removal of the future series was confirmed (#45): a later
   * miss of that series, online when asked and when answered, counts as
   * empty on any calendar. Cleared once the series is found again. */
  gboolean split_future_removed;
  /* A native split saved, whose new series EDS started in UTC and which is
   * not back in its zone yet (#19): its UID, once found. */
  gboolean rezone_pending;
  char *rezone_future_uid;
  /* Journaled before such a write: its new series may need that, so a crash
   * before the receipt makes recovery look for it first. */
  gboolean rezone_intent;
  /* The new series' meetings as the stored series showed them. */
  char *rezone_expected;
  /* The change stopped where only the user can settle it (#34, #35): the
   * answers it offers (GCAL_CONFERENCE_OUTCOME_OFFERS), set by the stop with
   * the room unchanged, and cleared by any later stop. outcome_choice is the
   * user's answer, journaled before it is carried out; NOT_APPLIED is
   * journaled with the DONE state itself. A journal from before #35 holds
   * outcome_unprovable, which reads as both answers. A split offers only
   * APPLIED, and only while undoing (#45): its future series is gone. */
  guint outcome_offers;
  guint outcome_choice;
  gboolean cleanup_only;
  gboolean removing, cancel_requested, retained_space, calendar_committed, preserve_ownership, remote_update_attempted, remote_updated;
  GcalConferenceError reason;
  /* Diagnostics only (#59): which check a confirmed provider refusal of a
   * create came from, journaled with that refusal's own transition and
   * cleared when a create is attempted again. Never read to decide anything.
   * Optional in the journal: absent reads as NONE, and a value this build
   * cannot read as UNSPECIFIED, without making the journal unreadable. */
  GcalConferenceRefusal refusal;
};
/* One action of a split's journal plan (split_actions, aa{sv}). The strings
 * are borrowed from @action and live as long as it does. */
typedef struct
{
  const char *branch, *uid, *rid, *before_ics, *desired_ics;
  guint kind, mod;
  gboolean calendar_bound;
} GcalConferenceSplitAction;
/* Parses one split action. Returns FALSE with the journal's error when it is
 * not a dictionary of exactly the eight keys, or a key has another type, or
 * kind is out of range. @out is zeroed on every failure path, including one
 * where an earlier lookup had already filled a field, so it is safe to read
 * after FALSE. The rid/mod rule stays with
 * gcal_conference_operation_validate_split. */
gboolean gcal_conference_split_action_parse (GVariant *action, GcalConferenceSplitAction *out, GError **error);
GcalConferenceOperation *gcal_conference_operation_new (void);
const char *gcal_conference_operation_get_uuid (GcalConferenceOperation *);
GcalConferenceOperationState gcal_conference_operation_get_state (GcalConferenceOperation *);
gboolean gcal_conference_operation_get_retained_space (GcalConferenceOperation *);
/* A move whose new event has another room than the original: one replaced,
 * dropped or added (#36). */
gboolean gcal_conference_operation_changes_room (GcalConferenceOperation *);
GcalConferenceError gcal_conference_operation_get_reason (GcalConferenceOperation *);
void gcal_conference_operation_notify_state (GcalConferenceOperation *);
gboolean gcal_conference_operation_validate_split (GcalConferenceOperation *, GError **);
GVariant *gcal_conference_operation_serialize (GcalConferenceOperation *);
GcalConferenceOperation *gcal_conference_operation_deserialize (GVariant *, GError **);
GVariant *gcal_conference_resource_serialize (const GcalConferenceResource *);
GcalConferenceResource *gcal_conference_resource_deserialize (GVariant *, GError **);
G_END_DECLS
