/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gcal-conference-zoom-web.h"
#include "gcal-conference-event.h"
#include "gcal-conference-web-flow.h"
#include <json-glib/json-glib.h>

typedef struct
{
  GObject parent_instance;
  GcalConferenceWebSessions *sessions;
  GcalConferenceWebFlow *flow;
  char *profile_uri;
  char *schedule_uri;
  char *module_prefix;
  char *module_wrappers;
  GHashTable *active;
  gboolean hosting_verified;
} GcalConferenceZoomWeb;
typedef GObjectClass GcalConferenceZoomWebClass;
typedef enum
{
  CONNECT,
  CREATE,
  INSPECT,
  UPDATE,
  REMOVE
} Action;
typedef struct
{
  char *uuid;
  GcalConferenceConnection *existing;
  gboolean interactive;
  GError *failure;
  GcalConferenceZoomWeb *owner;
  GcalConferenceRequest *request;
  gboolean reserved;
  Action action;
  GcalConferenceResource *resource;
  char *wire_date;
  char *wire_time;
  char *wire_timezone;
  /* The check behind this call's refusal, returned beside it (#59). */
  GcalConferenceRefusal refusal;
} Connect;
static void provider_iface_init (GcalConferenceProviderInterface *iface);
G_DEFINE_TYPE_WITH_CODE (GcalConferenceZoomWeb, gcal_conference_zoom_web, G_TYPE_OBJECT, G_IMPLEMENT_INTERFACE (GCAL_TYPE_CONFERENCE_PROVIDER, provider_iface_init))
static void
release_call (Connect *call)
{
  if (call && call->reserved)
    {
      g_hash_table_remove (call->owner->active, call->uuid);
      call->reserved = FALSE;
    }
}
static void
return_error (GTask *task, GError *error)
{
  Connect *call = g_task_get_task_data (task);
  release_call (call);
  /* The refusal code goes only beside the refusal it explains (#59). */
  if (call && call->refusal && error->domain == GCAL_CONFERENCE_ERROR &&
      (error->code == GCAL_CONFERENCE_ERROR_UNSUPPORTED || error->code == GCAL_CONFERENCE_ERROR_INELIGIBLE))
    gcal_conference_task_set_refusal (task, call->refusal);
  g_task_return_error (task, error);
}
static void
connect_free (Connect *call)
{
  release_call (call);
  g_free (call->uuid);
  g_free (call->wire_date);
  g_free (call->wire_time);
  g_free (call->wire_timezone);
  g_clear_object (&call->existing);
  g_clear_error (&call->failure);
  g_clear_pointer (&call->request, gcal_conference_request_free);
  g_clear_pointer (&call->resource, gcal_conference_resource_free);
  g_clear_object (&call->owner);
  g_free (call);
}
static Connect *
begin_call (GcalConferenceZoomWeb *self, GTask *task, const char *uuid, GcalConferenceConnection *existing)
{
  if (g_hash_table_contains (self->active, uuid))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT, "This Zoom account is busy");
      return NULL;
    }
  Connect *call = g_new0 (Connect, 1);
  call->uuid = g_strdup (uuid);
  call->existing = existing ? g_object_ref (existing) : NULL;
  call->owner = g_object_ref (self);
  call->reserved = TRUE;
  g_hash_table_add (self->active, g_strdup (uuid));
  g_task_set_task_data (task, call, (GDestroyNotify) connect_free);
  return call;
}
static const char *
get_id (GcalConferenceProvider *self)
{
  return "zoom";
}
static GcalConferenceCapabilities
get_capabilities (GcalConferenceProvider *provider)
{
  return ((GcalConferenceZoomWeb *) provider)->hosting_verified ? GCAL_CONFERENCE_CAPABILITY_CREATE | GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE | GCAL_CONFERENCE_CAPABILITY_DELETE | GCAL_CONFERENCE_CAPABILITY_SERIES_LINK : 0;
}
static const char *
json_string (JsonObject *object, const char *name)
{
  JsonNode *node = json_object_get_member (object, name);
  return node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_STRING
             ? json_node_get_string (node)
             : NULL;
}
static gboolean
valid_id (const char *value)
{
  if (!value || !*value || strlen (value) > 128)
    return FALSE;
  for (const char *p = value; *p; p++)
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_')
      return FALSE;
  return TRUE;
}
GcalConferenceConnection *
gcal_conference_zoom_web_read_identity (const char *uuid, GcalConferenceConnection *existing, const char *json,
                                        GcalConferenceRefusal *refusal, GError **error)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autofree char *issuer = NULL;
  *refusal = GCAL_CONFERENCE_REFUSAL_NONE;
  /* An empty reply parses, without a root. */
  JsonNode *root = json_parser_load_from_data (parser, json, -1, NULL) ? json_parser_get_root (parser) : NULL;
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    goto invalid;
  JsonObject *object = json_node_get_object (root);
  const char *failure = json_string (object, "error");
  if (failure)
    {
      GcalConferenceError code = GCAL_CONFERENCE_ERROR_UNSUPPORTED;
      if (g_str_equal (failure, "auth_required"))
        code = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
      if (g_str_equal (failure, "identity_mismatch"))
        code = GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH;
      if (code == GCAL_CONFERENCE_ERROR_UNSUPPORTED)
        *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE;
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, code, "Zoom did not confirm the signed-in host");
      return NULL;
    }
  const char *subject = json_string (object, "subject"), *organization = json_string (object, "organization");
  const char *email = json_string (object, "email"), *name = json_string (object, "name");
  if (!valid_id (subject) || !valid_id (organization) || !email || !name || strlen (email) > 1024 || strlen (name) > 1024)
    goto invalid;
  issuer = g_strconcat ("https://zoom.us/accounts/", organization, NULL);
  if (existing &&
      (g_strcmp0 (subject, gcal_conference_connection_get_subject (existing)) ||
       g_strcmp0 (issuer, gcal_conference_connection_get_issuer (existing))))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH,
                           "Sign in to the original Zoom host and organization");
      return NULL;
    }
  return gcal_conference_connection_new (uuid, "zoom", subject, issuer, email, name, error);
