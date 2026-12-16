/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

typedef enum
{
  GCAL_CONFERENCE_ERROR_AUTH_REQUIRED,
  GCAL_CONFERENCE_ERROR_IDENTITY_MISMATCH,
  GCAL_CONFERENCE_ERROR_INELIGIBLE,
  GCAL_CONFERENCE_ERROR_UNSUPPORTED,
  GCAL_CONFERENCE_ERROR_REMOTE_FAILURE,
  GCAL_CONFERENCE_ERROR_UNKNOWN_OUTCOME,
  GCAL_CONFERENCE_ERROR_STORAGE,
  GCAL_CONFERENCE_ERROR_CONFLICT,
} GcalConferenceError;

#define GCAL_CONFERENCE_ERROR (gcal_conference_error_quark ())
GQuark gcal_conference_error_quark (void);

/* Fails with GCAL_CONFERENCE_ERROR_STORAGE unless @physical_dir (a resolved,
 * symlink-free path) is a directory owned by this user that neither group nor
 * other can write, so nobody else can replace what the conference store or a
 * browser profile keeps below it. Kept here (gio only) so the store compiles
 * without the desktop libraries. */
gboolean gcal_conference_check_private_parent (const char  *physical_dir,
                                               GError     **error);

/* Which check a provider's confirmed refusal came from, when the adapter can
 * name it (#59). Diagnostics only: success, retry, cleanup and ownership follow
 * the GcalConferenceError reason alone, never this code. Journaled as a number
 * beside the reason (the operation's optional "refusal"), so values are
 * append-only: never renumber, reorder or reuse one. A build that reads a
 * value it does not know treats it as UNSPECIFIED. */
typedef enum
{
  /* Nothing recorded: no refusal, or one from before #59 (Zoom) or #77 (Meet, Teams). */
  GCAL_CONFERENCE_REFUSAL_NONE = 0,
  /* Zoom refused without naming a check this build recognizes. */
  GCAL_CONFERENCE_REFUSAL_UNSPECIFIED = 1,
  /* Calendar's own checks of the event, before Zoom's page is asked. */
  GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_FIELDS = 2,   /* title, start, end or time zone missing, or the title is not text */
  GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_TIMEZONE = 3, /* the event's time zone is not a known identifier */
  GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_DURATION = 4, /* not from 1 minute to 24 hours */
  GCAL_CONFERENCE_REFUSAL_ZOOM_EVENT_START = 5,    /* the start is not on a whole minute */
  /* Zoom's account page: its identity has a shape Calendar does not read. */
  GCAL_CONFERENCE_REFUSAL_ZOOM_PROFILE = 6,
  /* Zoom's scheduling page (zoom-web-operation.js). */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_PAGE = 7,   /* "scheduler_page": not the meeting scheduler */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE = 8, /* "scheduler_module": the pinned module is not loaded exactly once (no longer written: see 38-40) */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_IMPORT = 9, /* "scheduler_import": the scheduler module did not import */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_CLIENT = 10, /* "provider_client": no export is a reviewed save function (#71) */
  /* Zoom's account settings and meeting defaults (zoom-web-protocol.js). */
  GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_POLICY = 11,  /* "calendar_policy": calendar sync setting not readable */
  GCAL_CONFERENCE_REFUSAL_ZOOM_CALENDAR_SYNC = 12,    /* error "calendar_sync_enabled" (INELIGIBLE) */
  GCAL_CONFERENCE_REFUSAL_ZOOM_DRAFT_SCHEMA = 13,     /* "draft_schema" */
  GCAL_CONFERENCE_REFUSAL_ZOOM_DATE_FORMAT = 14,      /* "date_format": the account's date format */
  GCAL_CONFERENCE_REFUSAL_ZOOM_TITLE = 15,            /* "request_title": empty, blank, over 200 characters or NUL */
  GCAL_CONFERENCE_REFUSAL_ZOOM_REQUEST_FIELDS = 16,   /* "request_fields": time, duration, repetition or zone syntax */
  GCAL_CONFERENCE_REFUSAL_ZOOM_TIMEZONE = 17,         /* "timezone": unknown to Zoom's page */
  GCAL_CONFERENCE_REFUSAL_ZOOM_PERSONAL_MEETING_ID = 18, /* "personal_meeting_policy" */
  GCAL_CONFERENCE_REFUSAL_ZOOM_RECURRING_POLICY = 19, /* "recurring_policy" */
  GCAL_CONFERENCE_REFUSAL_ZOOM_INVITEES = 20,         /* "unexpected_invitees" */
  GCAL_CONFERENCE_REFUSAL_ZOOM_CHANNEL = 21,          /* "channel_invitees" */
  GCAL_CONFERENCE_REFUSAL_ZOOM_ALTERNATIVE_HOSTS = 22, /* "alternative_hosts" */
  GCAL_CONFERENCE_REFUSAL_ZOOM_REGISTRATION = 23,     /* "registration" */
  /* "missing_<field>": the meeting form lacks a field Calendar must set. */
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TOPIC = 24,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_DATE = 25,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_START_TIME = 26,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MERIDIEM = 27,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_DURATION = 28,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_TIMEZONE = 29,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_MEETING_ID = 30,
  GCAL_CONFERENCE_REFUSAL_ZOOM_MISSING_RECURRING = 31,
  /* "locked_<field>": the account locks a field Calendar must set. */
  GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TOPIC = 32,
  GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_DATE = 33,
  GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_START_TIME = 34,
  GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_MERIDIEM = 35,
  GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_DURATION = 36,
  GCAL_CONFERENCE_REFUSAL_ZOOM_LOCKED_TIMEZONE = 37,
  /* The module check (8), split by what the scheduling page holds instead of
   * exactly one module script that loads it. Builds from before the split
   * recorded all three as 8. Since #71 the module is found by its place, not
   * a pinned name, so a renamed module is no longer missing. */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_MISSING = 38,   /* "scheduler_module_missing": no script at the module's place */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_DUPLICATE = 39, /* "scheduler_module_duplicate": more than one module script there */
  GCAL_CONFERENCE_REFUSAL_ZOOM_SCHEDULER_MODULE_CLASSIC = 40,   /* "scheduler_module_classic": only classic, non-module scripts there */
  /* Google Meet and Teams (#77): the event the calendar service would send
   * to Google Calendar or Microsoft Graph cannot be built without losing
   * part of it (gcal-conference-calendar-payload.c), so nothing is sent. */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_DETAILS = 41,   /* a property, parameter, second value, privacy or availability it cannot keep, or not an event */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMES = 42,     /* start or end missing or invalid, or the end not after the start */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_ALL_DAY = 43,   /* an all-day event */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_TIMEZONE = 44,  /* a floating or custom time zone */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_REPEAT = 45,    /* a repetition Google cannot keep, or any repetition for Teams */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_GUESTS = 46,    /* guest settings it cannot keep */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_REMINDERS = 47, /* a reminder other than a notification before the start */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_TEAMS_NOTES = 48, /* changed notes of an existing Teams meeting */
  GCAL_CONFERENCE_REFUSAL_CALENDAR_SELECTED = 49,  /* the selected calendar has no calendar ID it can be sent to */
} GcalConferenceRefusal;
#define GCAL_CONFERENCE_REFUSAL_LAST GCAL_CONFERENCE_REFUSAL_CALENDAR_SELECTED

