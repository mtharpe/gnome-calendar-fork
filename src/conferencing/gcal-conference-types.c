/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "gcal-conference-types.h"
#include <glib/gi18n.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <unistd.h>

gboolean
gcal_conference_check_private_parent (const char  *physical_dir,
                                      GError     **error)
{
  GStatBuf statbuf;

  if (!physical_dir ||
      g_lstat (physical_dir, &statbuf) != 0 ||
      !S_ISDIR (statbuf.st_mode) ||
      statbuf.st_uid != geteuid () ||
      (statbuf.st_mode & 022) != 0)
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_STORAGE,
                           "Conference storage must be a private directory owned by this user");
      return FALSE;
    }
  return TRUE;
}

struct _GcalConferenceConnection
{
  GObject parent_instance;

  char *uuid;
  char *provider;
  char *subject;
  char *issuer;
  char *email;
  char *name;
};

G_DEFINE_FINAL_TYPE (GcalConferenceConnection, gcal_conference_connection, G_TYPE_OBJECT)
G_DEFINE_QUARK (gcal-conference-error, gcal_conference_error)
G_DEFINE_BOXED_TYPE (GcalConferenceResource, gcal_conference_resource, gcal_conference_resource_copy, gcal_conference_resource_free)

static GQuark
refusal_quark (void)
{
  return g_quark_from_static_string ("gcal-conference-refusal");
}

void
gcal_conference_task_set_refusal (GTask *task, GcalConferenceRefusal refusal)
{
  g_return_if_fail (G_IS_TASK (task));
  g_object_set_qdata (G_OBJECT (task), refusal_quark (), GUINT_TO_POINTER (refusal));
}

GcalConferenceRefusal
gcal_conference_result_get_refusal (GAsyncResult *result, const GError *error)
{
  if (!G_IS_TASK (result) || !error || error->domain != GCAL_CONFERENCE_ERROR ||
      (error->code != GCAL_CONFERENCE_ERROR_UNSUPPORTED && error->code != GCAL_CONFERENCE_ERROR_INELIGIBLE))
    return GCAL_CONFERENCE_REFUSAL_NONE;
  guint refusal = GPOINTER_TO_UINT (g_object_get_qdata (G_OBJECT (result), refusal_quark ()));
  return refusal <= GCAL_CONFERENCE_REFUSAL_LAST ? refusal : GCAL_CONFERENCE_REFUSAL_UNSPECIFIED;
}