invalid:
  *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE;
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED,
                       "Zoom's account response is not supported");
  return NULL;
}
static GcalConferenceConnection *
parse_identity (Connect *call, const char *json, GError **error)
{
  return gcal_conference_zoom_web_read_identity (call->uuid, call->existing, json, &call->refusal, error);
}
static void
on_abandoned_cleared (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Connect *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  if (!gcal_conference_web_sessions_clear_finish (GCAL_CONFERENCE_WEB_SESSIONS (source), result, &error))
    {
      /* Keep provider details out of error text, including storage errors. */
      return_error (task, g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                                               "The abandoned Zoom sign-in data could not be cleared; disconnect before retrying"));
      return;
    }
  return_error (task, g_steal_pointer (&call->failure));
}
static void
fail_connect (GTask *task, GError *error)
{
  GcalConferenceZoomWeb *self = g_task_get_source_object (task);
  Connect *call = g_task_get_task_data (task);
  /* Existing connections retain their private profile on a transient error.
   * A competing lease belongs to someone else and must never be purged here. */
  if (call->action == CONNECT && call->existing &&
      g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH))
    {
      /* The wrong Zoom account signed in on this connection's profile: forget
       * its cookies so it cannot linger, and ask the user to reconnect. */
      g_clear_error (&error);
      call->failure = g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED,
                                           "Sign in to the original Zoom host and organization");
      gcal_conference_web_sessions_clear_async (self->sessions, call->uuid, NULL, on_abandoned_cleared, g_object_ref (task));
      return;
    }
  if (call->existing || g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_CONFLICT))
    {
      return_error (task, error);
      return;
    }
  call->failure = error;
  gcal_conference_web_sessions_clear_async (self->sessions, call->uuid, NULL, on_abandoned_cleared, g_object_ref (task));
}
static void probe (GTask *task);
static void run_operation (GTask *task);
static void
on_profile (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Connect *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (GCAL_CONFERENCE_WEB_FLOW (source), result, &error);
  g_autoptr (GcalConferenceConnection) connection = json ? parse_identity (call, json, &error) : NULL;
  if (g_task_get_cancellable (task) && g_cancellable_is_cancelled (g_task_get_cancellable (task)))
    {
      g_clear_error (&error);
      fail_connect (task, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Zoom sign-in was cancelled"));
    }
  else if (connection)
    {
      if (call->action != CONNECT)
        run_operation (task);
      else
        {
          release_call (call);
          g_task_return_pointer (task, g_steal_pointer (&connection), g_object_unref);
        }
    }
  else if (call->action == CONNECT && !call->interactive && g_error_matches (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_AUTH_REQUIRED))
    {
      call->interactive = TRUE;
      probe (task);
    }
  else
    {
      fail_connect (task, g_steal_pointer (&error));
    }
}
static void
probe (GTask *task)
{
  GcalConferenceZoomWeb *self = g_task_get_source_object (task);
  Connect *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autoptr (GBytes) protocol = g_resources_lookup_data (
      "/org/gnome/calendar/conferencing/providers/zoom-web-protocol.js", G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
  if (!protocol)
    {
      fail_connect (task, g_steal_pointer (&error));
      return;
    }
  gsize size;
  const char *bytes = g_bytes_get_data (protocol, &size);
  g_autofree char *script = g_strdup_printf ("const protocol = (\n%.*s\n); return JSON.stringify(protocol.identity(window.__data__));", (int) size, bytes);
  gcal_conference_web_flow_run_page_async (self->flow, call->uuid, self->profile_uri, script,
                                           call->interactive, FALSE, NULL, 30, g_task_get_cancellable (task), on_profile, g_object_ref (task));
}
/* The exact "detail" constants the page scripts return with "unsupported"
 * (zoom-web-operation.js, zoom-web-protocol.js), each a check Calendar knows.
 * The scripts ship in this binary's resources, so they never send the module
 * check's single detail of older builds, "scheduler_module" (8): they name its
 * form instead. */
static const struct
{
  const char *detail;
  GcalConferenceRefusal refusal;
} zoom_refusals[] = {
  { "scheduler_page", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_PAGE },
  { "scheduler_module_missing", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING },
  { "scheduler_module_duplicate", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE },
  { "scheduler_module_classic", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC },
  { "scheduler_import", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_IMPORT },
  { "provider_client", GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_CLIENT },
  { "calendar_policy", GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_POLICY },
  { "draft_schema", GCAL_CONFERENCE_REFUSAL_ZOOM_DRAFT_SCHEMA },
  { "date_format", GCAL_CONFERENCE_REFUSAL_ZOOM_DATE_FORMAT },
  { "request_title", GCAL_CONFERENCE_REFUSAL_ZOOM_TITLE },
  { "request_fields", GCAL_CONFERENCE_REFUSAL_ZOOM_REQUEST_FIELDS },
  { "timezone", GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE },
  { "personal_meeting_policy", GCAL_CONFERENCE_REFUSAL_ZOOM_PERSONAL_MEETING_ID },
  { "recurring_policy", GCAL_CONFERENCE_REFUSAL_ZOOM_RECURRING_POLICY },
  { "unexpected_invitees", GCAL_CONFERENCE_REFUSAL_ZOOM_INVITEES },
  { "channel_invitees", GCAL_CONFERENCE_REFUSAL_ZOOM_CHANNEL },
  { "alternative_hosts", GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS },
  { "registration", GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION },
  { "missing_topic", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TOPIC },
  { "missing_startDate", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_DATE },
  { "missing_startTime", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_TIME },
  { "missing_startTime2", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MERIDIEM },
  { "missing_duration", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_DURATION },
  { "missing_timezone", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TIMEZONE },
  { "missing_meetingId", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MEETING_ID },
  { "missing_recurring", GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_RECURRING },
  { "locked_topic", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TOPIC },
  { "locked_startDate", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_DATE },
  { "locked_startTime", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_TIME },
  { "locked_startTime2", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_MERIDIEM },
  { "locked_duration", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_DURATION },
  { "locked_timezone", GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TIMEZONE },
};
/* Only an exact allowlisted constant names the check. Anything else in
 * "detail" (another JSON type, an unknown, oversized or provider-made value)
 * is never kept, not even in part, and reads as UNSPECIFIED. */
static GcalConferenceRefusal
unsupported_refusal (JsonObject *object)
{
  const char *detail = json_string (object, "detail");
  if (!detail || strlen (detail) > 32)
    return GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
  for (gsize i = 0; i < G_N_ELEMENTS (zoom_refusals); i++)
    if (g_str_equal (detail, zoom_refusals[i].detail))
      return zoom_refusals[i].refusal;
  return GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
}
/* The error of a page script reply carrying "error". Its message is fixed per
 * class: nothing from the reply reaches it. */
static GError *
reply_error (JsonObject *object, GcalConferenceRefusal *refusal)
{
  const char *name = json_string (object, "error");
  GcalConferenceError code = GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME;
  const char *message = "Zoom did not confirm the meeting outcome; do not submit it again";
  *refusal = GCAL_CONFERENCE_REFUSAL_NONE;
  if (g_strcmp0 (name, "auth_required") == 0)
    {
      code = GCAL_CONFERENCE_ERROR_AUTH_REQUIRED;
      message = "Reconnect this Zoom account in Settings";
    }
  else if (g_strcmp0 (name, "identity_mismatch") == 0)
    {
      code = GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH;
      message = "Zoom's signed-in host or organization changed";
    }
  else if (g_strcmp0 (name, "calendar_sync_enabled") == 0)
    {
      code = GCAL_CONFERENCE_ERROR_INELIGIBLE;
      message = "Zoom's bidirectional calendar sync must be off before Calendar can create this meeting";
      *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC;
    }
  else if (g_strcmp0 (name, "unsupported") == 0)
    {
      code = GCAL_CONFERENCE_ERROR_UNSUPPORTED;
      message = "Zoom's scheduling page or meeting defaults are not supported";
      *refusal = unsupported_refusal (object);
    }
  else if (g_strcmp0 (name, "remote_failure") == 0)
    {
      code = GCAL_CONFERENCE_ERROR_REMOTE_FAILURE;
      message = "Zoom's meeting defaults could not be read";
    }
  return g_error_new_literal (GCAL_CONFERENCE_ERROR, code, message);
}
static void
set_operation_error (Connect *call, JsonObject *object, GError **error)
{
  g_propagate_error (error, reply_error (object, &call->refusal));
}
GError *
gcal_conference_zoom_web_reply_error (const char *json, GcalConferenceRefusal *refusal)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  *refusal = GCAL_CONFERENCE_REFUSAL_NONE;
  JsonNode *root = json_parser_load_from_data (parser, json, -1, NULL) ? json_parser_get_root (parser) : NULL;
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    return NULL;
  JsonObject *object = json_node_get_object (root);
  return json_object_has_member (object, "error") ? reply_error (object, refusal) : NULL;
}
static GcalConferenceResource *
parse_resource (Connect *call, const char *json, GError **error)
{
  g_autoptr (JsonParser) parser = json_parser_new ();
  g_autoptr (GUri) uri = NULL;
  g_autofree char *expected_path = NULL;
  if (!json_parser_load_from_data (parser, json, -1, NULL))
    goto invalid;
  JsonNode *root = json_parser_get_root (parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT (root))
    goto invalid;
  JsonObject *object = json_node_get_object (root);
  if (json_object_has_member (object, "error"))
    {
      set_operation_error (call, object, error);
      return NULL;
    }
  const char *id = json_string (object, "remoteId"), *join = json_string (object, "joinUri");
  if (!id || strlen (id) < 9 || strlen (id) > 11 || !join ||
      (call->resource && g_strcmp0 (id, call->resource->remote_id)) ||
      g_strcmp0 (json_string (object, "ownerSubject"), gcal_conference_connection_get_subject (call->existing)) ||
      g_strcmp0 (json_string (object, "ownerIssuer"), gcal_conference_connection_get_issuer (call->existing)) ||
      !gcal_conference_event_validate_join_uri ("zoom", join))
    goto invalid;
  for (const char *p = id; *p; p++)
    if (!g_ascii_isdigit (*p))
      goto invalid;
  if (call->action == CREATE)
    {
      /* The reply is Zoom's stored meeting, read back by ID. Anything that
       * does not match what was requested is never adopted as owned. */
      JsonNode *node = json_object_get_member (object, "readBack");
      JsonObject *back = node && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node) : NULL;
      if (!back || !call->request ||
          g_strcmp0 (json_string (back, "host"), gcal_conference_connection_get_subject (call->existing)) ||
          g_strcmp0 (json_string (back, "topic"), call->request->title) ||
          g_strcmp0 (json_string (back, "startDate"), call->wire_date) ||
          g_strcmp0 (json_string (back, "startTime"), call->wire_time) ||
          g_strcmp0 (json_string (back, "timezone"), call->wire_timezone))
        goto invalid;
    }
  uri = g_uri_parse (join, G_URI_FLAGS_ENCODED, NULL);
  expected_path = g_strconcat ("/j/", id, NULL);
  if (!uri || g_strcmp0 (g_uri_get_path (uri), expected_path) || g_uri_get_fragment (uri))
    goto invalid;
  JsonNode *series = json_object_get_member (object, "recurring");
  gboolean expected_series = call->request ? call->request->recurring
    : call->resource && (call->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK);
  if (!series || !JSON_NODE_HOLDS_VALUE (series) || json_node_get_value_type (series) != G_TYPE_BOOLEAN ||
      json_node_get_boolean (series) != expected_series)
    goto invalid;
  GcalConferenceResource *resource = gcal_conference_resource_new ("zoom", call->uuid,
                                                                   gcal_conference_connection_get_subject (call->existing), gcal_conference_connection_get_issuer (call->existing), id, join, NULL);
  resource->capabilities = get_capabilities (GCAL_CONFERENCE_PROVIDER (call->owner)) & ~GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  if (expected_series)
    resource->capabilities |= GCAL_CONFERENCE_CAPABILITY_SERIES_LINK;
  return resource;
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, call->action == INSPECT ? GCAL_CONFERENCE_ERROR_REMOTE_FAILURE : GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
                       "Zoom did not confirm an owned participant meeting link; do not submit it again");
  return NULL;
}
static void
on_operation_complete (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  Connect *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *json = gcal_conference_web_flow_run_finish (GCAL_CONFERENCE_WEB_FLOW (source), result, &error);
  if (call->action == REMOVE)
    {
      gboolean deleted = FALSE;
      if (json)
        {
          g_autoptr (JsonParser) parser = json_parser_new ();
          JsonNode *root = json_parser_load_from_data (parser, json, -1, NULL) ? json_parser_get_root (parser) : NULL;
          if (root && JSON_NODE_HOLDS_OBJECT (root))
            {
              JsonObject *object = json_node_get_object (root);
              if (json_object_has_member (object, "error"))
                set_operation_error (call, object, &error);
              else
                {
                  JsonNode *node = json_object_get_member (object, "deleted");
                  deleted = node && JSON_NODE_HOLDS_VALUE (node) && json_node_get_value_type (node) == G_TYPE_BOOLEAN && json_node_get_boolean (node);
                }
            }
        }
      if (deleted)
        {
          release_call (call);
          g_task_return_boolean (task, TRUE);
        }
      else
        {
          if (!error)
            error = g_error_new_literal (GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME, "Zoom did not confirm deletion; review the meeting before retrying");
          return_error (task, g_steal_pointer (&error));
        }
      return;
    }
  GcalConferenceResource *resource = json ? parse_resource (call, json, &error) : NULL;
  if (resource)
    {
      release_call (call);
      g_task_return_pointer (task, resource, (GDestroyNotify) gcal_conference_resource_free);
    }
  else
    return_error (task, g_steal_pointer (&error));
}
/* The web form has no UTC-offset/fold field. Find another instant that maps
 * to the same civil time, including political offset changes without DST. */