/* A refusal travels beside the error it explains, on the GTask that returns
 * that error (adapter, manager, event save), never inside its message. */
void gcal_conference_task_set_refusal (GTask *task, GcalConferenceRefusal refusal);
/* The check behind @error, a confirmed UNSUPPORTED or INELIGIBLE refusal that
 * @result returned: NONE for any other error, or when @result named none; a
 * value this build does not know reads as UNSPECIFIED. */
GcalConferenceRefusal gcal_conference_result_get_refusal (GAsyncResult *result, const GError *error);
/* A fixed, translated sentence for the event editor, or NULL for NONE and
 * UNSPECIFIED (and unknown values): then the generic message applies. Never
 * includes provider text. */
const char *gcal_conference_refusal_get_message (GcalConferenceRefusal refusal);

typedef enum
{
  GCAL_CONFERENCE_CAPABILITY_CREATE = 1 << 0,
  GCAL_CONFERENCE_CAPABILITY_UPDATE_SCHEDULE = 1 << 1,
  GCAL_CONFERENCE_CAPABILITY_DELETE = 1 << 2,
  GCAL_CONFERENCE_CAPABILITY_RECONCILE_CREATE = 1 << 3,
  GCAL_CONFERENCE_CAPABILITY_SERIES_LINK = 1 << 4,
  /* Conference creation and the calendar event are one provider-side save.
   * Never follow this with an EDS write or standalone room cleanup. */
  GCAL_CONFERENCE_CAPABILITY_CALENDAR_EVENT = 1 << 5,
} GcalConferenceCapabilities;

typedef struct
{
  char *provider_id;
  char *connection_uuid;
  char *owner_subject;
  char *owner_issuer;
  char *remote_id;
  char *join_uri;
  char *dial_in;
  GcalConferenceCapabilities capabilities;
} GcalConferenceResource;

#define GCAL_TYPE_CONFERENCE_RESOURCE (gcal_conference_resource_get_type ())
GType gcal_conference_resource_get_type (void);
GcalConferenceResource *gcal_conference_resource_new (const char *, const char *, const char *, const char *, const char *, const char *, const char *);
GcalConferenceResource *gcal_conference_resource_copy (const GcalConferenceResource *);
/* The same remote room, hosted by the same owner through the same connection.
 * NULL is never the same as anything, not even NULL. */
gboolean gcal_conference_resource_same (const GcalConferenceResource *a, const GcalConferenceResource *b);
void gcal_conference_resource_free (GcalConferenceResource *);
G_DEFINE_AUTOPTR_CLEANUP_FUNC (GcalConferenceResource, gcal_conference_resource_free)

#define GCAL_TYPE_CONFERENCE_CONNECTION (gcal_conference_connection_get_type ())
G_DECLARE_FINAL_TYPE (GcalConferenceConnection, gcal_conference_connection, GCAL, CONFERENCE_CONNECTION, GObject)

GcalConferenceConnection *gcal_conference_connection_new (const char *uuid,
                                                         const char *provider,
                                                         const char *subject,
                                                         const char *issuer,
                                                         const char *email,
                                                         const char *name,
                                                         GError    **error);
const char *gcal_conference_connection_get_uuid     (GcalConferenceConnection *self);
const char *gcal_conference_connection_get_provider (GcalConferenceConnection *self);
const char *gcal_conference_connection_get_subject  (GcalConferenceConnection *self);
const char *gcal_conference_connection_get_issuer   (GcalConferenceConnection *self);
const char *gcal_conference_connection_get_email    (GcalConferenceConnection *self);
const char *gcal_conference_connection_get_name     (GcalConferenceConnection *self);

G_END_DECLS
