/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-operation.h"
#include "gcal-calendar-write.h"
#include <libical/ical.h>
G_DEFINE_FINAL_TYPE (GcalConferenceOperation, gcal_conference_operation, G_TYPE_OBJECT)
enum
{
  PROP_0,
  PROP_STATE,
  PROP_RETAINED,
  N_PROPS
};
static GParamSpec *properties[N_PROPS];
GcalConferenceChoice *
gcal_conference_choice_copy (const GcalConferenceChoice *choice)
{
  GcalConferenceChoice *copy = g_new0 (GcalConferenceChoice, 1);
  *copy = *choice;
  copy->connection_uuid = g_strdup (choice->connection_uuid);
  return copy;
}
void
gcal_conference_choice_free (GcalConferenceChoice *choice)
{
  if (!choice)
    return;
  g_free (choice->connection_uuid);
  g_free (choice);
}
GVariant *
gcal_conference_resource_serialize (const GcalConferenceResource *r)
{
  return g_variant_ref_sink (g_variant_new ("(sssssssu)", r->provider_id, r->connection_uuid, r->owner_subject,
                                            r->owner_issuer, r->remote_id, r->join_uri ? r->join_uri : "", r->dial_in ? r->dial_in : "", (guint) r->capabilities));
}
GcalConferenceResource *
gcal_conference_resource_deserialize (GVariant *value, GError **error)
{
  const char *provider, *uuid, *subject, *issuer, *remote, *uri, *dial;
  guint caps;
  if (!g_variant_is_of_type (value, G_VARIANT_TYPE ("(sssssssu)")))
    goto invalid;
  g_variant_get (value, "(&s&s&s&s&s&s&su)", &provider, &uuid, &subject, &issuer, &remote, &uri, &dial, &caps);
  if (!*provider || !g_uuid_string_is_valid (uuid) || !*subject || !*issuer || !*remote)
    goto invalid;
  GcalConferenceResource *r = gcal_conference_resource_new (provider, uuid, subject, issuer, remote, uri, dial);
  r->capabilities = caps;
  return r;
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Invalid conference resource journal");
  return NULL;
}
GVariant *
gcal_conference_operation_serialize (GcalConferenceOperation *op)
{
  GVariantBuilder builder;
  g_variant_builder_init (&builder, G_VARIANT_TYPE_VARDICT);
#define STRING_FIELD(field) \
  if (op->field)            \
  g_variant_builder_add (&builder, "{sv}", #field, g_variant_new_string (op->field))
  STRING_FIELD (uuid);
  STRING_FIELD (source_uid);
  STRING_FIELD (event_uid);
  STRING_FIELD (recurrence_id);
  STRING_FIELD (target_uid);
  STRING_FIELD (saved_event_uid);
  STRING_FIELD (ownership_uuid);
  STRING_FIELD (account_key);
  STRING_FIELD (connection_uuid);
  STRING_FIELD (before_ics);
  STRING_FIELD (desired_ics);
  STRING_FIELD (intent_ics);
  STRING_FIELD (split_before_set_ics);
  STRING_FIELD (split_past_set_ics);
  STRING_FIELD (split_future_set_ics);
  STRING_FIELD (rezone_future_uid);
  STRING_FIELD (rezone_expected);
#undef STRING_FIELD
#define UINT_FIELD(field) g_variant_builder_add (&builder, "{sv}", #field, g_variant_new_uint32 (op->field))
  UINT_FIELD (state);
  UINT_FIELD (mod);
  UINT_FIELD (write_kind);
  UINT_FIELD (choice_kind);
  UINT_FIELD (reason);
  UINT_FIELD (split_action_index);
  if (op->split_choice) UINT_FIELD (split_choice);
  if (op->split_choice_offers) UINT_FIELD (split_choice_offers);
  if (op->outcome_choice) UINT_FIELD (outcome_choice);
  if (op->outcome_offers) UINT_FIELD (outcome_offers);
  if (op->refusal) UINT_FIELD (refusal);
  if (op->has_resume_state)
    UINT_FIELD (resume_state);
#undef UINT_FIELD
#define BOOL_FIELD(field) g_variant_builder_add (&builder, "{sv}", #field, g_variant_new_boolean (op->field))
  BOOL_FIELD (split_series);
  BOOL_FIELD (split_source_removed);
  BOOL_FIELD (split_future_committed);
  BOOL_FIELD (split_source_committed);
  if (op->split_choice_lapsed) BOOL_FIELD (split_choice_lapsed);
  if (op->split_future_removed) BOOL_FIELD (split_future_removed);
  if (op->rezone_pending) BOOL_FIELD (rezone_pending);
  if (op->rezone_intent) BOOL_FIELD (rezone_intent);
  BOOL_FIELD (cleanup_only);
  BOOL_FIELD (removing);
  BOOL_FIELD (cancel_requested);
  BOOL_FIELD (retained_space);
  BOOL_FIELD (calendar_committed);
  BOOL_FIELD (preserve_ownership);
  BOOL_FIELD (remote_update_attempted);
  BOOL_FIELD (remote_updated);
#undef BOOL_FIELD
  if (op->split_actions) g_variant_builder_add (&builder, "{sv}", "split_actions", op->split_actions);
  if (op->split_carried) g_variant_builder_add (&builder, "{sv}", "split_carried", op->split_carried);
  if (op->split_consent) g_variant_builder_add (&builder, "{sv}", "split_consent", op->split_consent);
  if (op->resource)
    {
      g_autoptr (GVariant) resource = gcal_conference_resource_serialize (op->resource);
      g_variant_builder_add (&builder, "{sv}", "resource", resource);
    }
  if (op->previous_resource)
    {
      g_autoptr (GVariant) resource = gcal_conference_resource_serialize (op->previous_resource);
      g_variant_builder_add (&builder, "{sv}", "previous_resource", resource);
    }
  return g_variant_ref_sink (g_variant_builder_end (&builder));
}
GcalConferenceOperation *
gcal_conference_operation_deserialize (GVariant *value, GError **error)
{
  g_autoptr (GcalConferenceOperation) op = gcal_conference_operation_new ();
  g_autoptr (GVariant) resource = NULL;
  g_autoptr (GVariant) previous = NULL;
  g_autoptr (GVariant) cleanup_flag = NULL;
  guint state, mod, kind, reason, choice;
  if (!g_variant_is_of_type (value, G_VARIANT_TYPE_VARDICT))
    goto invalid;
#define STRING_FIELD(field)             \
  g_clear_pointer (&op->field, g_free); \
  g_variant_lookup (value, #field, "s", &op->field)
  STRING_FIELD (uuid);
  STRING_FIELD (source_uid);
  STRING_FIELD (event_uid);
  STRING_FIELD (recurrence_id);
  STRING_FIELD (target_uid);
  STRING_FIELD (saved_event_uid);
  STRING_FIELD (ownership_uuid);
  STRING_FIELD (account_key);
  STRING_FIELD (connection_uuid);
  STRING_FIELD (before_ics);
  STRING_FIELD (desired_ics);
  STRING_FIELD (intent_ics);
  STRING_FIELD (split_before_set_ics);
  STRING_FIELD (split_past_set_ics);
  STRING_FIELD (split_future_set_ics);
  STRING_FIELD (rezone_future_uid);
  STRING_FIELD (rezone_expected);
#undef STRING_FIELD
  if (!op->uuid || !g_uuid_string_is_valid (op->uuid) || !op->source_uid || !*op->source_uid ||
      !op->event_uid || !*op->event_uid || !op->recurrence_id ||
      !g_variant_lookup (value, "state", "u", &state) || state > GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION ||
      !g_variant_lookup (value, "mod", "u", &mod) || mod > GCAL_RECURRENCE_MOD_ALL ||
      !g_variant_lookup (value, "write_kind", "u", &kind) || kind > GCAL_CALENDAR_WRITE_MOVE ||
      !g_variant_lookup (value, "choice_kind", "u", &choice) || choice > GCAL_CONFERENCE_CHOICE_CONNECTION ||
      !g_variant_lookup (value, "reason", "u", &reason) || reason > GCAL_CONFERENCE_ERROR_CONFLICT)
    goto invalid;
  op->choice_kind = choice;
  op->state = state;
  op->mod = mod;
  op->write_kind = kind;
  op->reason = reason;
  guint resume;
  if (g_variant_lookup (value, "resume_state", "u", &resume))
    {
      if (resume >= GCAL_CONFERENCE_OPERATION_DONE)
        goto invalid;
      op->resume_state = resume;
      op->has_resume_state = TRUE;
    }
#define BOOL_FIELD(field)                                 \
  if (!g_variant_lookup (value, #field, "b", &op->field)) \
  goto invalid
  BOOL_FIELD (removing);
  BOOL_FIELD (cancel_requested);
  BOOL_FIELD (retained_space);
  BOOL_FIELD (calendar_committed);
  BOOL_FIELD (preserve_ownership);
  BOOL_FIELD (remote_update_attempted);
  BOOL_FIELD (remote_updated);
#undef BOOL_FIELD
  cleanup_flag = g_variant_lookup_value (value, "cleanup_only", NULL);
  if (cleanup_flag)
    {
      if (!g_variant_is_of_type (cleanup_flag, G_VARIANT_TYPE_BOOLEAN)) goto invalid;
      op->cleanup_only = g_variant_get_boolean (cleanup_flag);
    }
#define OPTIONAL_BOOL(field) \
  { g_autoptr (GVariant) field_value = g_variant_lookup_value (value, #field, NULL); \
    if (field_value) { if (!g_variant_is_of_type (field_value, G_VARIANT_TYPE_BOOLEAN)) goto invalid; op->field = g_variant_get_boolean (field_value); } }
  OPTIONAL_BOOL (split_series);
  OPTIONAL_BOOL (split_source_removed);
  OPTIONAL_BOOL (split_future_committed);
  OPTIONAL_BOOL (split_source_committed);
  OPTIONAL_BOOL (split_choice_lapsed);
  OPTIONAL_BOOL (split_future_removed);
  OPTIONAL_BOOL (rezone_pending);
  OPTIONAL_BOOL (rezone_intent);
#undef OPTIONAL_BOOL
  { g_autoptr (GVariant) outcome = g_variant_lookup_value (value, "outcome_choice", NULL);
    g_autoptr (GVariant) offers = g_variant_lookup_value (value, "outcome_offers", NULL);
    g_autoptr (GVariant) unprovable = g_variant_lookup_value (value, "outcome_unprovable", NULL);
    if ((outcome && !g_variant_is_of_type (outcome, G_VARIANT_TYPE_UINT32)) ||
        (offers && !g_variant_is_of_type (offers, G_VARIANT_TYPE_UINT32)) ||
        (unprovable && (!g_variant_is_of_type (unprovable, G_VARIANT_TYPE_BOOLEAN) || offers))) goto invalid;
    op->outcome_choice = outcome ? g_variant_get_uint32 (outcome) : 0;
    op->outcome_offers = offers ? g_variant_get_uint32 (offers)
                       : unprovable && g_variant_get_boolean (unprovable) ? GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH : 0; }
  /* Diagnostics only (#59): unlike the fields above, a refusal this build
   * cannot read never makes the journal unreadable. Only a uint32 it knows is
   * kept; any other value or type reads as UNSPECIFIED. */
  { g_autoptr (GVariant) refusal = g_variant_lookup_value (value, "refusal", NULL);
    op->refusal = !refusal ? GCAL_CONFERENCE_REFUSAL_NONE
                : g_variant_is_of_type (refusal, G_VARIANT_TYPE_UINT32) && g_variant_get_uint32 (refusal) <= GCAL_CONFERENCE_REFUSAL_LAST
                ? (GcalConferenceRefusal) g_variant_get_uint32 (refusal)
                : GCAL_CONFERENCE_REFUSAL_UNSPECIFIED; }
  { g_autoptr (GVariant) index = g_variant_lookup_value (value, "split_action_index", NULL);
    if (index) { if (!g_variant_is_of_type (index, G_VARIANT_TYPE_UINT32)) goto invalid; op->split_action_index = g_variant_get_uint32 (index); } }
  op->split_actions = g_variant_lookup_value (value, "split_actions", NULL);
  op->split_carried = g_variant_lookup_value (value, "split_carried", NULL);
  op->split_consent = g_variant_lookup_value (value, "split_consent", NULL);
  if (op->split_consent && (!g_variant_is_of_type (op->split_consent, G_VARIANT_TYPE ("a{ss}")) || !op->split_actions))
    goto invalid;
  { g_autoptr (GVariant) choice_value = g_variant_lookup_value (value, "split_choice", NULL);
    g_autoptr (GVariant) offers_value = g_variant_lookup_value (value, "split_choice_offers", NULL);
    if ((choice_value && !g_variant_is_of_type (choice_value, G_VARIANT_TYPE_UINT32)) ||
        (offers_value && !g_variant_is_of_type (offers_value, G_VARIANT_TYPE_UINT32))) goto invalid;
    op->split_choice = choice_value ? g_variant_get_uint32 (choice_value) : 0;
    op->split_choice_offers = offers_value ? g_variant_get_uint32 (offers_value) : 0;
    if (op->split_choice > GCAL_CONFERENCE_SPLIT_UNDO ||
        (op->split_choice_offers & ~(GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_FINISH) | GCAL_CONFERENCE_SPLIT_OFFERS (GCAL_CONFERENCE_SPLIT_UNDO))))
      goto invalid; }
  if (op->split_carried && (!g_variant_is_of_type (op->split_carried, G_VARIANT_TYPE ("a{s(ssas)}")) || !op->split_actions))
    goto invalid;
  resource = g_variant_lookup_value (value, "resource", NULL);
  if (resource && !(op->resource = gcal_conference_resource_deserialize (resource, error)))
    return NULL;
  previous = g_variant_lookup_value (value, "previous_resource", NULL);
  if (previous && !(op->previous_resource = gcal_conference_resource_deserialize (previous, error)))
    return NULL;
  if (op->cleanup_only && (!op->ownership_uuid || !g_uuid_string_is_valid (op->ownership_uuid) ||
      !op->account_key || !op->before_ics || !op->previous_resource || op->calendar_committed ||
      op->removing || *op->recurrence_id || g_strcmp0 (op->previous_resource->provider_id, "zoom") ||
      (op->previous_resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT)))
    goto invalid;
  /* Only a move, or a removal (#33), outside a split stops for the user's
   * word; in a split, only an undo, for "it is gone" (#45). */
  if (op->outcome_choice > GCAL_CONFERENCE_OUTCOME_NOT_APPLIED || (op->outcome_offers & ~GCAL_CONFERENCE_OUTCOME_OFFERS_BOTH) ||
      (op->outcome_choice && !(op->outcome_offers & GCAL_CONFERENCE_OUTCOME_OFFERS (op->outcome_choice))) ||
      (op->outcome_offers && !op->split_series && op->write_kind != GCAL_CALENDAR_WRITE_MOVE && !op->removing) ||
      (op->outcome_offers && op->split_series && (op->split_choice != GCAL_CONFERENCE_SPLIT_UNDO ||
       op->outcome_offers != GCAL_CONFERENCE_OUTCOME_OFFERS (GCAL_CONFERENCE_OUTCOME_APPLIED))))
    goto invalid;
  if (!gcal_conference_operation_validate_split (op, error)) return NULL;
  return g_steal_pointer (&op);
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Invalid conference operation journal");
  return NULL;
}
static void
gcal_conference_operation_finalize (GObject *object)
{
  GcalConferenceOperation *op = GCAL_CONFERENCE_OPERATION (object);
  g_free (op->uuid);
  g_free (op->source_uid);
  g_free (op->event_uid);
  g_free (op->recurrence_id);
  g_free (op->target_uid);
  g_free (op->saved_event_uid);
  g_free (op->ownership_uuid);
  g_free (op->account_key);
  g_free (op->connection_uuid);
  g_free (op->before_ics);
  g_free (op->desired_ics);
  g_free (op->intent_ics);
  g_free (op->split_before_set_ics);
  g_free (op->split_past_set_ics);
  g_free (op->split_future_set_ics);
  g_free (op->rezone_future_uid);
  g_free (op->rezone_expected);
  g_clear_pointer (&op->split_actions, g_variant_unref);
  g_clear_pointer (&op->split_carried, g_variant_unref);
  g_clear_pointer (&op->split_consent, g_variant_unref);
  g_clear_pointer (&op->resource, gcal_conference_resource_free);
  g_clear_pointer (&op->previous_resource, gcal_conference_resource_free);
  G_OBJECT_CLASS (gcal_conference_operation_parent_class)->finalize (object);
}
static void
gcal_conference_operation_get_property (GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GcalConferenceOperation *op = GCAL_CONFERENCE_OPERATION (object);
  if (id == PROP_STATE)
    g_value_set_uint (value, op->state);
  else if (id == PROP_RETAINED)
    g_value_set_boolean (value, op->retained_space);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
}
static void
gcal_conference_operation_class_init (GcalConferenceOperationClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_conference_operation_finalize;
  G_OBJECT_CLASS (klass)->get_property = gcal_conference_operation_get_property;
  properties[PROP_STATE] = g_param_spec_uint ("state", NULL, NULL, 0, GCAL_CONFERENCE_OPERATION_NEEDS_ATTENTION,
                                              GCAL_CONFERENCE_OPERATION_PREPARED, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  properties[PROP_RETAINED] = g_param_spec_boolean ("retained-space", NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties (G_OBJECT_CLASS (klass), N_PROPS, properties);
}
static void
gcal_conference_operation_init (GcalConferenceOperation *self)
{
  self->uuid = g_uuid_string_random ();
}
GcalConferenceOperation *
gcal_conference_operation_new (void)
{
  return g_object_new (GCAL_TYPE_CONFERENCE_OPERATION, NULL);
}
const char *
gcal_conference_operation_get_uuid (GcalConferenceOperation *self)
{
  return self->uuid;
}
GcalConferenceOperationState
gcal_conference_operation_get_state (GcalConferenceOperation *self)
{
  return self->state;
}
gboolean
gcal_conference_operation_get_retained_space (GcalConferenceOperation *self)
{
  return self->retained_space;
}
gboolean
gcal_conference_operation_changes_room (GcalConferenceOperation *self)
{
  return self->write_kind == GCAL_CALENDAR_WRITE_MOVE &&
         !gcal_conference_resource_same (self->resource, self->previous_resource);
}
GcalConferenceError
gcal_conference_operation_get_reason (GcalConferenceOperation *self)
{
  return self->reason;
}
void
gcal_conference_operation_notify_state (GcalConferenceOperation *self)
{
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_STATE]);
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_RETAINED]);
}

static gboolean
split_invalid (GError **error)
{
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE, "Invalid or unsafe future-series split journal");
  return FALSE;
}
static char *
split_component_text (icalcomponent *component)
{
  icalcomponent *copy = icalcomponent_new_clone (component);
  icalcomponent_normalize (copy);
  char *text = icalcomponent_as_ical_string_r (copy);
  icalcomponent_free (copy);
  return text;
}
static char *
split_rid (icalcomponent *root, icalcomponent *component)
{
  icalproperty *property = icalcomponent_get_first_property (component, ICAL_RECURRENCEID_PROPERTY);
  if (!property) return g_strdup ("");
  if (icalcomponent_count_properties (component, ICAL_RECURRENCEID_PROPERTY) != 1 ||
      icalproperty_get_first_parameter (property, ICAL_RANGE_PARAMETER)) return NULL;
  struct icaltimetype value = icalproperty_get_recurrenceid (property);
  if (icaltime_is_null_time (value) || !icaltime_is_valid_time (value)) return NULL;
  if (!value.is_date && !icaltime_is_utc (value))
    {
      icalparameter *parameter = icalproperty_get_first_parameter (property, ICAL_TZID_PARAMETER);
      const char *tzid = parameter ? icalparameter_get_tzid (parameter) : NULL;
      icaltimezone *zone = tzid ? icalcomponent_get_timezone (root, tzid) : NULL;
      if (!zone && tzid) zone = icaltimezone_get_builtin_timezone (tzid);
      if (!zone) return NULL;
      value.zone = zone;
      value = icaltime_convert_to_zone (value, icaltimezone_get_utc_timezone ());
    }
  return icaltime_as_ical_string_r (value);
}
/* A complete UID set, keyed by typed canonical RID. Keep every component byte
 * after libical normalization, including cancellation and attendee metadata. */
static GHashTable *
split_set (const char *text, char **out_uid)
{
  GHashTable *set = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  if (!text || !*text) return set;
  icalcomponent *root = icalparser_parse_string (text);
  if (!root) goto invalid;
  icalcomponent_kind kind = icalcomponent_isa (root);
  if (kind != ICAL_VCALENDAR_COMPONENT && kind != ICAL_VEVENT_COMPONENT) goto invalid;
  for (icalcomponent *component = kind == ICAL_VEVENT_COMPONENT ? root : icalcomponent_get_first_component (root, ICAL_ANY_COMPONENT);
       component; component = kind == ICAL_VEVENT_COMPONENT ? NULL : icalcomponent_get_next_component (root, ICAL_ANY_COMPONENT))
    {
      if (icalcomponent_isa (component) == ICAL_VTIMEZONE_COMPONENT) continue;
      if (icalcomponent_isa (component) != ICAL_VEVENT_COMPONENT ||
          icalcomponent_count_properties (component, ICAL_UID_PROPERTY) != 1 ||
          icalcomponent_count_properties (component, ICAL_EXRULE_PROPERTY)) goto invalid;
      const char *uid = icalcomponent_get_uid (component);
      if (!uid || !*uid || (*out_uid && g_strcmp0 (*out_uid, uid))) goto invalid;
      if (!*out_uid) *out_uid = g_strdup (uid);
      g_autofree char *rid = split_rid (root, component);
      if (!rid || g_hash_table_contains (set, rid)) goto invalid;
      g_hash_table_insert (set, g_steal_pointer (&rid), split_component_text (component));
    }
  icalcomponent_free (root);
  if (g_hash_table_size (set) && !g_hash_table_contains (set, "")) goto invalid_no_root;
  return set;
invalid:
  if (root) icalcomponent_free (root);
invalid_no_root:
  g_hash_table_unref (set);
  return NULL;
}
static gboolean
split_snapshot_matches (const char *snapshot, const char *expected, const char *uid)
{
  if (!expected) return snapshot && !*snapshot;
  if (!snapshot || !*snapshot) return FALSE;
  icalcomponent *component = icalparser_parse_string (snapshot);
  if (!component) return FALSE;
  gboolean matches = icalcomponent_isa (component) == ICAL_VEVENT_COMPONENT &&
    g_strcmp0 (icalcomponent_get_uid (component), uid) == 0;
  g_autofree char *normalized = matches ? split_component_text (component) : NULL;
  matches = matches && !g_strcmp0 (normalized, expected);
  icalcomponent_free (component);
  return matches;
}

gboolean
gcal_conference_split_action_parse (GVariant *action, GcalConferenceSplitAction *out, GError **error)
{
  *out = (GcalConferenceSplitAction) { 0 };
  if (!action || !g_variant_is_of_type (action, G_VARIANT_TYPE_VARDICT) || g_variant_n_children (action) != 8 ||
      !g_variant_lookup (action, "branch", "&s", &out->branch) ||
      !g_variant_lookup (action, "kind", "u", &out->kind) ||
      !g_variant_lookup (action, "mod", "u", &out->mod) ||
      !g_variant_lookup (action, "uid", "&s", &out->uid) ||
      !g_variant_lookup (action, "rid", "&s", &out->rid) ||
      !g_variant_lookup (action, "before_ics", "&s", &out->before_ics) ||
      !g_variant_lookup (action, "desired_ics", "&s", &out->desired_ics) ||
      !g_variant_lookup (action, "calendar_bound", "b", &out->calendar_bound) ||
      out->kind > GCAL_CALENDAR_WRITE_REMOVE)
    {
      /* A lookup that succeeded before the failing one filled some fields.
       * Zero them again so a caller can never see half-parsed data. */
      *out = (GcalConferenceSplitAction) { 0 };
      return split_invalid (error);
    }
  return TRUE;
}

gboolean
gcal_conference_operation_validate_split (GcalConferenceOperation *op, GError **error)
{
  if (!op->split_series)
    {
      if (op->split_source_removed || op->split_future_committed || op->split_source_committed || op->split_action_index ||
          op->split_actions || op->split_before_set_ics || op->split_past_set_ics || op->split_future_set_ics ||
          op->split_choice || op->split_choice_offers || op->split_future_removed)
        return split_invalid (error);
      return TRUE;
    }
  /* Undo is chosen only once the future series is written; a choice is made
   * or offered only for a planned split. */
  if ((op->split_choice || op->split_choice_offers) && !op->split_actions) return split_invalid (error);
  if (op->split_choice == GCAL_CONFERENCE_SPLIT_UNDO && (!op->split_future_committed || op->split_source_committed))
    return split_invalid (error);
  /* Only undo removes the future series. A choice that lapsed after it did
   * leaves it removed while the user chooses again; finishing is then never
   * offered (the planned future series is not there). */
  if (op->split_future_removed && (!op->split_future_committed || op->split_source_committed ||
      op->split_choice == GCAL_CONFERENCE_SPLIT_FINISH))
    return split_invalid (error);
  if (!op->source_uid || !op->target_uid || g_strcmp0 (op->source_uid, op->target_uid) ||
      !op->event_uid || !*op->event_uid || !op->recurrence_id || *op->recurrence_id ||
      op->mod != GCAL_RECURRENCE_MOD_ALL || op->write_kind != GCAL_CALENDAR_WRITE_UPDATE ||
      op->cleanup_only || op->removing || op->preserve_ownership || !op->account_key ||
      !op->split_before_set_ics || !op->split_past_set_ics || !op->split_future_set_ics)
    return split_invalid (error);
  g_autofree char *before_uid = NULL, *past_uid = NULL, *future_uid = NULL;
  g_autoptr (GHashTable) before = split_set (op->split_before_set_ics, &before_uid);
  g_autoptr (GHashTable) past = split_set (op->split_past_set_ics, &past_uid);
  g_autoptr (GHashTable) future = split_set (op->split_future_set_ics, &future_uid);
  if (!before || !past || !future || !g_hash_table_size (before) || !g_hash_table_size (future) ||
      g_strcmp0 (before_uid, op->event_uid) || (past_uid && g_strcmp0 (past_uid, op->event_uid)) ||
      !g_strcmp0 (future_uid, op->event_uid) || (!!g_hash_table_size (past) == !!op->split_source_removed) ||
      (op->saved_event_uid && (!*op->saved_event_uid || !g_strcmp0 (op->saved_event_uid, op->event_uid))))
    return split_invalid (error);
  if (!op->split_actions)
    {
      if (((op->state == GCAL_CONFERENCE_OPERATION_DONE && !op->cancel_requested) ||
           op->state == GCAL_CONFERENCE_OPERATION_COMMITTED || op->state == GCAL_CONFERENCE_OPERATION_CLEANUP_PENDING) ||
          op->split_action_index || op->split_future_committed || op->split_source_committed || op->calendar_committed)
        return split_invalid (error);
      return TRUE;
    }
  if (!g_variant_is_of_type (op->split_actions, G_VARIANT_TYPE ("aa{sv}"))) return split_invalid (error);
  guint length = g_variant_n_children (op->split_actions), future_count = 0, source_count = 0;
  if (length < 2 || length > 4096 || op->split_action_index > length) return split_invalid (error);
  g_autoptr (GHashTable) future_targets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_autoptr (GHashTable) source_targets = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (guint i = 0; i < length; i++)
    {
      g_autoptr (GVariant) action = g_variant_get_child_value (op->split_actions, i);
      GcalConferenceSplitAction parsed;
      if (!gcal_conference_split_action_parse (action, &parsed, error)) return FALSE;
      const char *branch = parsed.branch, *uid = parsed.uid, *rid = parsed.rid,
                 *old = parsed.before_ics, *desired = parsed.desired_ics;
      guint kind = parsed.kind, mod = parsed.mod; gboolean bound = parsed.calendar_bound;
      if ((*rid ? (mod != GCAL_RECURRENCE_MOD_THIS_ONLY &&
                   !(kind == GCAL_CALENDAR_WRITE_REMOVE && mod == GCAL_RECURRENCE_MOD_ONLY_THIS_STORED))
                : mod != GCAL_RECURRENCE_MOD_ALL)) return split_invalid (error);
      /* Only a confirmed calendar-bound receipt can replace the first EDS
       * create action. A standalone room (or no room) still needs that write. */
      gboolean receipt_bound = op->resource && (op->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT);
      if (i == 0 && bound != receipt_bound) return split_invalid (error);
      gboolean is_future = !g_strcmp0 (branch, "future");
      if (!is_future && g_strcmp0 (branch, "source")) return split_invalid (error);
      GHashTable *targets = is_future ? future_targets : source_targets;
      GHashTable *old_set = is_future ? NULL : before, *desired_set = is_future ? future : past;
      const char *expected_old = old_set ? g_hash_table_lookup (old_set, rid) : NULL;
      const char *expected_desired = g_hash_table_lookup (desired_set, rid);
      if (g_strcmp0 (uid, is_future ? future_uid : op->event_uid) || g_hash_table_contains (targets, rid) ||
          (is_future && (source_count || kind != GCAL_CALENDAR_WRITE_CREATE || (!future_count && *rid))) ||
          (!is_future && (!source_count && *rid)) || (bound && (!is_future || *rid || kind != GCAL_CALENDAR_WRITE_CREATE)) ||
          (kind == GCAL_CALENDAR_WRITE_CREATE && (expected_old || !expected_desired)) ||
          (kind == GCAL_CALENDAR_WRITE_UPDATE && (!expected_old || !expected_desired)) ||
          (kind == GCAL_CALENDAR_WRITE_REMOVE && (!expected_old || expected_desired)) ||
          !split_snapshot_matches (old, expected_old, uid) || !split_snapshot_matches (desired, expected_desired, uid))
        return split_invalid (error);
      g_hash_table_add (targets, g_strdup (rid));
      if (is_future) future_count++; else source_count++;
    }
  if (future_count != g_hash_table_size (future) || !source_count ||
      (op->split_source_removed && source_count != 1)) return split_invalid (error);
  if (!op->split_source_removed)
    {
      GHashTableIter iter; gpointer rid, old;
      g_hash_table_iter_init (&iter, before);
      while (g_hash_table_iter_next (&iter, &rid, &old))
        if (g_strcmp0 (old, g_hash_table_lookup (past, rid)) && !g_hash_table_contains (source_targets, rid)) return split_invalid (error);
      g_hash_table_iter_init (&iter, past);
      while (g_hash_table_iter_next (&iter, &rid, NULL))
        if (!g_hash_table_contains (before, rid) && !g_hash_table_contains (source_targets, rid)) return split_invalid (error);
    }
  if ((op->split_future_committed && (!op->saved_event_uid || !op->split_action_index)) ||
      (!op->split_future_committed && op->split_action_index) ||
      (op->split_source_committed && (!op->split_future_committed || op->split_action_index != length)) ||
      (!!op->calendar_committed != !!(op->split_source_committed && op->split_future_committed && op->split_action_index == length)) ||
      (op->state == GCAL_CONFERENCE_OPERATION_DONE && !op->calendar_committed && op->split_choice != GCAL_CONFERENCE_SPLIT_UNDO &&
       !(op->cancel_requested && !op->split_action_index && !op->split_future_committed && !op->split_source_committed)))
    return split_invalid (error);
  return TRUE;
}