static gboolean
ambiguous_wall_time (GTimeZone *zone, GDateTime *local)
{
  gint64 instant = g_date_time_to_unix (local);
  gint64 civil = instant + g_date_time_get_utc_offset (local) / G_TIME_SPAN_SECOND;
  gint first = g_time_zone_find_interval (zone, G_TIME_TYPE_UNIVERSAL, instant - 172800);
  gint last = g_time_zone_find_interval (zone, G_TIME_TYPE_UNIVERSAL, instant + 172800);
  if (first < 0 || last < first || last - first > 16)
    return TRUE;
  for (gint interval = first; interval <= last; interval++)
    {
      gint32 offset = g_time_zone_get_offset (zone, interval);
      gint64 candidate = civil - offset;
      if (candidate == instant)
        continue;
      gint other = g_time_zone_find_interval (zone, G_TIME_TYPE_UNIVERSAL, candidate);
      if (other >= 0 && g_time_zone_get_offset (zone, other) == offset)
        return TRUE;
    }
  return FALSE;
}
gboolean
gcal_conference_zoom_web_wire_request (const GcalConferenceRequest *request, char **wire_date, char **wire_time,
                                       char **wire_timezone, gint64 *wire_minutes, GcalConferenceRefusal *refusal,
                                       GError **error)
{
  g_autoptr (GTimeZone) zone = NULL;
  g_autoptr (GDateTime) start = NULL;
  const char *timezone_id = request->timezone;
  GTimeSpan duration;
  *refusal = GCAL_CONFERENCE_REFUSAL_NONE;
  if (!request->start || !request->end || !request->timezone || !request->title ||
      !g_utf8_validate (request->title, -1, NULL))
    {
      *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS;
      goto invalid;
    }
  if (g_date_time_get_second (request->start))
    {
      *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_START;
      goto invalid;
    }
  zone = g_time_zone_new_identifier (request->timezone);
  if (!zone)
    {
      *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_TIMEZONE;
      goto invalid;
    }
  duration = g_date_time_difference (request->end, request->start);
  if (duration <= 0 || duration > 1440 * G_TIME_SPAN_MINUTE)
    {
      *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION;
      goto invalid;
    }
  start = g_date_time_to_timezone (request->start, zone);
  if (ambiguous_wall_time (zone, start))
    {
      g_clear_pointer (&start, g_date_time_unref);
      g_clear_pointer (&zone, g_time_zone_unref);
      zone = g_time_zone_new_utc ();
      start = g_date_time_to_timezone (request->start, zone);
      timezone_id = "UTC";
    }
  if (g_date_time_get_second (start))
    {
      *refusal = GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_START;
      goto invalid;
    }
  *wire_date = g_date_time_format (start, "%Y-%m-%d");
  *wire_time = g_date_time_format (start, "%H:%M");
  *wire_timezone = g_strdup (timezone_id);
  *wire_minutes = (duration + G_TIME_SPAN_MINUTE - 1) / G_TIME_SPAN_MINUTE;
  return TRUE;
invalid:
  g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "This meeting time or timezone is not supported by Zoom");
  return FALSE;
}
static char *
operation_parameters (GcalConferenceZoomWeb *self, Connect *call, GError **error)
{
  GcalConferenceRequest *request = call->request;
  g_autofree char *date = NULL;
  g_autofree char *time = NULL;
  g_autofree char *wire_timezone = NULL;
  gint64 minutes = 0;
  g_autoptr (JsonBuilder) builder = NULL;
  g_autoptr (JsonNode) node = NULL;
  if (request)
    {
      if (!gcal_conference_zoom_web_wire_request (request, &date, &time, &wire_timezone, &minutes, &call->refusal, error))
        return NULL;
      g_free (call->wire_date);
      g_free (call->wire_time);
      g_free (call->wire_timezone);
      call->wire_date = g_strdup (date);
      call->wire_time = g_strdup (time);
      call->wire_timezone = g_strdup (wire_timezone);
    }
  builder = json_builder_new ();
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "action");
  json_builder_add_string_value (builder, call->action == CREATE ? "create" : call->action == UPDATE ? "update"
                                                                          : call->action == INSPECT  ? "inspect"
                                                                                                     : "remove");
  json_builder_set_member_name (builder, "module");
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "prefix");
  json_builder_add_string_value (builder, self->module_prefix);
  json_builder_set_member_name (builder, "wrappers");
  json_builder_add_string_value (builder, self->module_wrappers);
  json_builder_end_object (builder);
  json_builder_set_member_name (builder, "expected");
  json_builder_begin_object (builder);
  json_builder_set_member_name (builder, "subject");
  json_builder_add_string_value (builder, gcal_conference_connection_get_subject (call->existing));
  json_builder_set_member_name (builder, "issuer");
  json_builder_add_string_value (builder, gcal_conference_connection_get_issuer (call->existing));
  json_builder_end_object (builder);
  if (call->resource)
    {
      json_builder_set_member_name (builder, "resource");
      json_builder_begin_object (builder);
      json_builder_set_member_name (builder, "remoteId");
      json_builder_add_string_value (builder, call->resource->remote_id);
      json_builder_set_member_name (builder, "joinUri");
      json_builder_add_string_value (builder, call->resource->join_uri ? call->resource->join_uri : "");
      json_builder_set_member_name (builder, "ownerSubject");
      json_builder_add_string_value (builder, call->resource->owner_subject);
      json_builder_set_member_name (builder, "ownerIssuer");
      json_builder_add_string_value (builder, call->resource->owner_issuer);
      json_builder_set_member_name (builder, "recurring");
      json_builder_add_boolean_value (builder, (call->resource->capabilities & GCAL_CONFERENCE_CAPABILITY_SERIES_LINK) != 0);
      json_builder_end_object (builder);
    }
  if (request)
    {
      json_builder_set_member_name (builder, "request");
      json_builder_begin_object (builder);
      json_builder_set_member_name (builder, "title");
      json_builder_add_string_value (builder, request->title);
      json_builder_set_member_name (builder, "startDate");
      json_builder_add_string_value (builder, date);
      json_builder_set_member_name (builder, "startTime");
      json_builder_add_string_value (builder, time);
      json_builder_set_member_name (builder, "timezone");
      json_builder_add_string_value (builder, wire_timezone);
      json_builder_set_member_name (builder, "duration");
      json_builder_add_int_value (builder, minutes);
      json_builder_set_member_name (builder, "recurring");
      json_builder_add_boolean_value (builder, request->recurring);
      json_builder_end_object (builder);
    }
  json_builder_end_object (builder);
  node = json_builder_get_root (builder);
  return json_to_string (node, FALSE);
}
/* A JavaScript double-quoted string literal holding @text. Every character
 * that could end the literal, change its meaning or start markup is written as
 * \uXXXX, including U+2028 and U+2029, which page scripts treat as newlines. */