const char *
gcal_conference_refusal_get_message (GcalConferenceRefusal refusal)
{
  /* Say what refused, in the user's terms. Never claim what exists on the
   * provider's side, and never include provider text. */
  switch (refusal)
    {
    case GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS:
      return _("Zoom could not be added: the event’s title, start, end or time zone could not be read. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_TIMEZONE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE:
      return _("Zoom could not be added in this event’s time zone. Choose another time zone, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION:
      return _("Zoom meetings must last from 1 minute to 24 hours. Change the start or end, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_START:
      return _("Zoom meetings must start on a whole minute. Change the start time, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_TITLE:
      return _("Zoom meetings need a title of up to 200 characters. Change the title, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_REQUEST_FIELDS:
      return _("Zoom could not be added: the event’s date, time or repetition could not be sent in a form Zoom accepts. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE:
      return _("Calendar could not read this Zoom account’s details. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_PAGE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_IMPORT:
      return _("Calendar could not use Zoom’s scheduling page. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_CLIENT:
      return _("Zoom’s scheduling component could not be loaded or used. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_POLICY:
      return _("Calendar could not read this Zoom account’s calendar sync setting. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC:
      return _("Zoom’s two-way calendar sync is on for this account. Turn it off in Zoom’s settings, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_DATE_FORMAT:
      return _("This Zoom account’s date format is not supported yet. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_DRAFT_SCHEMA:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TOPIC:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_DATE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_TIME:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MERIDIEM:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_DURATION:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TIMEZONE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MEETING_ID:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_RECURRING:
      return _("Zoom’s meeting form for this account is not supported yet. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_PERSONAL_MEETING_ID:
      return _("This Zoom account schedules meetings with its personal meeting ID, which Calendar does not support. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_RECURRING_POLICY:
      return _("This Zoom account’s settings for recurring meetings are not supported. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_INVITEES:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_CHANNEL:
      return _("This Zoom account invites people or a chat channel to new meetings by default, which Calendar does not support. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS:
      return _("This Zoom account adds alternative hosts to new meetings by default, which Calendar does not support. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION:
      return _("This Zoom account requires registration for new meetings by default, which Calendar does not support. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TOPIC:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_DATE:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_TIME:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_MERIDIEM:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_DURATION:
    case GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TIMEZONE:
      return _("This Zoom account locks the meeting title, date, time or time zone, so Calendar cannot set them. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS:
      return _("This event has details its online calendar can’t keep with this meeting. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES:
      return _("This meeting needs a start time and a later end time. Change them, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_ALL_DAY:
      return _("All-day events can’t have this meeting. Give the event a start and end time, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMEZONE:
      return _("This event’s time zone can’t be kept by its online calendar. Choose another time zone, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_REPEAT:
      return _("This event’s repetition can’t be kept by its online calendar with this meeting. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_GUESTS:
      return _("Some of this event’s guest settings can’t be kept by its online calendar. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_REMINDERS:
      return _("Only notifications before the event starts can be kept with this meeting. Change the notifications, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_TEAMS_NOTES:
      return _("Changes to a Teams meeting’s notes can’t be saved here yet. Undo the change to the notes, then save again. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_CALENDAR_SELECTED:
      return _("This calendar can’t be reached through its online account, so this meeting can’t be saved in it. Your changes are still here.");
    case GCAL_CONFERENCE_REFUSAL_NONE:
    case GCAL_CONFERENCE_REFUSAL_UNSPECIFIED:
    default:
      return NULL;
    }
}

GcalConferenceResource *
gcal_conference_resource_new (const char *provider,
                              const char *connection,
                              const char *subject,
                              const char *issuer,
                              const char *remote_id,
                              const char *join_uri,
                              const char *dial_in)
{
  GcalConferenceResource *resource = g_new0 (GcalConferenceResource, 1);

  resource->provider_id = g_strdup (provider);
  resource->connection_uuid = g_strdup (connection);
  resource->owner_subject = g_strdup (subject);
  resource->owner_issuer = g_strdup (issuer);
  resource->remote_id = g_strdup (remote_id);
  resource->join_uri = g_strdup (join_uri);
  resource->dial_in = g_strdup (dial_in);
  return resource;
}

GcalConferenceResource *
gcal_conference_resource_copy (const GcalConferenceResource *resource)
{
  GcalConferenceResource *copy;

  copy = gcal_conference_resource_new (resource->provider_id, resource->connection_uuid,
                                       resource->owner_subject, resource->owner_issuer,
                                       resource->remote_id, resource->join_uri, resource->dial_in);
  copy->capabilities = resource->capabilities;
  return copy;
}

gboolean
gcal_conference_resource_same (const GcalConferenceResource *a, const GcalConferenceResource *b)
{
  return a && b && g_strcmp0 (a->provider_id, b->provider_id) == 0 &&
         g_strcmp0 (a->connection_uuid, b->connection_uuid) == 0 && g_strcmp0 (a->remote_id, b->remote_id) == 0 &&
         g_strcmp0 (a->owner_subject, b->owner_subject) == 0 && g_strcmp0 (a->owner_issuer, b->owner_issuer) == 0;
}

void
gcal_conference_resource_free (GcalConferenceResource *resource)
{
  if (!resource)
    return;
  g_free (resource->provider_id);
  g_free (resource->connection_uuid);
  g_free (resource->owner_subject);
  g_free (resource->owner_issuer);
  g_free (resource->remote_id);
  g_free (resource->join_uri);
  g_free (resource->dial_in);
  g_free (resource);
}

static void
gcal_conference_connection_finalize (GObject *object)
{
  GcalConferenceConnection *self = GCAL_CONFERENCE_CONNECTION (object);

  g_free (self->uuid);
  g_free (self->provider);
  g_free (self->subject);
  g_free (self->issuer);
  g_free (self->email);
  g_free (self->name);
  G_OBJECT_CLASS (gcal_conference_connection_parent_class)->finalize (object);
}

static void
gcal_conference_connection_class_init (GcalConferenceConnectionClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = gcal_conference_connection_finalize;
}

static void
gcal_conference_connection_init (GcalConferenceConnection *self)
{
}

GcalConferenceConnection *
gcal_conference_connection_new (const char *uuid,
                                const char *provider,
                                const char *subject,
                                const char *issuer,
                                const char *email,
                                const char *name,
                                GError    **error)
{
  GcalConferenceConnection *self;

  if (!uuid || !g_uuid_string_is_valid (uuid) ||
      !provider || !(g_str_equal (provider, "zoom") ||
                     g_str_equal (provider, "meet") ||
                     g_str_equal (provider, "teams")) ||
      !subject || !*subject || !issuer || !*issuer ||
      !email || !g_utf8_validate (email, -1, NULL) ||
      !name || !g_utf8_validate (name, -1, NULL))
    {
      g_set_error_literal (error, GCAL_CONFERENCE_ERROR, GCAL_CONFERENCE_ERROR_INELIGIBLE,
                           "Invalid conference identity metadata");
      return NULL;
    }

  self = g_object_new (GCAL_TYPE_CONFERENCE_CONNECTION, NULL);
  self->uuid = g_strdup (uuid);
  self->provider = g_strdup (provider);
  self->subject = g_strdup (subject);
  self->issuer = g_strdup (issuer);
  self->email = g_strdup (email);
  self->name = g_strdup (name);
  return self;
}

const char *
gcal_conference_connection_get_uuid (GcalConferenceConnection *self)
{
  return self->uuid;
}

const char *
gcal_conference_connection_get_provider (GcalConferenceConnection *self)
{
  return self->provider;
}

const char *
gcal_conference_connection_get_subject (GcalConferenceConnection *self)
{
  return self->subject;
}

const char *
gcal_conference_connection_get_issuer (GcalConferenceConnection *self)
{
  return self->issuer;
}

const char *
gcal_conference_connection_get_email (GcalConferenceConnection *self)
{
  return self->email;
}

const char *
gcal_conference_connection_get_name (GcalConferenceConnection *self)
{
  return self->name;
}