static char *
escape_script_literal (const char *text)
{
  GString *escaped;
  const char *p;

  g_return_val_if_fail (text != NULL, NULL);

  escaped = g_string_new ("\"");
  p = text;

  while (*p)
    {
      gunichar c = g_utf8_get_char_validated (p, -1);

      if (c == (gunichar) -1 || c == (gunichar) -2)
        {
          g_string_append_printf (escaped, "\\u%04x", (unsigned char) *p);
          p++;
          continue;
        }
      if (c < 0x20 || c == '"' || c == '\\' || c == '<' || c == '>' ||
          c == '&' || c == 0x2028 || c == 0x2029)
        g_string_append_printf (escaped, "\\u%04x", (unsigned int) c);
      else
        g_string_append_len (escaped, p, g_utf8_next_char (p) - p);
      p = g_utf8_next_char (p);
    }
  g_string_append_c (escaped, '"');
  return g_string_free (escaped, FALSE);
}
char *
gcal_conference_zoom_web_build_script (const char *protocol, gsize protocol_len,
                                       const char *operation, gsize operation_len,
                                       const char *parameters_json)
{
  g_autofree char *literal = NULL;

  g_return_val_if_fail (protocol != NULL, NULL);
  g_return_val_if_fail (operation != NULL, NULL);
  g_return_val_if_fail (parameters_json != NULL, NULL);

  literal = escape_script_literal (parameters_json);
  return g_strdup_printf ("const protocol=(\n%.*s\n); const args=JSON.parse(%s);\n%.*s",
                          (int) protocol_len, protocol, literal, (int) operation_len, operation);
}
static void
run_operation (GTask *task)
{
  GcalConferenceZoomWeb *self = g_task_get_source_object (task);
  Connect *call = g_task_get_task_data (task);
  g_autoptr (GError) error = NULL;
  g_autofree char *parameters = operation_parameters (self, call, &error);
  if (!parameters)
    {
      return_error (task, g_steal_pointer (&error));
      return;
    }
  g_autoptr (GBytes) protocol = g_resources_lookup_data ("/org/gnome/calendar/conferencing/providers/zoom-web-protocol.js", G_RESOURCE_LOOKUP_FLAGS_NONE, &error);
  g_autoptr (GBytes) operation = protocol ? g_resources_lookup_data ("/org/gnome/calendar/conferencing/providers/zoom-web-operation.js", G_RESOURCE_LOOKUP_FLAGS_NONE, &error) : NULL;
  if (!operation)
    {
      return_error (task, g_steal_pointer (&error));
      return;
    }
  gsize protocol_size, operation_size;
  const char *protocol_data = g_bytes_get_data (protocol, &protocol_size);
  const char *operation_data = g_bytes_get_data (operation, &operation_size);
  g_autofree char *script = gcal_conference_zoom_web_build_script (protocol_data, protocol_size, operation_data, operation_size, parameters);
  gcal_conference_web_flow_run_page_async (self->flow, call->uuid, self->schedule_uri, script, FALSE, call->action != INSPECT,
                                           NULL, 30, g_task_get_cancellable (task), on_operation_complete, g_object_ref (task));
}
static void
start_operation (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, const GcalConferenceResource *resource, Action action, gpointer tag, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_task_set_source_tag (task, tag);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  if (!((GcalConferenceZoomWeb *) provider)->hosting_verified)
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Zoom web hosting is not enabled in this build");
      return;
    }
  if ((action == CREATE || action == UPDATE) && !request)
    {
      gcal_conference_task_set_refusal (task, GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS);
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "A Zoom meeting request is required");
      return;
    }
  Connect *call = begin_call ((GcalConferenceZoomWeb *) provider, task, gcal_conference_connection_get_uuid (connection), connection);
  if (!call)
    return;
  call->action = action;
  call->request = request ? gcal_conference_request_copy (request) : NULL;
  call->resource = resource ? gcal_conference_resource_copy (resource) : NULL;
  probe (task);
}
static void
create_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  start_operation (provider, connection, request, NULL, CREATE, gcal_conference_provider_create_async, cancel, callback, data);
}
static void
inspect_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceResource *resource, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  start_operation (provider, connection, NULL, resource, INSPECT, gcal_conference_provider_inspect_async, cancel, callback, data);
}
static void
update_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceRequest *request, const GcalConferenceResource *resource, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  start_operation (provider, connection, request, resource, UPDATE, gcal_conference_provider_update_async, cancel, callback, data);
}
static void
delete_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, const GcalConferenceResource *resource, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  start_operation (provider, connection, NULL, resource, REMOVE, gcal_conference_provider_delete_async, cancel, callback, data);
}
static void
connect_async (GcalConferenceProvider *provider, const char *uuid, GcalConferenceConnection *existing, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_provider_connect_async);
  g_task_set_check_cancellable (task, FALSE);
  if (!uuid || !g_uuid_string_is_valid (uuid) ||
      (existing && (g_strcmp0 (gcal_conference_connection_get_uuid (existing), uuid) ||
                    g_strcmp0 (gcal_conference_connection_get_provider (existing), "zoom"))))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Invalid Zoom connection identity");
      return;
    }
  if (g_task_return_error_if_cancelled (task))
    return;
  if (!begin_call ((GcalConferenceZoomWeb *) provider, task, uuid, existing))
    return;
  probe (task);
}
static void
on_disconnected (GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr (GTask) task = data;
  g_autoptr (GError) error = NULL;
  if (gcal_conference_web_sessions_clear_finish (GCAL_CONFERENCE_WEB_SESSIONS (source), result, &error))
    {
      release_call (g_task_get_task_data (task));
      g_task_return_boolean (task, TRUE);
    }
  else
    return_error (task, g_steal_pointer (&error));
}
static void
disconnect_async (GcalConferenceProvider *provider, GcalConferenceConnection *connection, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr (GTask) task = g_task_new (provider, cancel, callback, data);
  g_task_set_source_tag (task, gcal_conference_provider_disconnect_async);
  g_task_set_check_cancellable (task, FALSE);
  if (g_task_return_error_if_cancelled (task))
    return;
  if (g_strcmp0 (gcal_conference_connection_get_provider (connection), "zoom"))
    {
      g_task_return_new_error (task, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH, "Invalid Zoom connection identity");
      return;
    }
  GcalConferenceZoomWeb *self = (GcalConferenceZoomWeb *) provider;
  if (!begin_call (self, task, gcal_conference_connection_get_uuid (connection), connection))
    return;
  gcal_conference_web_sessions_clear_async (self->sessions, gcal_conference_connection_get_uuid (connection), cancel, on_disconnected, g_object_ref (task));
}
static void
provider_iface_init (GcalConferenceProviderInterface *iface)
{
  iface->get_id = get_id;
  iface->get_capabilities = get_capabilities;
  iface->create_async = create_async;
  iface->inspect_async = inspect_async;
  iface->update_async = update_async;
  iface->delete_async = delete_async;
  iface->connect_async = connect_async;
  iface->disconnect_async = disconnect_async;
}
static void
finalize (GObject *object)
{
  GcalConferenceZoomWeb *self = (GcalConferenceZoomWeb *) object;
  g_clear_object (&self->flow);
  g_clear_object (&self->sessions);
  g_free (self->profile_uri);
  g_free (self->schedule_uri);
  g_free (self->module_prefix);
  g_free (self->module_wrappers);
  g_clear_pointer (&self->active, g_hash_table_unref);
  G_OBJECT_CLASS (gcal_conference_zoom_web_parent_class)->finalize (object);
}
static void
gcal_conference_zoom_web_class_init (GcalConferenceZoomWebClass *klass)
{
  klass->finalize = finalize;
}
static void
gcal_conference_zoom_web_init (GcalConferenceZoomWeb *self)
{
  self->active = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
}
static GcalConferenceProvider *
new_for_uri (GcalConferenceWebSessions *sessions, const char *profile_uri, const char *module_prefix, const char *module_wrappers,
             gboolean hosting_verified)
{
  GcalConferenceZoomWeb *self = g_object_new (gcal_conference_zoom_web_get_type (), NULL);
  self->sessions = g_object_ref (sessions);
  self->flow = gcal_conference_web_flow_new (sessions);
  self->profile_uri = g_strdup (profile_uri);
  self->schedule_uri = g_uri_resolve_relative (profile_uri, "/meeting/schedule", G_URI_FLAGS_NONE, NULL);
  self->module_prefix = g_strdup (module_prefix);
  self->module_wrappers = g_strdup (module_wrappers);
  self->hosting_verified = hosting_verified;
  return GCAL_CONFERENCE_PROVIDER (self);
}
GcalConferenceProvider *
gcal_conference_zoom_web_new (GcalConferenceWebSessions *sessions)
{
  return gcal_conference_zoom_web_new_full (sessions, FALSE);
}
GcalConferenceProvider *
gcal_conference_zoom_web_new_full (GcalConferenceWebSessions *sessions, gboolean hosting_verified)
{
  return new_for_uri (sessions, "https://zoom.us/profile", GCAL_ZOOM_WEB_SCHEDULER_MODULE_PREFIX, GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS,
                      hosting_verified);
}
/* #71: the fingerprint of the loopback fixture module's request wrapper
 * (tests/test-conference-zoom-web.c, fixture_wrapper). The protocol test
 * checks that the two agree. */
#define ZOOM_WEB_FIXTURE_WRAPPERS "d187b970574ef0f0361d26621de3accaf53f94bf9fedb6d6bc711f9b5bd3d17a"
GcalConferenceProvider *
gcal_conference_zoom_web_new_for_origin (GcalConferenceWebSessions *sessions, const char *origin, GError **error)
{
  return gcal_conference_zoom_web_new_for_origin_full (sessions, origin, FALSE, error);
}
GcalConferenceProvider *
gcal_conference_zoom_web_new_for_origin_full (GcalConferenceWebSessions *sessions, const char *origin, gboolean hosting_verified, GError **error)
{
  g_autoptr (GUri) uri = origin ? g_uri_parse (origin, G_URI_FLAGS_NONE, NULL) : NULL;
  if (!uri || g_strcmp0 (g_uri_get_scheme (uri), "http") || g_strcmp0 (g_uri_get_host (uri), "127.0.0.1") ||
      g_uri_get_port (uri) <= 0 || g_uri_get_userinfo (uri) || g_uri_get_query (uri) || g_uri_get_fragment (uri) ||
      (g_strcmp0 (g_uri_get_path (uri), "") && g_strcmp0 (g_uri_get_path (uri), "/")))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_UNSUPPORTED, "Only numeric loopback fixture origins are accepted");
      return NULL;
    }
  g_autofree char *profile = g_uri_join (G_URI_FLAGS_NONE, "http", NULL, "127.0.0.1", g_uri_get_port (uri), "/profile", NULL, NULL);
  g_autofree char *module = g_uri_resolve_relative (profile, "/zoom-fixture-api.", G_URI_FLAGS_NONE, NULL);
  return new_for_uri (sessions, profile, module, ZOOM_WEB_FIXTURE_WRAPPERS, hosting_verified);
}
